#!/usr/bin/env python3
"""build_showcase.py — 生成综合 3D 展示页所需的场景数据（分片版，F5-C2）。

旧口径把 51 个场景的 raw + 内联地图全部塞进单个 showcase/scenes.json
（29,135,832 字节，indent=2），展厅首屏必须整包下载+解析后才能显示第一个
场景；且 city_grid 地图被两个场景各内联一份（重复 2.38MB）。

新口径（首屏只拉清单 + 当前场景分片）：
  tools/flowboard/showcase/index.json          场景清单（仅元数据，几十 KB）
  tools/flowboard/showcase/scenes/<stem>.json  单场景分片 {file, raw, map_ref?}
  tools/flowboard/showcase/maps/<map_id>.json  内联地图（按 map 去重，一份一份）
大地图（>8MB，如 osm_zhengdong 70MB）仍不内联：分片里只留 map_skipped，
前端经 POST /api/map/preview 懒加载（showcase/main.js），避免撑爆
GitHub 单文件 100MB 限制。

设计要点：
  * 分片里保存的是**原始 scenario 定义**（raw），不做转换。真正的
    「scenario → vis scene frame」转换由 JS 单一事实源
    `tools/flowboard/js/showcase/sceneAdapter.js` 在浏览器/门禁里完成，
    避免 Python 再写一份会漂移的转换逻辑。
  * 浏览器无法直接 fetch 仓库根的 scenarios/ 目录（flowmond 只托管
    tools/ 下的静态资源），所以把 raw 定义复制进分片。
  * 全部 JSON 用紧凑分隔符写出（无 indent）：同一份数据旧口径 29MB、
    紧凑口径约 9.9MB；分片+去重后仓库内总量约 8.5MB，首屏传输
    = index + 首个场景分片（straight_road 约 9KB），量级从 MB 降到 KB。
  * 生成确定性：场景顺序沿 suite.json，键序沿源文件，重复运行字节一致；
    --check 逐文件比对并报告过期/多余分片（CI 门禁
    tests/vis_showcase_scenes.test.mjs 做同样的语义校验）。
  * 旧 scenes.json 在生成时被移除（迁移口径，消费者只有展厅页与门禁）。

用法：
  python3 tools/build_showcase.py            # 生成 index + 分片
  python3 tools/build_showcase.py --check    # 只校验是否最新（CI 用），不写文件
"""
import argparse
import json
import os
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCENARIOS_DIR = os.path.join(REPO_ROOT, "scenarios")
SUITE_PATH = os.path.join(SCENARIOS_DIR, "suite.json")
OUT_DIR = os.path.join(REPO_ROOT, "tools", "flowboard", "showcase")
INDEX_PATH = os.path.join(OUT_DIR, "index.json")
SCENES_DIR = os.path.join(OUT_DIR, "scenes")
MAPS_DIR = os.path.join(OUT_DIR, "maps")
LEGACY_PATH = os.path.join(OUT_DIR, "scenes.json")

# 单张内联 map 的上限。分片会被 git 跟踪，GitHub 单文件 100MB 硬限制
# （50MB 起警告）——osm_zhengdong 的 map.json 70MB，内联会直接撑爆无法 push；
# 现有 osm_lujiazui_v2 6.2MB 仍内联（>8MB 才跳过），历史行为不变。
MAP_EMBED_MAX_BYTES = 8 * 1024 * 1024  # >8MB 的大地图不内联，改走 /api/map/preview


def load_json(path):
    with open(path, "r", encoding="utf-8") as f:
        return json.load(f)


def dump_compact(obj):
    """紧凑 JSON 文本（确定性：不排序键，沿源文件键序）。"""
    return json.dumps(obj, ensure_ascii=False, separators=(",", ":")) + "\n"


def ordered_scenario_files():
    """按 suite.json 顺序返回 (文件名, duration_s, enabled, in_suite)，
    未在 suite 里列出的追加在后（in_suite=False，仅展示）。
    suite 引用了不存在的场景文件是配置错误，报错退出，不静默跳过。"""
    files = []
    seen = set()
    if os.path.exists(SUITE_PATH):
        suite = load_json(SUITE_PATH)
        for s in suite.get("scenarios", []):
            rel = s.get("file", "")
            name = os.path.basename(rel)
            path = os.path.join(SCENARIOS_DIR, name)
            if not name or name in seen:
                continue
            if not os.path.exists(path):
                raise SystemExit(
                    "[FAIL] suite.json 引用的场景文件不存在: %s（%s）" % (rel, path))
            files.append((name, s.get("duration_s"), s.get("enabled", True), True))
            seen.add(name)
    # 追加 suite 未列出的其它场景（suite.json 自身除外，忽略以 . 开头的隐藏文件）
    for name in sorted(os.listdir(SCENARIOS_DIR)):
        if not name.endswith(".json") or name.startswith(".") or name == "suite.json" or name in seen:
            continue
        files.append((name, None, True, False))
        seen.add(name)
    return files


def map_id_from_file(map_file):
    """../maps/osm_lujiazui_v2/map.json -> osm_lujiazui_v2（与前端同口径）。"""
    parts = str(map_file).replace("\\", "/").split("/")
    if len(parts) >= 3 and parts[-1] == "map.json" and parts[-3] == "maps":
        return parts[-2]
    return None


def build_outputs():
    """返回 {绝对路径: 文本} 全量期望输出（index + 场景分片 + 地图分片）。"""
    outputs = {}
    entries = []
    map_shards = {}  # map_id -> 文本（去重：同一地图只写一份）
    for name, duration_s, enabled, in_suite in ordered_scenario_files():
        raw = load_json(os.path.join(SCENARIOS_DIR, name))
        stem = name[:-len(".json")]
        shard = {"file": "scenarios/" + name, "raw": raw}
        map_ref = None
        map_skipped = False
        map_file = raw.get("map_file")
        if map_file:
            # map_file 缺失/异形绝不静默生成无地图分片（前端会假成功）：
            # 路径必须是 ../maps/<map_id>/map.json 形、文件必须存在、且落在
            # 仓库 maps/ 目录内，任一不满足直接报错退出。
            if not isinstance(map_file, str):
                raise SystemExit(
                    "[FAIL] %s 的 map_file 不是字符串: %r" % (name, map_file))
            map_id = map_id_from_file(map_file)
            if not map_id:
                raise SystemExit(
                    "[FAIL] %s 的 map_file 路径异常（应为 ../maps/<map_id>/map.json）: %s"
                    % (name, map_file))
            map_path = os.path.normpath(os.path.join(SCENARIOS_DIR, map_file))
            maps_root = os.path.normpath(os.path.join(REPO_ROOT, "maps"))
            if os.path.commonpath([map_path, maps_root]) != maps_root:
                raise SystemExit(
                    "[FAIL] %s 的 map_file 指向 maps/ 之外: %s -> %s"
                    % (name, map_file, map_path))
            if not os.path.isfile(map_path):
                raise SystemExit(
                    "[FAIL] %s 引用的地图文件不存在: %s（%s）"
                    % (name, map_file, map_path))
            if os.path.getsize(map_path) <= MAP_EMBED_MAX_BYTES:
                map_ref = "maps/" + map_id + ".json"
                if map_id not in map_shards:
                    map_shards[map_id] = dump_compact(load_json(map_path))
                shard["map_ref"] = map_ref
            else:
                # 大地图不内联：前端走 POST /api/map/preview 懒加载。
                map_skipped = True
                shard["map_skipped"] = True
        shard_text = dump_compact(shard)
        outputs[os.path.join(SCENES_DIR, stem + ".json")] = shard_text
        rn = raw.get("road_network") or {}
        entries.append({
            "file": "scenarios/" + name,
            "name": raw.get("name", name),
            "description": raw.get("description", ""),
            "duration_s": duration_s if duration_s is not None else raw.get("duration_s"),
            "enabled": bool(enabled),
            "in_suite": bool(in_suite),
            "lighting": raw.get("lighting"),
            "weather": raw.get("weather"),
            "counts": {
                "edges": len(rn.get("edges") or []),
                "actors": len(raw.get("actors") or []),
                "traffic_lights": len(raw.get("traffic_lights") or []),
            },
            "shard": "scenes/" + stem + ".json",
            "shard_bytes": len(shard_text.encode("utf-8")),
            "map_ref": map_ref,
            "map_bytes": len(map_shards[map_ref.split("/")[1][:-5]].encode("utf-8")) if map_ref else None,
            "map_skipped": map_skipped,
        })
    for map_id, text in map_shards.items():
        outputs[os.path.join(MAPS_DIR, map_id + ".json")] = text
    index = {
        "generated_by": "tools/build_showcase.py",
        "version": 2,
        "count": len(entries),
        "scenarios": entries,
    }
    outputs[INDEX_PATH] = dump_compact(index)
    return outputs


def existing_shard_files():
    found = set()
    for d in (SCENES_DIR, MAPS_DIR):
        if os.path.isdir(d):
            for name in os.listdir(d):
                if name.endswith(".json"):
                    found.add(os.path.join(d, name))
    # showcase 根目录同样是生成物地盘：根下多余 .json（旧口径残留/手放的
    # 杂文件）--check 必须报多余，生成时一并清理，不留口径外文件。
    if os.path.isdir(OUT_DIR):
        for name in os.listdir(OUT_DIR):
            path = os.path.join(OUT_DIR, name)
            if name.endswith(".json") and os.path.isfile(path):
                found.add(path)
    if os.path.exists(INDEX_PATH):
        found.add(INDEX_PATH)
    return found


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--check", action="store_true",
                    help="只校验现有 index/分片是否最新，不写文件")
    args = ap.parse_args()

    outputs = build_outputs()
    expected = set(outputs)
    existing = existing_shard_files()
    stale = []
    for path in sorted(expected):
        if not os.path.exists(path):
            stale.append("缺失 " + os.path.relpath(path, REPO_ROOT))
        else:
            with open(path, "r", encoding="utf-8") as f:
                if f.read() != outputs[path]:
                    stale.append("过期 " + os.path.relpath(path, REPO_ROOT))
    for path in sorted(existing - expected):
        stale.append("多余 " + os.path.relpath(path, REPO_ROOT))
    if os.path.exists(LEGACY_PATH):
        stale.append("旧口径残留 " + os.path.relpath(LEGACY_PATH, REPO_ROOT))

    if args.check:
        if stale:
            print("[FAIL] 展厅分片已过期，请重新运行 python3 tools/build_showcase.py",
                  file=sys.stderr)
            for s in stale[:20]:
                print("  " + s, file=sys.stderr)
            return 1
        print("[OK] 展厅分片最新（%d 个文件）" % len(outputs))
        return 0

    for path, text in outputs.items():
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write(text)
    # 清理不再期望的分片与旧口径单文件，避免过期数据被前端误读。
    for path in sorted(existing - expected):
        os.remove(path)
        print("[clean] 删除多余分片 " + os.path.relpath(path, REPO_ROOT))
    if os.path.exists(LEGACY_PATH):
        os.remove(LEGACY_PATH)
        print("[clean] 删除旧口径 scenes.json（已迁移为 index+分片）")
    total = sum(len(t.encode("utf-8")) for t in outputs.values())
    index_bytes = len(outputs[INDEX_PATH].encode("utf-8"))
    print("[OK] 写入 %s（%d 个场景，index %d 字节，分片总量 %d 字节）" % (
        os.path.relpath(OUT_DIR, REPO_ROOT),
        json.loads(outputs[INDEX_PATH])["count"], index_bytes, total))
    return 0


if __name__ == "__main__":
    sys.exit(main())
