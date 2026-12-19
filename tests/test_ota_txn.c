/**
 * test_ota_txn.c — ⑯ OTA 激活事务化失败注入负例
 *
 * 覆盖审计 H1-H4 的原绕过路径，断言每条都被拒且状态不变：
 *   1 垃圾模型拒绝          2 截断模型拒绝        3 NaN 权重拒绝
 *   4 哈希不符复制中止      5 目标不可写复制失败  6 符号链接源/目标
 *   7 模型根外路径/链接逃逸 8 命令文件不可信      9 learner NaN 标签/保存
 *  10 registry 原子写失败保原文件                11 正例全链路
 *
 * 独立编译（CMake 注册归 ⑰ 合并波，本刀不改 CMake）：
 *   gcc -O2 -Wall -Wextra -Imodules/adas_nodes tests/test_ota_txn.c -lm -o /tmp/test_ota_txn
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <sys/stat.h>
#include <limits.h>

#include "tiny_mlp.h"
#include "ota_txn.h"

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, name) do { \
    if (cond) { g_pass++; printf("PASS %s\n", name); } \
    else { g_fail++; printf("FAIL %s (line %d)\n", name, __LINE__); } \
} while (0)

static char g_dir[512];

static void write_file(const char* rel, const char* content) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", g_dir, rel);
    FILE* f = fopen(path, "w");
    if (!f) { perror(path); exit(2); }
    fputs(content, f);
    fclose(f);
}

static int read_file(const char* rel, char* buf, size_t cap) {
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/%s", g_dir, rel);
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = '\0';
    return (int)n;
}

static const char* kValidModel =
    "# flowengine-tinymlp v1\n"
    "in 4\n"
    "hidden 3\n"
    "out 1\n"
    "norm_mean 0 0 0 0\n"
    "norm_scale 1 1 1 1\n"
    "out_mean 0\n"
    "out_scale 1\n"
    "w1 0.1 0.2 0.3 0.4 0.5 0.6 0.7 0.8 0.9 1.0 1.1 1.2\n"
    "b1 0.01 0.02 0.03\n"
    "w2 0.5 -0.5 0.25\n"
    "b2 0.1\n";

static const char* kValidV3 =
    "# flowengine-tinymlp v3\n"
    "in 4\n"
    "hidden 3 2\n"
    "out 2\n"
    "w1 0.1 0.2 0.3 0.4 0.5 0.6 0.7 0.8 0.9 1.0 1.1 1.2\n"
    "b1 0.01 0.02 0.03\n"
    "w2 0.1 0.2 0.3 0.4 0.5 0.6\n"
    "b2 0.01 0.02\n"
    "w_out 0.5 -0.5 0.25 -0.25\n"
    "b_out 0.1 -0.1\n";

int main(void) {
    char tmpl[] = "/tmp/ota_txn_test_XXXXXX";
    if (!mkdtemp(tmpl)) { perror("mkdtemp"); return 2; }
    snprintf(g_dir, sizeof(g_dir), "%s", tmpl);
    char models[PATH_MAX], runtime[PATH_MAX], path[PATH_MAX], buf[8192];
    snprintf(models, sizeof(models), "%s/models", g_dir);
    mkdir(models, 0755);
    snprintf(runtime, sizeof(runtime), "%s/runtime_model.txt", g_dir);

    TinyMLP* m = (TinyMLP*)calloc(1, sizeof(TinyMLP));
    if (!m) return 2;

    /* 11 正例：合法模型严格校验通过（含 v3 多隐层） */
    write_file("models/good.txt", kValidModel);
    snprintf(path, sizeof(path), "%s/models/good.txt", g_dir);
    CHECK(tiny_mlp_load(m, path) == 0 && m->loaded == 1,
          "positive: valid model loads");
    write_file("models/good_v3.txt", kValidV3);
    snprintf(path, sizeof(path), "%s/models/good_v3.txt", g_dir);
    CHECK(tiny_mlp_load(m, path) == 0 && m->hidden_count == 2,
          "positive: v3 multi-layer model loads");

    /* 1 垃圾模型 */
    write_file("models/garbage.txt", "not a model at all\n");
    snprintf(path, sizeof(path), "%s/models/garbage.txt", g_dir);
    CHECK(tiny_mlp_load(m, path) != 0 && m->loaded == 0,
          "neg1: garbage model rejected");

    /* 2 截断模型（w1 少一半、缺 b2） */
    write_file("models/truncated.txt",
               "in 4\nhidden 3\nout 1\nw1 0.1 0.2 0.3\nb1 0 0 0\nw2 0.5 -0.5 0.25\n");
    snprintf(path, sizeof(path), "%s/models/truncated.txt", g_dir);
    CHECK(tiny_mlp_load(m, path) != 0 && m->loaded == 0,
          "neg2: truncated model rejected");

    /* 3 NaN/Inf 权重 */
    write_file("models/nan.txt",
               "in 4\nhidden 3\nout 1\n"
               "w1 0.1 nan 0.3 0.4 0.5 0.6 0.7 0.8 0.9 1.0 1.1 1.2\n"
               "b1 0 0 0\nw2 0.5 -0.5 0.25\nb2 0.1\n");
    snprintf(path, sizeof(path), "%s/models/nan.txt", g_dir);
    CHECK(tiny_mlp_load(m, path) != 0 && m->loaded == 0,
          "neg3: NaN weight model rejected");
    write_file("models/inf.txt",
               "in 4\nhidden 3\nout 1\n"
               "w1 0.1 inf 0.3 0.4 0.5 0.6 0.7 0.8 0.9 1.0 1.1 1.2\n"
               "b1 0 0 0\nw2 0.5 -0.5 0.25\nb2 0.1\n");
    snprintf(path, sizeof(path), "%s/models/inf.txt", g_dir);
    CHECK(tiny_mlp_load(m, path) != 0,
          "neg3b: Inf weight model rejected");

    /* 4 哈希不符：复制中止，runtime 保持原样 */
    write_file("runtime_model.txt", "OLD-RUNTIME\n");
    char good[PATH_MAX], sha[65], wrong_sha[65];
    snprintf(good, sizeof(good), "%s/models/good.txt", g_dir);
    CHECK(ota_sha256_file(good, sha) == 0, "sha256 of model computed");
    memset(wrong_sha, '0', 64); wrong_sha[64] = '\0';
    CHECK(ota_atomic_copy(good, runtime, wrong_sha, NULL) != 0,
          "neg4: hash mismatch copy aborted");
    CHECK(read_file("runtime_model.txt", buf, sizeof(buf)) > 0 &&
          strcmp(buf, "OLD-RUNTIME\n") == 0,
          "neg4b: runtime unchanged after hash mismatch");

    /* 正例复制：哈希一致落盘，内容一致 */
    char actual[65] = {0};
    CHECK(ota_atomic_copy(good, runtime, sha, actual) == 0 &&
          strcmp(actual, sha) == 0,
          "positive: atomic copy with matching hash");
    CHECK(read_file("runtime_model.txt", buf, sizeof(buf)) > 0 &&
          strcmp(buf, kValidModel) == 0,
          "positive: runtime content equals source");

    /* 5 目标不可写：dst 在不存在的目录 / dst 是目录 */
    char bad_dst[PATH_MAX];
    snprintf(bad_dst, sizeof(bad_dst), "%s/no_such_dir/model.txt", g_dir);
    CHECK(ota_atomic_copy(good, bad_dst, sha, NULL) != 0,
          "neg5: copy to unwritable dst fails (not reported success)");
    snprintf(bad_dst, sizeof(bad_dst), "%s/models", g_dir);
    CHECK(ota_atomic_copy(good, bad_dst, sha, NULL) != 0,
          "neg5b: copy onto directory fails");

    /* 6 符号链接：源是链接拒绝；目标预置链接不跟随（被指向文件不变） */
    char link_src[PATH_MAX], victim[PATH_MAX], link_dst[PATH_MAX];
    snprintf(link_src, sizeof(link_src), "%s/models/link.txt", g_dir);
    if (symlink(good, link_src) != 0) { perror("symlink"); return 2; }
    CHECK(ota_atomic_copy(link_src, runtime, NULL, NULL) != 0,
          "neg6: symlink source rejected");
    write_file("victim.txt", "VICTIM\n");
    snprintf(victim, sizeof(victim), "%s/victim.txt", g_dir);
    snprintf(link_dst, sizeof(link_dst), "%s/link_dst.txt", g_dir);
    if (symlink(victim, link_dst) != 0) { perror("symlink"); return 2; }
    CHECK(ota_atomic_copy(good, link_dst, sha, NULL) == 0,
          "neg6b: copy onto pre-planted symlink replaces link itself");
    CHECK(read_file("victim.txt", buf, sizeof(buf)) > 0 &&
          strcmp(buf, "VICTIM\n") == 0,
          "neg6c: symlink victim file untouched");

    /* 7 路径收紧：根外拒绝、链接逃逸拒绝、根内放行 */
    CHECK(ota_path_under_root(good, models) == 1,
          "positive: model under root allowed");
    CHECK(ota_path_under_root(victim, models) == 0,
          "neg7: path outside model root rejected");
    CHECK(ota_path_under_root(link_src, models) == 1,
          "neg7b: symlink to inside-root target resolves inside (allowed)");
    char escape_link[PATH_MAX];
    snprintf(escape_link, sizeof(escape_link), "%s/models/escape.txt", g_dir);
    if (symlink(victim, escape_link) != 0) { perror("symlink"); return 2; }
    CHECK(ota_path_under_root(escape_link, models) == 0,
          "neg7c: symlink escaping model root rejected");
    CHECK(ota_path_under_root("/etc/passwd", models) == 0,
          "neg7d: /etc/passwd rejected");

    /* 8 命令文件信任：普通文件放行，符号链接/组可写拒绝 */
    write_file("cmd.json", "{\"cmd\":\"status\"}\n");
    snprintf(path, sizeof(path), "%s/cmd.json", g_dir);
    chmod(path, 0644);
    CHECK(ota_cmd_file_trusted(path, NULL) == 1,
          "positive: own cmd file trusted");
    chmod(path, 0666);
    CHECK(ota_cmd_file_trusted(path, NULL) == 0,
          "neg8: group/other-writable cmd file rejected");
    chmod(path, 0644);
    char cmd_link[PATH_MAX];
    snprintf(cmd_link, sizeof(cmd_link), "%s/cmd_link.json", g_dir);
    if (symlink(path, cmd_link) != 0) { perror("symlink"); return 2; }
    CHECK(ota_cmd_file_trusted(cmd_link, NULL) == 0,
          "neg8b: symlinked cmd file rejected");

    /* 9 learner：NaN 标签 SGD 拒绝且权重不变；NaN 模型保存拒绝 */
    snprintf(path, sizeof(path), "%s/models/good.txt", g_dir);
    if (tiny_mlp_load(m, path) != 0) { printf("setup load failed\n"); return 2; }
    float w_before = m->w_out[0];
    float x[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    float nan_label[1] = {NAN};
    CHECK(tiny_mlp_sgd_step(m, x, nan_label, 0.01f, 1) < 0.0f &&
          m->w_out[0] == w_before,
          "neg9: NaN label SGD rejected, weights unchanged");
    float inf_label[1] = {INFINITY};
    CHECK(tiny_mlp_sgd_step(m, x, inf_label, 0.01f, 1) < 0.0f &&
          m->w_out[0] == w_before,
          "neg9b: Inf label SGD rejected, weights unchanged");
    float nan_x[4] = {NAN, 0, 0, 0};
    float ok_label[1] = {5.0f};
    CHECK(tiny_mlp_sgd_step(m, nan_x, ok_label, 0.01f, 1) < 0.0f,
          "neg9c: NaN feature SGD rejected");
    CHECK(tiny_mlp_sgd_step(m, x, ok_label, 0.01f, 1) >= 0.0f,
          "positive: finite SGD step trains");
    m->w_out[0] = NAN;
    snprintf(path, sizeof(path), "%s/models/poisoned_save.txt", g_dir);
    CHECK(tiny_mlp_save(m, path) != 0,
          "neg9d: saving NaN-poisoned model rejected");

    /* 10 registry 原子写：失败保原文件；成功内容完整 */
    write_file("registry.json", "{\"current_id\":\"old\"}\n");
    char reg[PATH_MAX];
    snprintf(reg, sizeof(reg), "%s/registry.json", g_dir);
    const char* new_reg = "{\"current_id\":\"new\"}\n";
    CHECK(ota_atomic_write(reg, new_reg, strlen(new_reg)) == 0 &&
          read_file("registry.json", buf, sizeof(buf)) > 0 &&
          strcmp(buf, new_reg) == 0,
          "positive: registry atomic write lands whole");
    char bad_reg[PATH_MAX];
    snprintf(bad_reg, sizeof(bad_reg), "%s/no_dir/registry.json", g_dir);
    CHECK(ota_atomic_write(bad_reg, new_reg, strlen(new_reg)) != 0,
          "neg10: registry write to bad dir fails loudly");

    /* 12 store 目录防符号链接（⑯ R2）：预置 .ota_store 链接指向根外
     * 拒绝；正常目录准备成功且 realpath 恰在根内。 */
    {
        char store_dir[PATH_MAX], outside[PATH_MAX], link_path[PATH_MAX];
        snprintf(outside, sizeof(outside), "%s/outside", g_dir);
        mkdir(outside, 0755);
        if (snprintf(link_path, sizeof(link_path), "%s/.ota_store", models) >= (int)sizeof(link_path)) return 2;
        if (symlink(outside, link_path) != 0) { perror("symlink"); return 2; }
        CHECK(ota_store_dir_prepare(models, store_dir, sizeof(store_dir)) != 0,
              "neg12: symlinked .ota_store dir rejected");
        unlink(link_path);
        CHECK(ota_store_dir_prepare(models, store_dir, sizeof(store_dir)) == 0,
              "positive: .ota_store dir prepared");
        struct stat sst;
        CHECK(lstat(store_dir, &sst) == 0 && S_ISDIR(sst.st_mode),
              "positive: .ota_store is a real directory");
        /* 普通文件占位同样拒绝 */
        char models2[PATH_MAX];
        snprintf(models2, sizeof(models2), "%s/models2", g_dir);
        mkdir(models2, 0755);
        write_file("models2/.ota_store", "not a dir\n");
        CHECK(ota_store_dir_prepare(models2, store_dir, sizeof(store_dir)) != 0,
              "neg12b: regular file as .ota_store rejected");
    }

    /* 13 learner 原子保存（⑯ R6）：save_path 预置符号链接指向
     * victim，保存不得跟随链接写穿 victim；链接被完整模型文件
     * 替换且可加载。坏目录保存明确失败。 */
    {
        snprintf(path, sizeof(path), "%s/models/good.txt", g_dir);
        if (tiny_mlp_load(m, path) != 0) { printf("setup load failed\n"); return 2; }
        char victim[PATH_MAX], shadow[PATH_MAX];
        snprintf(victim, sizeof(victim), "%s/victim.txt", g_dir);
        write_file("victim.txt", "do not overwrite\n");
        snprintf(shadow, sizeof(shadow), "%s/shadow.txt", g_dir);
        if (symlink(victim, shadow) != 0) { perror("symlink"); return 2; }
        CHECK(tiny_mlp_save_atomic(m, shadow) == 0,
              "positive: atomic save over symlinked shadow path");
        CHECK(read_file("victim.txt", buf, sizeof(buf)) > 0 &&
              strcmp(buf, "do not overwrite\n") == 0,
              "neg13: symlink target not written through");
        struct stat sst;
        CHECK(lstat(shadow, &sst) == 0 && S_ISREG(sst.st_mode),
              "positive: shadow path is now a regular file");
        TinyMLP* m2 = calloc(1, sizeof(TinyMLP));
        CHECK(m2 && tiny_mlp_load(m2, shadow) == 0 && m2->loaded,
              "positive: atomically saved model loads whole");
        free(m2);
        char bad_shadow[PATH_MAX];
        snprintf(bad_shadow, sizeof(bad_shadow), "%s/no_dir/shadow.txt", g_dir);
        CHECK(tiny_mlp_save_atomic(m, bad_shadow) != 0,
              "neg13b: atomic save to bad dir fails loudly");
    }

    free(m);
    printf("\n%d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
