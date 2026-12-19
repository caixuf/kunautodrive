#!/bin/bash
# KunAutoDrive Sanitizer CI Script
# Builds and tests with ASAN and TSAN enabled.
# Usage: bash scripts/ci_sanitizers.sh [asan|tsan|ubsan|all]
set -e

MODE="${1:-all}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"

run_sanitizer() {
    local name="$1"
    local flag="$2"
    local build_dir="$PROJECT_DIR/build-$name"

    echo ""
    echo "══════════════════════════════════════════"
    echo "  $name Build & Test"
    echo "══════════════════════════════════════════"

    # Configure（strict 经环境变量转发，与 build.sh 同口径）
    local strict_arg=""
    [ -n "${KUN_STRICT_DEPS:-}" ] && strict_arg="-DKUN_STRICT_DEPS=${KUN_STRICT_DEPS}"
    cmake -B "$build_dir" -S "$PROJECT_DIR" \
        "-D${flag}=ON" $strict_arg \
        -DCMAKE_BUILD_TYPE=Debug \
        -DBUILD_TESTING=ON 2>&1 | tail -3

    # Build
    cmake --build "$build_dir" -j$(nproc) 2>&1 | tail -5

    # Run tests (exclude benchmarks, long-running stability, and external integration tests)
    if ctest --test-dir "$build_dir" --output-on-failure -j$(nproc) \
        -LE "benchmark|manual|stability|integration" \
        -E "bench|smoke|manual|stability" 2>&1; then
        echo "  ✅ $name: all tests passed"
    else
        echo "  ❌ $name: test failures detected"
        return 1
    fi
}

case "$MODE" in
    asan)
        run_sanitizer "asan" "ENABLE_ASAN"
        ;;
    tsan)
        run_sanitizer "tsan" "ENABLE_TSAN"
        ;;
    ubsan)
        run_sanitizer "ubsan" "ENABLE_UBSAN"
        ;;
    all)
        echo "╔══════════════════════════════════════════╗"
        echo "║  KunAutoDrive Sanitizer CI                 ║"
        echo "╚══════════════════════════════════════════╝"
        FAILED=0
        run_sanitizer "asan" "ENABLE_ASAN" || FAILED=$((FAILED+1))
        run_sanitizer "ubsan" "ENABLE_UBSAN" || FAILED=$((FAILED+1))
        # TSAN last — it's the slowest
        run_sanitizer "tsan" "ENABLE_TSAN" || FAILED=$((FAILED+1))
        echo ""
        echo "══════════════════════════════════════════"
        echo "  Sanitizer Results: $FAILED failed"
        echo "══════════════════════════════════════════"
        exit $FAILED
        ;;
    *)
        echo "Usage: $0 [asan|tsan|ubsan|all]"
        exit 1
        ;;
esac
