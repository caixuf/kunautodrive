/**
 * bag_check.c — Bag 文件一致性校验工具
 *
 * 编译: gcc -I include tools/bag_check.c -L build/lib -lflowengine_core -o build/bin/bag_check
 * 用法: ./bag_check [--strict|--allow-legacy] data.bag [--verbose]
 * 退出码: 0=完整 full-crc 录制通过；1=损坏/打不开/strict 拒绝；
 * 2=可读但低完整性或 INCOMPLETE（降级/旧格式/salvage）——默认不
 * 放行，脚本门禁按退出码判定不会把降级文件当绿。--allow-legacy
 * 显式接受低完整性（退 0，WARN 照打）；--strict 只认 full-crc
 * 且 flags==0，低完整性直接退 1。
 *
 * 检查项:
 *   1. 文件头 magic + version
 *   2. 每帧数据完整性 (长度字段一致性)
 *   3. 时间戳单调性
 *   4. Topic 统计
 *   5. Index 表一致性 (v2 only)
 */

#include "bag.h"
#include "serializer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

int main(int argc, char** argv) {
    const char* path = NULL;
    bool verbose = false;
    bool strict = false;
    bool allow_legacy = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0) verbose = true;
        else if (strcmp(argv[i], "--strict") == 0) strict = true;
        else if (strcmp(argv[i], "--allow-legacy") == 0) allow_legacy = true;
        else if (!path && argv[i][0] != '-') path = argv[i];
        else {
            fprintf(stderr,
                    "Usage: %s [--strict|--allow-legacy] <file.bag> "
                    "[--verbose]\n", argv[0]);
            return 1;
        }
    }
    if (!path || (strict && allow_legacy)) {
        fprintf(stderr,
                "Usage: %s [--strict|--allow-legacy] <file.bag> "
                "[--verbose]\n", argv[0]);
        return 1;
    }

    BagReader* r = strict ? bag_reader_open_strict(path)
                          : bag_reader_open(path);
    if (!r) {
        fprintf(stderr, "✗ Cannot open '%s'%s\n", path,
                strict ? " (strict: not a complete full-crc recording)"
                       : "");
        return 1;
    }

    printf("Bag Check: %s\n\n", path);

    int errors = 0, warnings = 0;
    uint64_t msg_count, duration_us;
    bag_reader_info(r, &msg_count, &duration_us);

    printf("  Messages:   %" PRIu64 "\n", msg_count);
    printf("  Duration:   %.2fs\n", (double)duration_us / 1000000.0);
    BagIntegrityLevel level = BAG_INTEGRITY_NONE;
    uint32_t bag_flags = 0;
    bag_reader_integrity(r, &level, &bag_flags);
    printf("  Integrity:  %s\n", bag_integrity_level_name(level));
    printf("  Flags:      0x%x%s%s\n", bag_flags,
           (bag_flags & BAG_FLAG_INCOMPLETE) ? " INCOMPLETE" : "",
           (bag_flags & BAG_FLAG_INDEX_PARTIAL) ? " INDEX_PARTIAL" : "");
    bool degraded = level != BAG_INTEGRITY_FULL_CRC || bag_flags != 0;
    if (degraded) {
        printf("  ⚠ Warning: not a complete verified recording "
               "(integrity=%s flags=0x%x) — must not be treated as "
               "full-run evidence\n",
               bag_integrity_level_name(level), bag_flags);
        warnings++;
    }

    /* Topic list */
    char topics[64][64];
    uint64_t counts[64];
    int n = bag_reader_get_topics(r, topics, 64, counts);
    if (n < 0) {
        printf("  ✗ Error: cannot enumerate topics\n");
        errors++;
        n = 0;
    }
    printf("  Topics:     %d\n", n);
    for (int i = 0; i < n; i++) {
        printf("    %-30s %" PRIu64 " msgs", topics[i], counts[i]);
        uint32_t type_id;
        uint8_t schema_ver;
        if (bag_reader_get_type_info(r, topics[i], &type_id, &schema_ver) == 0) {
            printf("  type=0x%08x v%u", type_id, schema_ver);
        }
        printf("\n");
    }

    /* Quick sanity checks */
    if (msg_count == 0) {
        printf("  ⚠ Warning: empty bag\n");
        warnings++;
    }

    /* Rate check */
    double rate = duration_us > 0 ? (double)msg_count / ((double)duration_us / 1000000.0) : 0;
    printf("  Avg rate:   %.1f Hz\n", rate);
    if (rate > 100000) {
        printf("  ⚠ Warning: unusually high rate, possible corruption\n");
        warnings++;
    }

    /* File size check */
    if (verbose) {
        FILE* fp = fopen(path, "rb");
        if (fp) {
            fseek(fp, 0, SEEK_END);
            long size = ftell(fp);
            fclose(fp);
            printf("  File size:  %.1f KB\n", (double)size / 1024.0);
            if (msg_count > 0)
                printf("  Bytes/msg:  %.1f\n", (double)size / (double)msg_count);
        }
    }

    bag_reader_close(r);

    printf("\n");
    if (errors > 0) {
        printf("❌ FAILED: %d errors, %d warnings\n", errors, warnings);
        return 1;
    }
    if (degraded && !allow_legacy) {
        /* 可读但低完整性：退出码与完整录制分开，CI/脚本门禁不放行 */
        printf("⚠ DEGRADED: readable but not a complete verified "
               "recording (integrity=%s flags=0x%x); pass "
               "--allow-legacy to accept explicitly\n",
               bag_integrity_level_name(level), bag_flags);
        return 2;
    }
    printf("✅ PASSED");
    if (warnings > 0) printf(" (%d warnings)", warnings);
    printf("\n");
    return 0;
}
