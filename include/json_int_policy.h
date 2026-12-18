#pragma once

#include <cmath>
#include <cstdint>

namespace flowengine {

/**
 * JSON 整数字段解析守卫（behavior/planning 与单测共用）。
 *
 * cJSON 的 valuedouble 是 double，旧口径 `(int)j->valuedouble`
 * 先强转后查值域：lane_count=1e308 在值域检查之前就已是
 * float-cast-overflow UB（UBSan 实锤形态），2.9 被静默截断成
 * 2 当合法值。量程必须先行：有限、整数值、落在 [lo, hi]
 * 内才强转；不满足返回 false 且不写 out，调用方保留旧值或
 * 用哨兵回退，不把损坏帧洗成合法拓扑/目标。
 */
inline bool json_int_in_range(double v, int lo, int hi, int& out) {
    if (!std::isfinite(v) || v != std::floor(v)) return false;
    if (v < (double)lo || v > (double)hi) return false;
    out = (int)v;
    return true;
}

inline int json_int_or(double v, int lo, int hi, int fallback) {
    int out = fallback;
    return json_int_in_range(v, lo, hi, out) ? out : fallback;
}

/* 64 位 id 同族（lanelet id 等）：double 只能精确表示
 * 2^53-1 以内整数，超界/负数/小数一律回退，不强转。 */
inline uint64_t json_u64_or(double v, uint64_t fallback) {
    if (!std::isfinite(v) || v != std::floor(v)) return fallback;
    if (v < 0.0 || v > 9007199254740991.0) return fallback;
    return (uint64_t)v;
}

/* 无符号 id 同族：负数/小数/超 uint32 上界一律回退，不强转。 */
inline uint32_t json_u32_or(double v, uint32_t fallback) {
    if (!std::isfinite(v) || v != std::floor(v)) return fallback;
    if (v < 0.0 || v > 4294967295.0) return fallback;
    return (uint32_t)v;
}

}  // namespace flowengine
