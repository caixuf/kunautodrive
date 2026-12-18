#!/bin/bash
set -e
BUILD_TYPE=Release
STRIP=false
PREFIX=""
PACKAGE_MODE=false
ARCH="$(uname -m)"

for arg in "$@"; do
    case "$arg" in
        --release) BUILD_TYPE=Release ;;
        --debug)   BUILD_TYPE=Debug ;;
        --strip)   STRIP=true ;;
        --package) PACKAGE_MODE=true ;;
        --*)       echo "Unknown option: $arg"; exit 1 ;;
        *)         PREFIX="$arg" ;;
    esac
done

if [ "$PACKAGE_MODE" = false ] && [ -z "$PREFIX" ]; then
    echo "Usage: bash scripts/deploy.sh [--release|--debug] [--strip] <target_dir>"
    echo "   or: bash scripts/deploy.sh --package [--release|--debug|--strip]"
    exit 1
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PRODUCT_CONFIG="$ROOT/config/product.json"
PACKAGE_PREFIX="$(python3 "$ROOT/tools/product_config.py" "$PRODUCT_CONFIG" package_prefix)"
PRODUCT_ID="$(python3 "$ROOT/tools/product_config.py" "$PRODUCT_CONFIG" product_id)"
PLUGIN_DIR="$(python3 "$ROOT/tools/product_config.py" "$PRODUCT_CONFIG" plugin_dir)"
BUILD_DIR="$ROOT/build_deploy"
NODES_BUILD_DIR="$BUILD_DIR/modules/adas_nodes"

if [ "$PACKAGE_MODE" = true ]; then
    VERSION=$(git -C "$ROOT" describe --tags --always 2>/dev/null || echo "dev")
    case "$ARCH" in
        x86_64|amd64) ARCH=x86_64 ;;
        aarch64|arm64) ARCH=arm64 ;;
    esac
    RELEASE_NAME="${PACKAGE_PREFIX}-${VERSION}-linux-${ARCH}"
    TARNAME="${RELEASE_NAME}.tar.gz"
    DIST_DIR="$ROOT/dist"
    mkdir -p "$DIST_DIR"
    STAGE_DIR="$(mktemp -d /tmp/kunautodrive_pkg_XXXXXX)"
    trap 'rm -rf "$STAGE_DIR"' EXIT
    PREFIX="$STAGE_DIR/$RELEASE_NAME"
fi

# 构建/安装日志落临时文件：成功保持安静，失败把尾部打出来——strict
# 拦截（pin 不符等）只见非零退出不见 FATAL 文案，发布人无从判断。
DEPLOY_LOG="$(mktemp /tmp/kun_deploy.XXXXXX.log)"
trap 'rm -f "$DEPLOY_LOG"; [ -n "${STAGE_DIR:-}" ] && rm -rf "$STAGE_DIR"' EXIT
run_logged() {
    local rc=0
    "$@" > "$DEPLOY_LOG" 2>&1 || rc=$?
    if [ "$rc" -ne 0 ]; then
        echo "FAILED (rc=$rc): $*" >&2
        echo "--- last 50 lines of output ---" >&2
        tail -n 50 "$DEPLOY_LOG" >&2
        exit "$rc"
    fi
}

echo "[1/4] Building..."
# 发布路径依赖契约：默认 strict（pin+clean），与 CI 同口径；确需本地
# 联调 sibling 检出时显式 KUN_STRICT_DEPS=OFF 覆盖，不许静默未校验发布。
# export 成环境变量：KunDepContract 的 env/cache 对账靠它在场，任何
# 形态把 cache 里的 strict 覆盖掉都会在 configure 当场 FATAL。
export KUN_STRICT_DEPS="${KUN_STRICT_DEPS:-ON}"
STRICT_ARG="-DKUN_STRICT_DEPS=${KUN_STRICT_DEPS}"
run_logged cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE="$BUILD_TYPE" -DCMAKE_INSTALL_PREFIX="$PREFIX" "$STRICT_ARG"
run_logged cmake --build "$BUILD_DIR" -j$(nproc)
run_logged cmake -S "$ROOT/modules/adas_nodes" -B "$NODES_BUILD_DIR" \
    -DFLOWENGINE_BUILD="$BUILD_DIR" \
    -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" "$STRICT_ARG"
run_logged cmake --build "$NODES_BUILD_DIR" -j$(nproc)
echo "[2/4] Installing..."
run_logged cmake --install "$BUILD_DIR"
run_logged cmake --install "$NODES_BUILD_DIR"
if $STRIP; then echo "[3/4] Stripping..."; find "$PREFIX/bin" "$PREFIX/lib" -type f -executable -o -name "*.so" | xargs strip 2>/dev/null || true; else echo "[3/4] Skipping strip"; fi
echo "[4/4] Environment..."
cat > "$PREFIX/${PRODUCT_ID}.env" << EOF
export FLOWENGINE_HOME="$PREFIX"
export PATH="\$FLOWENGINE_HOME/bin:\$PATH"
export LD_LIBRARY_PATH="\$FLOWENGINE_HOME/lib:\$FLOWENGINE_HOME/$PLUGIN_DIR:\${LD_LIBRARY_PATH:-}"
EOF

if [ "$PACKAGE_MODE" = true ]; then
    mkdir -p "$PREFIX/share/$PRODUCT_ID/deploy"
    cp "$ROOT/scripts/product_install.sh" "$PREFIX/share/$PRODUCT_ID/deploy/"
    python3 - "$PREFIX" "$VERSION" "$ARCH" <<'PY'
import hashlib
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
files = {}
for path in sorted(root.rglob("*")):
    if path.is_file():
        files[str(path.relative_to(root))] = hashlib.sha256(path.read_bytes()).hexdigest()
manifest = {
    "format_version": 1,
    "version": sys.argv[2],
    "platform": "linux",
    "architecture": sys.argv[3],
    "files": files,
}
(root / "manifest.json").write_text(
    json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
PY
    mkdir -p "$(dirname "$DIST_DIR/$TARNAME")"
    tar czf "$DIST_DIR/$TARNAME" -C "$STAGE_DIR" "$RELEASE_NAME"
    cp "$ROOT/scripts/product_install.sh" "$DIST_DIR/${TARNAME%.tar.gz}.install.sh"
    chmod +x "$DIST_DIR/${TARNAME%.tar.gz}.install.sh"
    echo "✓ $DIST_DIR/$TARNAME"
    echo "✓ $DIST_DIR/${TARNAME%.tar.gz}.install.sh"
else
    echo "✓ Deploy to $PREFIX"
fi
