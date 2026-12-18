/**
 * dbscan_cluster.c — DBSCAN clustering implementation with
 * grid-acceleration for near-linear runtime on typical LiDAR scans.
 *
 * 失败语义（2026-12-18 ⑮第三块第一刀）：
 *   - 入口先清 n_clusters：任何早退/失败都不留上一帧陈旧簇
 *     冒充本帧结果（旧实现 nf<min_pts/非法 n 直接 return 0，
 *     get_cluster 仍读得到旧簇）；
 *   - 参数非法（eps/min_pts/ground 参数/点数超限/NULL）返回
 *     -1，与「合法输入但 0 簇」区分；非有限/量程外点剔除
 *     计数（dropped_nonfinite），不毒化网格边界；
 *   - 工作区全堆分配：旧实现 grid/seeds/nb 三个 512KB 数组
 *     叠栈 >1.5MB，macOS 512KB 线程栈直接溢出；
 *   - 扩张队列去重入队（每点至多入队一次，队列 <= n）：
 *     旧实现邻域重复追加 seeds，满 131072 静默截断丢扩张；
 *   - 网格 cell 自适应放大（>= eps）封顶 cell 数：旧实现
 *     16x16 钳制使大范围点云近全部挤进边缘 cell，邻域查询
 *     退化近 O(n^2)；
 *   - 簇数超 DBSCAN_MAX_CLUSTERS 时保留点数最大的 96 簇，
 *     其余计数 clusters_truncated，不静默丢弃冒充完整；
 *   - 噪声边界点可被后续扩张回收（旧实现噪声标 -1、扩张
 *     只回收 -2，边界点永远进不了簇，point_count 系统性偏低）。
 */

#include "dbscan_cluster.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

/* 坐标量程：LiDAR 点云远在此内；量程外点剔除计数，防
 * extent/距离平方溢出 inf 毒化网格与包围盒。 */
#define DBSCAN_COORD_MAX 1.0e6f
#define DBSCAN_EPS_MIN   1.0e-3f
#define DBSCAN_EPS_MAX   1000.0f
/* 网格单维 cell 上限：cell 自适应放大到 extent/1024，
 * cell 数 <= ~1026^2 堆分配有界，3x3 查询仍正确（cell>=eps）。 */
#define GRID_MAX_DIM 1024

/* ── 网格加速结构（堆分配） ──────────────────────────────────── */
typedef struct {
    float cell;               /* cell 边长 >= eps */
    float min_x, min_y;
    int   grid_w, grid_h;
    int*  head;               /* [grid_w*grid_h] 每 cell 首点，-1=空 */
    int*  next_point;         /* [n] 链表后继 */
} GridIndex;

static void grid_free(GridIndex* g) {
    free(g->head);
    free(g->next_point);
    g->head = NULL;
    g->next_point = NULL;
}

static int grid_cell_coord(float v, float min_v, float cell, int dim) {
    int c = (int)((v - min_v) / cell);
    if (c < 0) c = 0;
    if (c >= dim) c = dim - 1;
    return c;
}

static int grid_build(GridIndex* g, const Point3D* pts, int n, float eps) {
    memset(g, 0, sizeof(*g));
    if (n < 1) return -1;

    float min_x = pts[0].x, max_x = pts[0].x;
    float min_y = pts[0].y, max_y = pts[0].y;
    for (int i = 1; i < n; i++) {
        if (pts[i].x < min_x) min_x = pts[i].x;
        if (pts[i].x > max_x) max_x = pts[i].x;
        if (pts[i].y < min_y) min_y = pts[i].y;
        if (pts[i].y > max_y) max_y = pts[i].y;
    }
    g->min_x = min_x;
    g->min_y = min_y;

    /* cell >= eps 保 3x3 查询覆盖 eps 邻域；范围大时放大 cell
     * 封顶维度，替代旧 16x16 钳制（点全挤边缘 cell 退化）。 */
    float cell = eps;
    while ((max_x - min_x) / cell > (float)GRID_MAX_DIM ||
           (max_y - min_y) / cell > (float)GRID_MAX_DIM)
        cell *= 2.0f;
    g->cell = cell;
    g->grid_w = (int)((max_x - min_x) / cell) + 2;
    g->grid_h = (int)((max_y - min_y) / cell) + 2;

    g->head = (int*)malloc((size_t)g->grid_w * (size_t)g->grid_h * sizeof(int));
    g->next_point = (int*)malloc((size_t)n * sizeof(int));
    if (!g->head || !g->next_point) { grid_free(g); return -1; }
    memset(g->head, 0xFF, (size_t)g->grid_w * (size_t)g->grid_h * sizeof(int));

    for (int i = 0; i < n; i++) {
        int cx = grid_cell_coord(pts[i].x, min_x, cell, g->grid_w);
        int cy = grid_cell_coord(pts[i].y, min_y, cell, g->grid_h);
        int idx = cy * g->grid_w + cx;
        g->next_point[i] = g->head[idx];
        g->head[idx] = i;
    }
    return 0;
}

/* 检查点 i 的 eps-邻域，索引写入 neighbors[0..n)，返回数量。
 * neighbors 容量须 >= n（邻域至多全集，不截断）。 */
static int grid_region_query(int* neighbors,
                              const GridIndex* g, const Point3D* pts,
                              int i, float eps) {
    int count = 0;
    const Point3D* pi = &pts[i];
    double eps2 = (double)eps * (double)eps;
    int cx = grid_cell_coord(pi->x, g->min_x, g->cell, g->grid_w);
    int cy = grid_cell_coord(pi->y, g->min_y, g->cell, g->grid_h);

    for (int dy = -1; dy <= 1; dy++) {
        for (int dx = -1; dx <= 1; dx++) {
            int nx = cx + dx, ny = cy + dy;
            if (nx < 0 || nx >= g->grid_w || ny < 0 || ny >= g->grid_h) continue;
            int pt_idx = g->head[ny * g->grid_w + nx];
            while (pt_idx >= 0) {
                double dx2 = (double)pi->x - (double)pts[pt_idx].x;
                double dy2 = (double)pi->y - (double)pts[pt_idx].y;
                if (dx2 * dx2 + dy2 * dy2 <= eps2)
                    neighbors[count++] = pt_idx;
                pt_idx = g->next_point[pt_idx];
            }
        }
    }
    return count;
}

/* ── 扩张聚类（去重队列，每点至多入队一次） ──────────────────── */
static void dbscan_expand(int pt, int cluster_id,
                           int* labels, const Point3D* pts,
                           const GridIndex* grid, float eps, int min_pts,
                           int* queue, uint8_t* queued, int* neighbors) {
    int qh = 0, qt = 0;
    labels[pt] = cluster_id;
    queue[qt++] = pt;
    queued[pt] = 1;

    while (qh < qt) {
        int q = queue[qh++];
        int nb_count = grid_region_query(neighbors, grid, pts, q, eps);
        if (nb_count < min_pts) continue;  /* 非核心点不扩张 */
        for (int j = 0; j < nb_count; j++) {
            int r = neighbors[j];
            if (labels[r] == -1) {
                labels[r] = cluster_id;    /* 噪声边界点回收 */
            } else if (labels[r] == 0) {
                labels[r] = cluster_id;
                if (!queued[r]) {
                    queued[r] = 1;
                    queue[qt++] = r;       /* qt <= n，去重保证不溢出 */
                }
            }
        }
    }
}

/* ── 从聚类计算包围盒 ────────────────────────────────────────── */
static void fit_bounding_box(ClusterBounds* cb,
                              const Point3D* pts, const int* indices, int count) {
    if (count == 0) { memset(cb, 0, sizeof(*cb)); return; }

    int first = indices[0];
    float min_x = pts[first].x, max_x = pts[first].x;
    float min_y = pts[first].y, max_y = pts[first].y;
    float min_z = pts[first].z, max_z = pts[first].z;
    double sum_x = 0, sum_y = 0;

    for (int i = 0; i < count; i++) {
        const Point3D* p = &pts[indices[i]];
        if (p->x < min_x) min_x = p->x;
        if (p->x > max_x) max_x = p->x;
        if (p->y < min_y) min_y = p->y;
        if (p->y > max_y) max_y = p->y;
        if (p->z < min_z) min_z = p->z;
        if (p->z > max_z) max_z = p->z;
        sum_x += p->x;
        sum_y += p->y;
    }

    cb->cx      = (float)(sum_x / (double)count);
    cb->cy      = (float)(sum_y / (double)count);
    cb->width   = max_x - min_x;
    cb->length  = max_y - min_y;
    cb->min_z   = min_z;
    cb->max_z   = max_z;
    cb->point_count = count;

    float area = cb->width * cb->length;
    float density = (area > 0.01f) ? (float)count / area : (float)count;
    if (density > 50.0f)      cb->confidence = 0.95f;
    else if (density > 20.0f) cb->confidence = 0.80f;
    else if (density > 5.0f)  cb->confidence = 0.50f;
    else                      cb->confidence = 0.30f;

    if (cb->width < 1.5f && cb->length < 1.5f && cb->max_z < 2.0f) {
        cb->cls = CLS_PEDESTRIAN;
    } else if (cb->width < 3.5f && cb->length < 8.0f && cb->max_z < 3.0f) {
        cb->cls = CLS_VEHICLE;
    } else if (cb->width < 1.5f && cb->length < 2.5f) {
        cb->cls = CLS_CYCLIST;
    } else {
        cb->cls = CLS_UNKNOWN;
    }
}

/* ══════════════════════════════════════════════════════════ */
/*  RANSAC 地面平面拟合（确定性 LCG，不用全局 rand()）          */
/* ══════════════════════════════════════════════════════════ */

static uint32_t rng_next(uint32_t* state) {
    *state = *state * 1664525u + 1013904223u;
    return *state >> 8;
}

static void cross3(const float a[3], const float b[3], float out[3]) {
    out[0] = a[1]*b[2] - a[2]*b[1];
    out[1] = a[2]*b[0] - a[0]*b[2];
    out[2] = a[0]*b[1] - a[1]*b[0];
}

static float norm3(const float v[3]) {
    return sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
}

static int plane_from_3pts(const Point3D* p1, const Point3D* p2, const Point3D* p3,
                            float plane[4]) {
    float v1[3] = {p2->x - p1->x, p2->y - p1->y, p2->z - p1->z};
    float v2[3] = {p3->x - p1->x, p3->y - p1->y, p3->z - p1->z};
    float n[3];
    cross3(v1, v2, n);
    float mag = norm3(n);
    if (mag < 1e-6f) return 0;

    n[0] /= mag; n[1] /= mag; n[2] /= mag;
    if (n[2] < 0) { n[0] = -n[0]; n[1] = -n[1]; n[2] = -n[2]; }
    if (n[2] < 0.7f) return 0;

    plane[0] = n[0]; plane[1] = n[1]; plane[2] = n[2];
    plane[3] = -(n[0]*p1->x + n[1]*p1->y + n[2]*p1->z);
    return 1;
}

static int ransac_fit_ground(Point3D* points, int n, int max_iter,
                              float dist_thresh, float min_inlier_ratio,
                              float plane_out[4]) {
    if (n < 10) return -1;

    int best_count = 0;
    float best_plane[4] = {0, 0, 1, 0};
    int min_inliers = (int)((float)n * min_inlier_ratio);
    if (min_inliers < 10) min_inliers = 10;
    /* 确定性种子：同帧同结果，不污染全局 rand() 状态 */
    uint32_t rng = 0x9E3779B9u ^ (uint32_t)n;

    for (int iter = 0; iter < max_iter; iter++) {
        int i1 = (int)(rng_next(&rng) % (uint32_t)(n / 2));
        int i2 = (int)(rng_next(&rng) % (uint32_t)(n / 2));
        int i3 = (int)(rng_next(&rng) % (uint32_t)n);
        if (i1 == i2 || i2 == i3 || i1 == i3) continue;

        float d12 = (points[i1].x-points[i2].x)*(points[i1].x-points[i2].x)
                  + (points[i1].y-points[i2].y)*(points[i1].y-points[i2].y);
        float d23 = (points[i2].x-points[i3].x)*(points[i2].x-points[i3].x)
                  + (points[i2].y-points[i3].y)*(points[i2].y-points[i3].y);
        if (d12 < 1.0f || d23 < 1.0f) continue;

        float plane[4];
        if (!plane_from_3pts(&points[i1], &points[i2], &points[i3], plane))
            continue;

        int quick_count = 0;
        for (int j = 0; j < 50 && j < n; j++) {
            int idx = (int)(rng_next(&rng) % (uint32_t)n);
            float d = plane[0]*points[idx].x + plane[1]*points[idx].y
                    + plane[2]*points[idx].z + plane[3];
            if (d*d <= dist_thresh*dist_thresh) quick_count++;
        }
        if (quick_count < 20) continue;

        int count = 0;
        for (int i = 0; i < n; i++) {
            float d = plane[0]*points[i].x + plane[1]*points[i].y
                    + plane[2]*points[i].z + plane[3];
            if (d*d <= dist_thresh*dist_thresh) count++;
        }

        if (count > best_count) {
            best_count = count;
            best_plane[0] = plane[0]; best_plane[1] = plane[1];
            best_plane[2] = plane[2]; best_plane[3] = plane[3];
            if (count >= min_inliers && (float)count / (float)n > 0.5f) break;
        }
    }

    if (best_count < min_inliers) return -1;

    plane_out[0] = best_plane[0]; plane_out[1] = best_plane[1];
    plane_out[2] = best_plane[2]; plane_out[3] = best_plane[3];
    return best_count;
}

static int ransac_remove_ground(Point3D* points, int n,
                                 const float plane[4], float dist_thresh) {
    int nf = 0;
    float thresh2 = dist_thresh * dist_thresh;
    for (int i = 0; i < n; i++) {
        float d = plane[0]*points[i].x + plane[1]*points[i].y
                + plane[2]*points[i].z + plane[3];
        if (d*d > thresh2) {
            if (i != nf) points[nf] = points[i];
            nf++;
        }
    }
    return nf;
}

/* ══════════════════════════════════════════════════════════ */
/*  Public API                                                */
/* ══════════════════════════════════════════════════════════ */

void dbscan_init(DbscanCluster* db, float eps, int min_pts) {
    if (!db) return;
    memset(db, 0, sizeof(*db));
    db->eps = eps;
    db->min_pts = min_pts;
    db->ground_z_thresh = 0.3f;
    db->ground_mode            = GROUND_REMOVE_RANSAC;
    db->ransac_max_iter        = 100;
    db->ransac_dist_thresh     = 0.2f;
    db->ransac_min_inlier_ratio = 0.3f;
}

void dbscan_set_ground_thresh(DbscanCluster* db, float z_thresh) {
    if (!db) return;
    db->ground_z_thresh = z_thresh;
    db->ground_mode = GROUND_REMOVE_ZCUT;
}

void dbscan_set_ground_mode(DbscanCluster* db, GroundRemoveMode mode) {
    if (!db) return;
    db->ground_mode = mode;
}

void dbscan_set_ransac(DbscanCluster* db, int max_iter,
                        float dist_thresh, float min_inlier_ratio) {
    if (!db) return;
    db->ground_mode            = GROUND_REMOVE_RANSAC;
    db->ransac_max_iter        = max_iter;
    db->ransac_dist_thresh     = dist_thresh;
    db->ransac_min_inlier_ratio = min_inlier_ratio;
}

static int point_usable(const Point3D* p) {
    return isfinite(p->x) && isfinite(p->y) && isfinite(p->z) &&
           isfinite(p->intensity) &&
           fabsf(p->x) <= DBSCAN_COORD_MAX &&
           fabsf(p->y) <= DBSCAN_COORD_MAX &&
           fabsf(p->z) <= DBSCAN_COORD_MAX;
}

/* 候选打包 {count, idx} 排序：比较器零上下文。旧文件级
 * g_sort_counts 使不同实例并发（lidar+stereo 同 pipeline
 * dlopen 多线程）互相覆盖/清 NULL，堆越界/UAF（两席 ASan
 * 实锤）；同一实例仍单线程契约（labels/clusters 实例内
 * 工作区），不同实例并发安全。 */
typedef struct { int count; int idx; } CandEntry;
static int cand_cmp(const void* a, const void* b) {
    const CandEntry* ca = (const CandEntry*)a;
    const CandEntry* cb = (const CandEntry*)b;
    if (ca->count != cb->count) return (ca->count < cb->count) ? 1 : -1;
    return (ca->idx < cb->idx) ? -1 : (ca->idx > cb->idx) ? 1 : 0;
}

int dbscan_run(DbscanCluster* db, Point3D* points, int n_points) {
    if (!db) return -1;
    /* 先清陈旧结果：任何失败/早退都不留上一帧簇冒充本帧 */
    db->n_clusters = 0;
    db->dropped_nonfinite = 0;
    db->clusters_truncated = 0;
    db->clusters_dropped_small = 0;
    db->ground_removed = 0;

    if (!points || n_points < 0 || n_points > DBSCAN_MAX_POINTS) return -1;
    if (n_points == 0) return 0;
    if (!isfinite(db->eps) || db->eps < DBSCAN_EPS_MIN ||
        db->eps > DBSCAN_EPS_MAX) return -1;
    if (db->min_pts < 1 || db->min_pts > DBSCAN_MAX_POINTS) return -1;
    if (db->ground_mode != GROUND_REMOVE_NONE &&
        db->ground_mode != GROUND_REMOVE_ZCUT &&
        db->ground_mode != GROUND_REMOVE_RANSAC) return -1;
    /* 地面参数量程与 eps/min_pts 同口径：只查有限不查量程时
     * ransac_dist_thresh=1e30 整帧点被当作地面删光、nc=0
     * 冒充无障碍（两席亲跑实锤）；max_iter 上限防配置面
     * CPU 放大（100000 iter x 131072 点）。 */
    if (db->ground_mode == GROUND_REMOVE_ZCUT &&
        (!isfinite(db->ground_z_thresh) ||
         db->ground_z_thresh < -100.0f ||
         db->ground_z_thresh > 100.0f)) return -1;
    if (db->ground_mode == GROUND_REMOVE_RANSAC &&
        (db->ransac_max_iter < 1 || db->ransac_max_iter > 10000 ||
         !isfinite(db->ransac_dist_thresh) ||
         db->ransac_dist_thresh <= 0.0f ||
         db->ransac_dist_thresh > 10.0f ||
         !isfinite(db->ransac_min_inlier_ratio) ||
         db->ransac_min_inlier_ratio < 0.0f ||
         db->ransac_min_inlier_ratio > 1.0f)) return -1;

    /* ── 第0步: 剔除非有限/量程外点（原地压紧，计数显形） ── */
    int nf = 0;
    for (int i = 0; i < n_points; i++) {
        if (point_usable(&points[i])) {
            if (i != nf) points[nf] = points[i];
            nf++;
        } else {
            db->dropped_nonfinite++;
        }
    }
    if (nf == 0) return 0;

    /* ── 第1步: 地面去除 ── */
    int nf_before_ground = nf;
    if (db->ground_mode == GROUND_REMOVE_RANSAC) {
        float plane[4];
        int n_ground = ransac_fit_ground(points, nf,
                                          db->ransac_max_iter,
                                          db->ransac_dist_thresh,
                                          db->ransac_min_inlier_ratio,
                                          plane);
        if (n_ground > 0) {
            nf = ransac_remove_ground(points, nf, plane, db->ransac_dist_thresh);
            db->ground_plane[0] = plane[0]; db->ground_plane[1] = plane[1];
            db->ground_plane[2] = plane[2]; db->ground_plane[3] = plane[3];
        }
        if (n_ground < 10 && nf > 100) {
            float zsamples[200];
            int zcnt = 0;
            int step = nf / 200;
            if (step < 1) step = 1;
            for (int i = 0; i < nf && zcnt < 200; i += step)
                zsamples[zcnt++] = points[i].z;
            for (int i = 0; i < zcnt - 1; i++)
                for (int j = i + 1; j < zcnt; j++)
                    if (zsamples[i] > zsamples[j]) {
                        float t = zsamples[i]; zsamples[i] = zsamples[j]; zsamples[j] = t;
                    }
            float z_cut = zsamples[zcnt * 2 / 10];
            int kept = 0;
            for (int i = 0; i < nf; i++) {
                if (points[i].z > z_cut + 0.25f) {
                    if (i != kept) points[kept] = points[i];
                    kept++;
                }
            }
            nf = kept;
            db->ground_plane[0] = 0; db->ground_plane[1] = 0;
            db->ground_plane[2] = 1; db->ground_plane[3] = -z_cut;
        }
    } else if (db->ground_mode == GROUND_REMOVE_ZCUT) {
        int kept = 0;
        for (int i = 0; i < nf; i++) {
            if (points[i].z > db->ground_z_thresh) {
                if (i != kept) points[kept] = points[i];
                kept++;
            }
        }
        nf = kept;
    }

    db->ground_removed = nf_before_ground - nf;
    if (nf < db->min_pts) return 0;

    /* ── 第2步: 网格 + 工作区（全堆分配） ── */
    GridIndex grid;
    if (grid_build(&grid, points, nf, db->eps) != 0) return -1;
    int* queue = (int*)malloc((size_t)nf * sizeof(int));
    int* neighbors = (int*)malloc((size_t)nf * sizeof(int));
    uint8_t* queued = (uint8_t*)calloc((size_t)nf, 1);
    if (!queue || !neighbors || !queued) {
        free(queue); free(neighbors); free(queued);
        grid_free(&grid);
        return -1;
    }

    /* ── 第3步: DBSCAN ── */
    /* labels: 0=未访问, -1=噪声（可被扩张回收为边界点）, >0=聚类ID */
    memset(db->labels, 0, sizeof(int) * (size_t)nf);
    int cluster_id = 0;
    for (int i = 0; i < nf; i++) {
        if (db->labels[i] != 0) continue;
        int nb_count = grid_region_query(neighbors, &grid, points, i, db->eps);
        if (nb_count < db->min_pts) {
            db->labels[i] = -1;
        } else {
            cluster_id++;
            dbscan_expand(i, cluster_id, db->labels, points,
                          &grid, db->eps, db->min_pts,
                          queue, queued, neighbors);
        }
    }
    free(queue);
    free(neighbors);
    free(queued);
    grid_free(&grid);
    if (cluster_id == 0) return 0;

    /* ── 第4步: 按簇收集点索引（单缓冲 nf，总量有界） ── */
    int* counts = (int*)calloc((size_t)cluster_id, sizeof(int));
    int* offsets = (int*)malloc((size_t)cluster_id * sizeof(int));
    int* indices = (int*)malloc((size_t)nf * sizeof(int));
    int* cursor = (int*)malloc((size_t)cluster_id * sizeof(int));
    if (!counts || !offsets || !indices || !cursor) {
        free(counts); free(offsets); free(indices); free(cursor);
        return -1;
    }
    for (int i = 0; i < nf; i++)
        if (db->labels[i] > 0) counts[db->labels[i] - 1]++;
    int off = 0;
    for (int c = 0; c < cluster_id; c++) {
        offsets[c] = off;
        cursor[c] = off;
        off += counts[c];
    }
    for (int i = 0; i < nf; i++)
        if (db->labels[i] > 0)
            indices[cursor[db->labels[i] - 1]++] = i;
    free(cursor);

    /* 选点数最大的 DBSCAN_MAX_CLUSTERS 簇（旧实现按扫描序取
     * 前 96 且静默丢其余；现截断计数显形） */
    int eligible = 0;
    for (int c = 0; c < cluster_id; c++)
        if (counts[c] >= db->min_pts) eligible++;

    /* 选簇回填：候选按点数降序排序一次（O(C log C)），再顺序
     * 回填——小包围盒簇丢弃后继续取下一簇，直到凑满
     * MAX_CLUSTERS 或候选耗尽。两代旧实现各错一格：只跑 want
     * 次时 96 个小簇把名额全空置、有效簇被挤掉返回 0；
     * while 回填每轮全扫找最大时，20000 个小簇单帧二次方
     * 扫描 0.4s+（两席亲跑实锤），最坏 32768 小簇秒级停顿
     * 且消费方时间预算在 dbscan_run 返回后才判定、挡不住。 */
    CandEntry* cand = (CandEntry*)malloc((size_t)cluster_id * sizeof(CandEntry));
    if (!cand) {
        free(counts); free(offsets); free(indices);
        return -1;
    }
    int n_cand = 0;
    for (int c = 0; c < cluster_id; c++)
        if (counts[c] >= db->min_pts) {
            cand[n_cand].count = counts[c];
            cand[n_cand].idx = c;
            n_cand++;
        }
    /* 点数降序、同点数簇号升序（确定性序，不依赖 qsort 稳定性） */
    qsort(cand, (size_t)n_cand, sizeof(CandEntry), cand_cmp);
    int valid = 0;
    for (int i = 0; i < n_cand && valid < DBSCAN_MAX_CLUSTERS; i++) {
        int best = cand[i].idx;
        ClusterBounds cb;
        fit_bounding_box(&cb, points, indices + offsets[best], counts[best]);
        if (cb.width < 0.2f && cb.length < 0.2f) {
            db->clusters_dropped_small++;
            continue;
        }
        db->clusters[valid++] = cb;
    }
    free(cand);
    /* 截断记账：eligible = 交付 + 小簇丢弃 + 截断，三账对平 */
    db->clusters_truncated =
        eligible - valid - db->clusters_dropped_small;
    free(counts);
    free(offsets);
    free(indices);

    db->n_clusters = valid;
    return valid;
}

const ClusterBounds* dbscan_get_cluster(const DbscanCluster* db, int idx) {
    if (!db || idx < 0 || idx >= db->n_clusters) return NULL;
    return &db->clusters[idx];
}

int dbscan_cluster_count(const DbscanCluster* db) {
    return db ? db->n_clusters : 0;
}
