/**
 * @file obstacle_detection_postprocess.cpp
 * @brief Implementation of 3D obstacle post-processing.
 */

#include "obstacle_detection_postprocess.h"
#include "road_geometry.h"
#include "perception_contract.h"  /* R14 score/heading/截断单源 */

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace apollo {
namespace perception {
namespace postprocess {

namespace {

struct Point2D {
    float x{0.0f};
    float y{0.0f};
};

inline float Cross2D(const Point2D& o, const Point2D& a, const Point2D& b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

inline float PolygonArea(const std::vector<Point2D>& poly) {
    if (poly.size() < 3) return 0.0f;
    float area = 0.0f;
    for (size_t i = 0; i < poly.size(); ++i) {
        size_t j = (i + 1) % poly.size();
        area += poly[i].x * poly[j].y - poly[j].x * poly[i].y;
    }
    return std::abs(area) * 0.5f;
}

// Line segment intersection for polygon clipping
Point2D ComputeIntersection(const Point2D& p1, const Point2D& p2,
                            const Point2D& c1, const Point2D& c2) {
    float a1 = p2.y - p1.y;
    float b1 = p1.x - p2.x;
    float c_val1 = a1 * p1.x + b1 * p1.y;

    float a2 = c2.y - c1.y;
    float b2 = c1.x - c2.x;
    float c_val2 = a2 * c1.x + b2 * c1.y;

    float det = a1 * b2 - a2 * b1;
    if (std::abs(det) < 1e-7f) {
        return p1;
    }
    return {(b2 * c_val1 - b1 * c_val2) / det, (a1 * c_val2 - a2 * c_val1) / det};
}

// Sutherland-Hodgman convex polygon clipping
std::vector<Point2D> ClipConvexPolygon(const std::vector<Point2D>& subject,
                                      const std::vector<Point2D>& clip) {
    std::vector<Point2D> output = subject;
    for (size_t i = 0; i < clip.size(); ++i) {
        if (output.empty()) break;
        std::vector<Point2D> input = output;
        output.clear();

        Point2D c1 = clip[i];
        Point2D c2 = clip[(i + 1) % clip.size()];

        for (size_t j = 0; j < input.size(); ++j) {
            Point2D p1 = input[j];
            Point2D p2 = input[(j + 1) % input.size()];

            float cross_p1 = Cross2D(c1, c2, p1);
            float cross_p2 = Cross2D(c1, c2, p2);

            bool p1_in = (cross_p1 >= -1e-6f);
            bool p2_in = (cross_p2 >= -1e-6f);

            if (p1_in && p2_in) {
                output.push_back(p2);
            } else if (p1_in && !p2_in) {
                output.push_back(ComputeIntersection(p1, p2, c1, c2));
            } else if (!p1_in && p2_in) {
                output.push_back(ComputeIntersection(p1, p2, c1, c2));
                output.push_back(p2);
            }
        }
    }
    return output;
}

std::vector<Point2D> GetBoxVertices2D(const BoundingBox3D& box) {
    float cos_h = std::cos(box.heading);
    float sin_h = std::sin(box.heading);
    float hl = box.length * 0.5f;
    float hw = box.width * 0.5f;

    std::vector<Point2D> pts(4);
    // CCW vertices
    pts[0] = {box.x - hl * cos_h + hw * sin_h, box.y - hl * sin_h - hw * cos_h};
    pts[1] = {box.x + hl * cos_h + hw * sin_h, box.y + hl * sin_h - hw * cos_h};
    pts[2] = {box.x + hl * cos_h - hw * sin_h, box.y + hl * sin_h + hw * cos_h};
    pts[3] = {box.x - hl * cos_h - hw * sin_h, box.y - hl * sin_h + hw * cos_h};
    return pts;
}

/* R14 候选值域门：score 已归一 [0,1]、heading 量级帽、
 * det 字段域（perception_det_domain_ok 单源，world_y 以
 * 车体系 y 代入更严）。任一超域整帧拒绝——有限极大
 * score/速度/尺寸不钳成貌似合理假目标。heading 先过
 * 量级帽、归一化后才进 det 域 ±π 判定。 */
bool CandidateDomainOk(const BoundingBox3D& box) {
    if (!perception_score_ok(box.score)) return false;
    if (!perception_heading_ok((double)box.heading)) return false;
    double heading_norm = 0.0;
    if (!perception_heading_normalize((double)box.heading,
                                      &heading_norm))
        return false;
    if (box.class_id < 0 || box.class_id > 3) return false;
    return perception_det_domain_ok(
        box.x, box.y, box.vx, box.vy, box.width, box.length,
        box.score, box.y, box.z, box.height,
        (float)heading_norm) != 0;
}

} // namespace

ObstacleDetectionPostprocess::ObstacleDetectionPostprocess() = default;

bool ObstacleDetectionPostprocess::Init(const PostprocessConfig& config) {
    /* R14 配置域门：阈值/容量/外参/车道几何写错
     * Init 失败，不静默回默认或带病上岗。max_output
     * 超 ObstacleList 128 槽旧口径 Populate 越界写；
     * sensor_yaw 极大旧口径 Transform while 死循环。 */
    if (!perception_score_ok(config.score_threshold) ||
        !perception_score_ok(config.nms_iou_threshold) ||
        config.max_candidates < 1 || config.max_candidates > 4096 ||
        config.max_output_boxes < 1 || config.max_output_boxes > 128 ||
        !std::isfinite(config.track_match_dist_m) ||
        config.track_match_dist_m <= 0.0f ||
        config.track_match_dist_m > 100.0f ||
        !std::isfinite(config.extrinsic.sensor_dx) ||
        !std::isfinite(config.extrinsic.sensor_dy) ||
        !std::isfinite(config.extrinsic.sensor_dz) ||
        std::abs(config.extrinsic.sensor_dx) > 100.0f ||
        std::abs(config.extrinsic.sensor_dy) > 100.0f ||
        std::abs(config.extrinsic.sensor_dz) > 100.0f ||
        !perception_heading_ok((double)config.extrinsic.sensor_yaw) ||
        !perception_road_geometry_ok(
            (double)config.default_lane_geo.num_lanes,
            config.default_lane_geo.lane_width) ||
        (config.default_lane_geo.road_oneway != 0 &&
         config.default_lane_geo.road_oneway != 1)) {
        return false;
    }
    config_ = config;
    active_tracks_.clear();
    next_track_id_ = 1;
    latency_ms_ = 0.0;
    return true;
}

float ObstacleDetectionPostprocess::ComputeBEVIoU(const BoundingBox3D& a, const BoundingBox3D& b) {
    float area_a = a.length * a.width;
    float area_b = b.length * b.width;
    if (area_a <= 1e-6f || area_b <= 1e-6f) return 0.0f;

    // Fast path: axis-aligned boxes
    if (std::abs(a.heading) < 1e-4f && std::abs(b.heading) < 1e-4f) {
        float x_overlap = std::max(0.0f,
            std::min(a.x + a.length * 0.5f, b.x + b.length * 0.5f) -
            std::max(a.x - a.length * 0.5f, b.x - b.length * 0.5f));
        float y_overlap = std::max(0.0f,
            std::min(a.y + a.width * 0.5f, b.y + b.width * 0.5f) -
            std::max(a.y - a.width * 0.5f, b.y - b.width * 0.5f));
        float inter = x_overlap * y_overlap;
        float union_area = area_a + area_b - inter;
        return (union_area > 1e-6f) ? (inter / union_area) : 0.0f;
    }

    // General oriented 2D polygon intersection
    auto poly_a = GetBoxVertices2D(a);
    auto poly_b = GetBoxVertices2D(b);

    auto inter_poly = ClipConvexPolygon(poly_a, poly_b);
    float inter_area = PolygonArea(inter_poly);

    float union_area = area_a + area_b - inter_area;
    if (union_area <= 1e-6f) return 0.0f;
    return inter_area / union_area;
}

float ObstacleDetectionPostprocess::Compute3DIoU(const BoundingBox3D& a, const BoundingBox3D& b) {
    float bev_iou = ComputeBEVIoU(a, b);
    if (bev_iou <= 1e-6f) return 0.0f;

    // If heights are zero or negligible, treat as 2D BEV IoU
    if (a.height <= 1e-4f || b.height <= 1e-4f) {
        return bev_iou;
    }

    float z_min_a = a.z - a.height * 0.5f;
    float z_max_a = a.z + a.height * 0.5f;
    float z_min_b = b.z - b.height * 0.5f;
    float z_max_b = b.z + b.height * 0.5f;

    float z_overlap = std::max(0.0f, std::min(z_max_a, z_max_b) - std::max(z_min_a, z_min_b));
    if (z_overlap <= 1e-6f) return 0.0f;

    float vol_a = a.length * a.width * a.height;
    float vol_b = b.length * b.width * b.height;

    // Estimate intersection volume from BEV intersection area * z_overlap
    float area_a = a.length * a.width;
    float area_b = b.length * b.width;
    float inter_area = bev_iou * (area_a + area_b) / (1.0f + bev_iou);
    float vol_inter = inter_area * z_overlap;

    float vol_union = vol_a + vol_b - vol_inter;
    if (vol_union <= 1e-6f) return 0.0f;
    return vol_inter / vol_union;
}

void ObstacleDetectionPostprocess::ApplyNMS(std::vector<BoundingBox3D>& candidates,
                                           float iou_threshold,
                                           bool use_3d_iou,
                                           bool class_independent) {
    if (candidates.size() <= 1) return;

    // Sort descending by score
    std::sort(candidates.begin(), candidates.end(),
              [](const BoundingBox3D& a, const BoundingBox3D& b) {
                  return a.score > b.score;
              });

    std::vector<bool> suppressed(candidates.size(), false);
    std::vector<BoundingBox3D> selected;

    for (size_t i = 0; i < candidates.size(); ++i) {
        if (suppressed[i]) continue;
        selected.push_back(candidates[i]);

        for (size_t j = i + 1; j < candidates.size(); ++j) {
            if (suppressed[j]) continue;

            if (!class_independent && candidates[i].class_id != candidates[j].class_id) {
                continue;
            }

            float iou = use_3d_iou ? Compute3DIoU(candidates[i], candidates[j])
                                   : ComputeBEVIoU(candidates[i], candidates[j]);

            if (iou > iou_threshold) {
                suppressed[j] = true;
            }
        }
    }

    candidates = std::move(selected);
}

bool ObstacleDetectionPostprocess::ExtractCandidates(
        const inference::TensorOutput& output,
        std::vector<BoundingBox3D>& candidates,
        LaneGeometry& extracted_lane_geo,
        bool& truncated) {
    candidates.clear();
    truncated = false;
    /* 入参车道几何为基底（Process 显式 lane_geo 不得被默认覆盖）。 */

    /* 1. boxes 张量：缺席/形状损坏是模型失败（整帧
     * 拒绝），不冒充确证空场景。布局只认 7/9/11 列，
     * rank 只认 [N,F] 或 [1,N,F]，数据元素数须与
     * 形状逐字对账（旧口径 rank>=2 截读、数据不足
     * 越界读、n_feats<7 造默认盒）。 */
    const inference::Tensor* boxes_tensor = output.GetTensor("boxes_3d");
    if (!boxes_tensor) boxes_tensor = output.GetTensor("detections");
    if (!boxes_tensor) boxes_tensor = output.GetTensor("boxes");
    if (!boxes_tensor && output.Size() > 0) boxes_tensor = output.GetTensor(0);
    if (!boxes_tensor) return false;

    const auto& shape = boxes_tensor->Shape();
    int64_t n_boxes = 0;
    int64_t n_feats = 0;
    if (shape.size() == 2) {
        n_boxes = shape[0];
        n_feats = shape[1];
    } else if (shape.size() == 3 && shape[0] == 1) {
        n_boxes = shape[1];
        n_feats = shape[2];
    } else {
        return false;
    }
    /* R15 行数上限：max_candidates 配置帽 4096，全行
     * 扫描面给 16 倍余量；超限是模型损坏整帧拒绝，
     * 也封死 n_boxes*n_feats 乘法溢出绕过数据对账。 */
    if (n_boxes < 0 || n_boxes > 65536 ||
        (n_feats != 7 && n_feats != 9 && n_feats != 11))
        return false;
    if (n_boxes > 0 &&
        boxes_tensor->Data().size() !=
            static_cast<size_t>(n_boxes) *
                static_cast<size_t>(n_feats))
        return false;
    const float* data = boxes_tensor->RawData();
    if (n_boxes > 0 && !data) return false;

    /* 超 max_candidates 截断显形（truncated 回填）；
     * R15 全部行（含低分行、超容量行）逐行过
     * CandidateDomainOk 全字段门——旧口径只扫
     * score/heading/class，超容量行 vx=1e30 被截断
     * 吞掉整帧放行、低分行几何毒值被 FilterByScore
     * 静默过滤，与 bev_post 全字段口径分叉。 */
    if (n_boxes > config_.max_candidates) truncated = true;
    candidates.reserve(static_cast<size_t>(
        std::min<int64_t>(n_boxes, config_.max_candidates)));
    for (int64_t i = 0; i < n_boxes; ++i) {
        const float* row = data + i * n_feats;
        BoundingBox3D box;
        float class_raw = 0.0f;
        if (n_feats == 11) {
            box.x = row[0]; box.y = row[1]; box.z = row[2];
            box.width = row[3]; box.length = row[4];
            box.height = row[5]; box.heading = row[6];
            box.vx = row[7]; box.vy = row[8];
            box.score = row[9]; class_raw = row[10];
        } else if (n_feats == 9) {
            box.x = row[0]; box.y = row[1]; box.z = row[2];
            box.width = row[3]; box.length = row[4];
            box.height = row[5]; box.heading = row[6];
            box.score = row[7]; class_raw = row[8];
        } else {  /* 7 列无 heading/速度/class */
            box.x = row[0]; box.y = row[1]; box.z = row[2];
            box.width = row[3]; box.length = row[4];
            box.height = row[5]; box.score = row[6];
        }
        /* class 毛值先验后 cast：round(1e30) 强转 UB。 */
        if (!std::isfinite(class_raw) ||
            class_raw != std::round(class_raw) ||
            class_raw < 0.0f || class_raw > 3.0f)
            return false;
        box.class_id = static_cast<int>(class_raw);
        /* R15 全行全字段扫描（含低分行与超容量行）：
         * score/heading/几何/速度/尺寸任一超域整帧
         * 拒绝，不被截断/低分过滤吞掉。 */
        if (!CandidateDomainOk(box))
            return false;
        if (i < config_.max_candidates)
            candidates.push_back(box);
    }

    /* 2. lane geometry 张量（可选）：在场须形状/数据
     * 对账且系数有限，损坏不静默回默认车道。 */
    const inference::Tensor* lane_t = output.GetTensor("lane_geometry");
    if (!lane_t) lane_t = output.GetTensor("lanes");
    if (lane_t) {
        const auto& lshape = lane_t->Shape();
        if (lshape.size() != 2) return false;
        const int64_t num_lanes = lshape[0];
        const int64_t num_coeffs = lshape[1];
        if (!perception_road_geometry_ok(
                (double)num_lanes,
                extracted_lane_geo.lane_width) ||
            num_coeffs < 1 || num_coeffs > 16 ||
            lane_t->Data().size() !=
                static_cast<size_t>(num_lanes) *
                    static_cast<size_t>(num_coeffs))
            return false;
        const float* l_data = lane_t->RawData();
        if (!l_data) return false;
        /* R15 系数量级门（契约单源 |c|<=1e4）：旧口径
         * 只验有限，1e30 系数整帧放行。 */
        for (size_t i = 0; i < lane_t->Data().size(); ++i)
            if (!perception_lane_coeff_ok(l_data[i])) return false;
        extracted_lane_geo.num_lanes = static_cast<int>(num_lanes);
        extracted_lane_geo.lane_polynomials.clear();
        for (int64_t i = 0; i < num_lanes; ++i) {
            std::vector<float> coeffs(l_data + i * num_coeffs,
                                      l_data + (i + 1) * num_coeffs);
            extracted_lane_geo.lane_polynomials.push_back(coeffs);
        }
        if (num_lanes >= 2) {
            double dist = std::abs(
                (double)extracted_lane_geo.lane_polynomials[0][0] -
                (double)extracted_lane_geo.lane_polynomials[1][0]);
            if (dist > 1.0 && dist < 10.0 &&
                perception_road_geometry_ok((double)num_lanes, dist))
                extracted_lane_geo.lane_width = dist;
        }
    }
    return true;
}

void ObstacleDetectionPostprocess::FilterByScore(std::vector<BoundingBox3D>& candidates, float threshold) {
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(),
        [threshold](const BoundingBox3D& box) {
            return box.score < threshold;
        }), candidates.end());
}

bool ObstacleDetectionPostprocess::TransformToEgoFrame(
        std::vector<BoundingBox3D>& boxes,
        const ExtrinsicParams& ext) {
    /* R14 heading 有界：外参 yaw 与每盒 heading 先过
     * 量级帽，归一化走 remainder O(1) 单源。旧口径
     * float 极大角 while 减 2π 不变真死循环，且外参
     * 为零时早返回、极大 heading 原样直入出口。
     * 变换后坐标/速度仍须有限（旋转不放大，纵深）。 */
    if (!perception_heading_ok((double)ext.sensor_yaw) ||
        !std::isfinite(ext.sensor_dx) ||
        !std::isfinite(ext.sensor_dy) ||
        !std::isfinite(ext.sensor_dz))
        return false;
    const bool identity =
        std::abs(ext.sensor_dx) < 1e-4f &&
        std::abs(ext.sensor_dy) < 1e-4f &&
        std::abs(ext.sensor_dz) < 1e-4f &&
        std::abs(ext.sensor_yaw) < 1e-4f;
    const float cos_yaw = std::cos(ext.sensor_yaw);
    const float sin_yaw = std::sin(ext.sensor_yaw);

    for (auto& box : boxes) {
        if (!perception_heading_ok((double)box.heading))
            return false;
        double heading_norm = 0.0;
        if (!perception_heading_normalize(
                (double)box.heading + (double)ext.sensor_yaw,
                &heading_norm))
            return false;
        if (!identity) {
            const float ego_x = box.x * cos_yaw - box.y * sin_yaw +
                                ext.sensor_dx;
            const float ego_y = box.x * sin_yaw + box.y * cos_yaw +
                                ext.sensor_dy;
            const float ego_z = box.z + ext.sensor_dz;
            const float ego_vx = box.vx * cos_yaw - box.vy * sin_yaw;
            const float ego_vy = box.vx * sin_yaw + box.vy * cos_yaw;
            if (!std::isfinite(ego_x) || !std::isfinite(ego_y) ||
                !std::isfinite(ego_z) || !std::isfinite(ego_vx) ||
                !std::isfinite(ego_vy))
                return false;
            box.x = ego_x;
            box.y = ego_y;
            box.z = ego_z;
            box.vx = ego_vx;
            box.vy = ego_vy;
        }
        box.heading = (float)heading_norm;
    }
    return true;
}

void ObstacleDetectionPostprocess::AssignLaneAndHint(std::vector<BoundingBox3D>& boxes,
                                                    const LaneGeometry& lane_geo,
                                                    double ego_y) {
    int n_lanes = lane_geo.num_lanes > 0 ? lane_geo.num_lanes : 2;
    double lw = lane_geo.lane_width > 0.0 ? lane_geo.lane_width : 3.5;
    const double side_offset = lane_group_side_offset(n_lanes, lw,
                                                      lane_geo.road_oneway);

    // Ego lane calculation from ego_y（含单向路 side_offset，与规划/行为同源）
    int ego_idx = lane_idx_from_y(ego_y, n_lanes, lw, 0.0, side_offset);

    for (auto& box : boxes) {
        // World lateral position = ego_y + box.y
        double world_y = ego_y + box.y;
        int idx = lane_idx_from_y(world_y, n_lanes, lw, 0.0, side_offset);

        box.lane_id = static_cast<int8_t>(idx);
        box.obs_lane_match_hint = (std::abs(idx - ego_idx) <= 1);
    }
}

void ObstacleDetectionPostprocess::UpdateTracking(std::vector<BoundingBox3D>& boxes) {
    float max_dist_sq = config_.track_match_dist_m * config_.track_match_dist_m;
    size_t num_existing = active_tracks_.size();
    std::vector<bool> matched_tracks(num_existing, false);
    std::vector<TrackedObject> new_tracks;

    for (auto& box : boxes) {
        float min_dist_sq = std::numeric_limits<float>::max();
        int best_idx = -1;

        for (size_t t = 0; t < num_existing; ++t) {
            if (matched_tracks[t]) continue;
            if (active_tracks_[t].class_id != box.class_id) continue;

            float dx = box.x - active_tracks_[t].last_x;
            float dy = box.y - active_tracks_[t].last_y;
            float dist_sq = dx * dx + dy * dy;

            if (dist_sq < min_dist_sq && dist_sq < max_dist_sq) {
                min_dist_sq = dist_sq;
                best_idx = static_cast<int>(t);
            }
        }

        if (best_idx >= 0) {
            box.track_id = active_tracks_[best_idx].track_id;
            active_tracks_[best_idx].last_x = box.x;
            active_tracks_[best_idx].last_y = box.y;
            active_tracks_[best_idx].missing_frames = 0;
            matched_tracks[best_idx] = true;
        } else {
            box.track_id = next_track_id_++;
            TrackedObject new_track;
            new_track.track_id = box.track_id;
            new_track.last_x = box.x;
            new_track.last_y = box.y;
            new_track.class_id = box.class_id;
            new_track.missing_frames = 0;
            new_tracks.push_back(new_track);
        }
    }

    // Age missing tracks among existing tracks
    for (size_t t = 0; t < num_existing; ++t) {
        if (!matched_tracks[t]) {
            active_tracks_[t].missing_frames++;
        }
    }

    // Append newly allocated tracks
    for (const auto& trk : new_tracks) {
        active_tracks_.push_back(trk);
    }

    // Remove tracks absent for > 5 frames
    active_tracks_.erase(std::remove_if(active_tracks_.begin(), active_tracks_.end(),
        [](const TrackedObject& trk) {
            return trk.missing_frames > 5;
        }), active_tracks_.end());
}

bool ObstacleDetectionPostprocess::PopulateObstacleList(
        const std::vector<BoundingBox3D>& boxes,
        ObstacleList& out_list,
        uint32_t frame_id,
        uint64_t timestamp_us,
        bool truncated) {
    std::memset(&out_list, 0, sizeof(ObstacleList));
    out_list.frame_id = frame_id;
    out_list.timestamp_us = timestamp_us;

    /* R14 截断显形 + 容量纵深：上限封顶 ObstacleList
     * 128 槽（config 已验 [1,128]，此处防直调改配），
     * 超容量置 TRUNCATED 位不与确证全集同形；写入前
     * 全盒过值域门，超容量毒盒不被截断吞掉。 */
    const size_t cap = std::min<size_t>(
        config_.max_output_boxes > 0
            ? static_cast<size_t>(config_.max_output_boxes) : 0,
        sizeof(out_list.obstacles) / sizeof(out_list.obstacles[0]));
    for (const auto& box : boxes) {
        if (!CandidateDomainOk(box)) {
            out_list.count = 0;
            return false;
        }
    }
    const uint32_t count =
        static_cast<uint32_t>(std::min(boxes.size(), cap));
    out_list.count = count;
    if (truncated || boxes.size() > cap)
        out_list.degraded = (uint8_t)(
            out_list.degraded | PERCEPTION_DEGRADED_TRUNCATED);

    for (uint32_t i = 0; i < count; ++i) {
        const auto& src = boxes[i];
        Obstacle& dst = out_list.obstacles[i];

        dst.id = src.track_id;
        dst.x = src.x;
        dst.y = src.y;
        dst.vx = src.vx;
        dst.vy = src.vy;
        dst.width = src.width;
        dst.length = src.length;
        dst.lane_id = src.lane_id;

        // Map class_id to ObstacleType enum (from adas_msgs_gen.h)
        switch (src.class_id) {
            case 0:
                dst.type = static_cast<int8_t>(OBJ_TYPE_VEHICLE);
                break;
            case 1:
                dst.type = static_cast<int8_t>(OBJ_TYPE_PEDESTRIAN);
                break;
            case 2:
                dst.type = static_cast<int8_t>(OBJ_TYPE_CYCLIST);
                break;
            case 3:
                dst.type = static_cast<int8_t>(OBJ_TYPE_CONSTRUCTION);
                break;
            default:
                dst.type = static_cast<int8_t>(OBJ_TYPE_UNKNOWN);
                break;
        }

        dst.confidence = src.score;
        dst.obs_lane_match_hint = src.obs_lane_match_hint;
        dst.z = src.z;
        dst.height = src.height;
        dst.heading = src.heading;
    }
    return true;
}

bool ObstacleDetectionPostprocess::Process(const inference::TensorOutput& model_output,
                                          ObstacleList& out_list,
                                          uint32_t frame_id,
                                          uint64_t timestamp_us) {
    return Process(model_output, config_.default_lane_geo, 0.0, out_list, frame_id, timestamp_us);
}

bool ObstacleDetectionPostprocess::Process(const inference::TensorOutput& model_output,
                                          const LaneGeometry& lane_geo,
                                          double ego_y,
                                          ObstacleList& out_list,
                                          uint32_t frame_id,
                                          uint64_t timestamp_us) {
    auto start_time = std::chrono::high_resolution_clock::now(); /* wall-clock-prof */

    /* 失败语义：整帧拒绝返回 false 且 out count 清零，
     * 不发确证空帧假清（契约 §1 同口径）。 */
    auto fail = [&]() {
        std::memset(&out_list, 0, sizeof(ObstacleList));
        out_list.frame_id = frame_id;
        out_list.timestamp_us = timestamp_us;
        auto end_time = std::chrono::high_resolution_clock::now();
        latency_ms_ = std::chrono::duration<double, std::milli>(
                          end_time - start_time).count();
        if (latency_ms_ <= 0.0) latency_ms_ = 0.01;
        return false;
    };
    if (!std::isfinite(ego_y) || std::abs(ego_y) > 1000000.0 ||
        !perception_road_geometry_ok((double)lane_geo.num_lanes,
                                     lane_geo.lane_width) ||
        (lane_geo.road_oneway != 0 && lane_geo.road_oneway != 1))
        return fail();

    std::vector<BoundingBox3D> candidates;
    LaneGeometry active_lane_geo = lane_geo;
    bool truncated = false;
    if (!ExtractCandidates(model_output, candidates,
                           active_lane_geo, truncated))
        return fail();

    FilterByScore(candidates, config_.score_threshold);

    /* 过滤后候选全字段值域门纵深（NMS 前，NaN 几何
     * 不进 IoU 排序）；全部行已在 Extract 全字段扫描，
     * 此处防 FilterByScore 后形态漂移。 */
    for (const auto& box : candidates)
        if (!CandidateDomainOk(box)) return fail();

    ApplyNMS(candidates, config_.nms_iou_threshold,
             config_.use_3d_iou, config_.class_independent_nms);

    if (!TransformToEgoFrame(candidates, config_.extrinsic))
        return fail();
    /* 变换后纵深复核（外参平移可把 x/y/z 推超域）。 */
    for (const auto& box : candidates)
        if (!CandidateDomainOk(box)) return fail();

    AssignLaneAndHint(candidates, active_lane_geo, ego_y);
    UpdateTracking(candidates);
    if (!PopulateObstacleList(candidates, out_list, frame_id,
                              timestamp_us, truncated))
        return fail();

    auto end_time = std::chrono::high_resolution_clock::now(); /* wall-clock-prof */
    latency_ms_ = std::chrono::duration<double, std::milli>(end_time - start_time).count();
    if (latency_ms_ <= 0.0) {
        latency_ms_ = 0.01;
    }
    return true;
}

} // namespace postprocess
} // namespace perception
} // namespace apollo
