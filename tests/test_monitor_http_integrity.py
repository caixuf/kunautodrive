#!/usr/bin/env python3
"""monitor_server HTTP 响应完整性守卫（`monitor_http_integrity`）。

守的是「**响应体自洽**」这条不变量，而不是某个具体端点：

  1. 客户端实收字节数 == 头部 `Content-Length`；
  2. `/api/*` 的 body 必须是**合法 JSON**；
  3. **大 body + 慢读/停读**时也不许截断；
  4. keep-alive 同连接连发两次，两份 body 各自完整（第二份不能混进第一份的尾巴）；
  5. body 里不得出现**陈旧 IPC 共享内存段的毒负载**（见下）。

两条独立缺陷，各自对应上面一组断言：

**（甲）发送路径丢 `write()` 返回值** → 第 1/3/4 条守。
monitor_server 给每个客户端 socket 设了 `SO_SNDTIMEO=5s`，而带发送超时的阻塞
`write()` 在发送缓冲填满、等对端窗口超时后会**返回"已写字节数"**（partial）——
旧代码把它丢掉，剩余字节永不发出：头部仍写着完整 `Content-Length`，客户端于是把
**下一个响应**的字节读成这次 body 的尾巴，表现为「合法 JSON 前缀 + 垃圾尾巴 +
解析失败」。SSE 路径一直走 `safe_write`，HTTP 响应路径曾漏掉。
触发条件：body 必须大于内核发送缓冲（本机约 1.8MB，TCP 自动调优），且客户端在
服务端写 body 期间**不读** —— 仓库里最大的静态资源 three.module.js（1.27MB）
装在缓冲里绰绰有余，用它**测不出**（2026-10-24 实测：旧代码也完整送达），
故本用例起临时 doc root 放一个自造的 8MB 不可压文件。

**（乙）陈旧 IPC 共享内存段被当成 live dashboard JSON** → 第 2/5 条守。
`tests/test_bridges.c` 往 dashboard 通道发布的 10000 字节 `ABCDEFG…` 字母负载，
在测试进程退出后仍留在 `/dev/shm/flow_dashboard_shm`（它只 stop 订阅端、不 stop
发布端）；此后启动的 flowmond 连上这段陈旧段、把它当数据缓存 →
`/api/topology` 变成 `{"source":"live",…,"age_sec":2.0,BCDEFGHIJKLMNOP…`（10044
字节，解析失败，首字符 'A' 被缓存拼接逻辑当成 JSON 的 '{' 吃掉）。管线被 kill /
进程崩溃同样留段，所以这是消费侧必须自己守的边界。
本用例**自己跑 `test_bridges` 播下这个前提**（不依赖"上一个测试刚好跑过"的顺序运气）。

本测试**不需要跑管线**：flowmond 单独监听即可 —— 那恰好是原现象的复现条件
（管线已停、只剩缓存/兜底路径）。

运行：`ctest -R monitor_http_integrity`（或直接 `python3 tests/test_monitor_http_integrity.py`）。
"""

from __future__ import annotations

import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FLOWMOND = ROOT / "build" / "bin" / "flowmond"
REAL_INDEX = ROOT / "tools" / "flowboard" / "index.html"
REAL_SMALL_ASSET = ROOT / "tools" / "flowboard" / "js" / "app.js"

BIG_BIN_BYTES = 8 * 1024 * 1024      # > 内核发送缓冲自动调优上限
STALL_SECONDS = 8.0                  # > 服务端 SO_SNDTIMEO 5s
SNDTIMEO_SECONDS = 5.0


def _free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _env_without_ld_library_path(topology_file: Path | None = None) -> dict:
    """IDE 终端注入的旧 libstdc++ 目录会让二进制启动即 `version not found`。

    topology_file 非空时改指隔离路径：本用例只验证 stale-SHM 防护，不该被
    上一次 demo/soak 留在默认 /tmp/flow_topology.json 的大快照污染
    （>128KB 时文件桥接会截断，产生与本用例无关的 JSON 坏体）。"""
    env = dict(os.environ)
    env.pop("LD_LIBRARY_PATH", None)
    if topology_file is not None:
        env["FLOWENGINE_STATE_FILE"] = str(topology_file)
        env["FLOW_TOPOLOGY_FILE"] = str(topology_file)
    return env


def _read_response(sock: socket.socket, timeout: float) -> tuple[int, bytes]:
    """读一个完整 HTTP 响应，返回 (Content-Length, body)。对端提前关闭即停。"""
    sock.settimeout(timeout)
    buf = b""
    while b"\r\n\r\n" not in buf:
        piece = sock.recv(4096)
        if not piece:
            break
        buf += piece
    header, _, body = buf.partition(b"\r\n\r\n")
    declared = -1
    for line in header.split(b"\r\n"):
        if line.lower().startswith(b"content-length:"):
            declared = int(line.split(b":", 1)[1])
    while declared < 0 or len(body) < declared:
        try:
            more = sock.recv(65536)
        except socket.timeout:
            break
        if not more:
            break
        body += more
    return declared, body


def _get(port: int, path: str, timeout: float = 15.0) -> tuple[int, bytes]:
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}")
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        declared = resp.headers.get("Content-Length")
        body = resp.read()
    return (int(declared) if declared is not None else -1), body


def _raw_request(port: int, req: bytes) -> tuple[int, bytes]:
    with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
        sock.sendall(req)
        declared, body = _read_response(sock, timeout=10.0)
    return declared, body


def _get_status(port: int, path: str) -> tuple[int, dict]:
    """返回 (HTTP 状态码, JSON body)；503 不抛异常。"""
    with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
        sock.sendall(f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                     f"Connection: close\r\n\r\n".encode())
        sock.settimeout(10.0)
        buf = b""
        while b"\r\n\r\n" not in buf:
            piece = sock.recv(4096)
            if not piece:
                break
            buf += piece
        header, _, body = buf.partition(b"\r\n\r\n")
        status = int(header.split(b" ", 2)[1])
        declared = -1
        for line in header.split(b"\r\n"):
            if line.lower().startswith(b"content-length:"):
                declared = int(line.split(b":", 1)[1])
        while declared >= 0 and len(body) < declared:
            piece = sock.recv(65536)
            if not piece:
                break
            body += piece
    return status, json.loads(body)


def _raw_status_line(port: int, req: bytes,
                     timeout: float = 15.0) -> tuple[int, dict]:
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as sock:
        sock.sendall(req)
        sock.settimeout(timeout)
        buf = b""
        while b"\r\n\r\n" not in buf:
            piece = sock.recv(4096)
            if not piece:
                break
            buf += piece
        header, _, body = buf.partition(b"\r\n\r\n")
        status = int(header.split(b" ", 2)[1])
        declared = -1
        for line in header.split(b"\r\n"):
            if line.lower().startswith(b"content-length:"):
                declared = int(line.split(b":", 1)[1])
        while declared >= 0 and len(body) < declared:
            piece = sock.recv(65536)
            if not piece:
                break
            body += piece
    try:
        return status, json.loads(body)
    except Exception:  # noqa: BLE001
        return status, {}


def _read_n_responses(sock: socket.socket, count: int,
                      timeout: float = 10.0) -> list[tuple[int, dict, bytes]]:
    """从同一连接顺序读 count 个完整响应（pipelined 连发）。

    必须带缓冲解析：一次 recv 可能同时拿到两个响应，逐个
    _read_response 会把第二份字节当第一份 body 尾巴丢掉。
    返回 [(status, headers小写dict, body), ...]，对端提前
    关闭则少于 count 个。"""
    sock.settimeout(timeout)
    buf = b""
    out: list[tuple[int, dict, bytes]] = []
    while len(out) < count:
        header, sep, rest = buf.partition(b"\r\n\r\n")
        if not sep:
            piece = sock.recv(65536)
            if not piece:
                break
            buf += piece
            continue
        declared = -1
        headers: dict[str, str] = {}
        for line in header.split(b"\r\n")[1:]:
            if b":" in line:
                k, v = line.split(b":", 1)
                headers[k.strip().lower().decode()] = v.strip().decode()
        if "content-length" in headers:
            declared = int(headers["content-length"])
        if declared < 0:
            break
        if len(rest) < declared:
            piece = sock.recv(65536)
            if not piece:
                break
            buf += piece
            continue
        status = int(header.split(b" ", 2)[1])
        out.append((status, headers, rest[:declared]))
        buf = rest[declared:]
    return out


def _get_big_while_stalled(port: int, path: str) -> tuple[int, int, float]:
    """停读若干秒再收完整响应 —— 逼出服务端的 partial write。

    返回 (Content-Length, 实收字节, 耗时秒)。旧实现下实收 < 声明（剩余字节
    永不发出，随后服务端 keep-alive 超时关连接）。
    """
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    t0 = time.time()
    try:
        s.connect(("127.0.0.1", port))
        s.sendall(f"GET {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                  f"Connection: close\r\n\r\n".encode())
        time.sleep(STALL_SECONDS)      # ← 关键：服务端 write 在此期间只能写进缓冲
        declared, body = _read_response(s, timeout=STALL_SECONDS + 25.0)
        return declared, len(body), time.time() - t0
    finally:
        s.close()


def _plant_stale_dashboard_shm() -> bool:
    """用项目自带的 publisher 播下「陈旧 IPC 共享内存段」这个复现前提。

    `tests/test_bridges.c` 会往 dashboard 通道发布 10000 字节 `ABCDEFG…` 字母负载
    （用来验证分块重组），而它**只 stop 订阅端、不 stop 发布端** → 段留在
    /dev/shm/flow_dashboard_shm。此后启动的 flowmond 会把这段陈旧 SHM 读成
    「一帧新 dashboard 快照」（2026-10-24 实测：/api/topology 变成
    `{"source":"live",…,"age_sec":2.0,BCDEFGHIJKLMNOP…`，10044 字节，解析失败）。

    本用例据此**自己制造复现前提**，不依赖"上一个测试刚好跑过"这种顺序运气。
    """
    planted = False
    for name in ("test_bridges", "test_windows_ipc_roundtrip"):
        # test_windows_ipc_roundtrip 最后跑：它往 dashboard 通道发布的
        # 70KB **合法 JSON**（{"head":"ABC…"}）在进程退出后残留成段，
        # 正是 2026-12-18 基线失败的原样前提——合法 JSON 能骗过
        # monitor 的 cJSON 探针，只有段头身份/存活/新鲜度契约能拦。
        binary = ROOT / "build" / "bin" / name
        if not binary.exists():
            continue
        try:
            subprocess.run([str(binary)], cwd=str(ROOT),
                           env=_env_without_ld_library_path(),
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                           timeout=120)
            planted = True
        except Exception:  # noqa: BLE001
            pass
    return planted


def _alphabet_run(body: bytes) -> int:
    """body 里最长的一段「连续 26 字母循环」长度（毒负载的特征指纹）。"""
    alphabet = b"ABCDEFGHIJKLMNOPQRSTUVWXYZ"
    best = run = 0
    for i in range(len(body)):
        if body[i:i + 1] == alphabet[run % 26:run % 26 + 1]:
            run += 1
            best = max(best, run)
        else:
            run = 0
    return best


def _check_api_body(path: str, declared: int, body: bytes, failures: list[str]) -> None:
    """长度自洽 + 合法 JSON + 没在替陈旧 SHM 的毒负载背书。

    信封字段：缓存路径带 source/stale/age_sec；本地兜底路径必须
    显式标 source="local-fallback", stale=true（R2 G4），不得让
    消费方把空的本地视图误认成 live 管线数据。两条路径都带
    ipc_drop_count/ipc_degraded（⑦ 可见性）。
    """
    if len(body) != declared:
        failures.append(f"{path}: 实收 {len(body)} != Content-Length {declared}")
    run = _alphabet_run(body)
    if run >= 64:
        failures.append(
            f"{path}: body 里出现 {run} 字节连续 26 字母循环 —— 这是陈旧 IPC SHM 的"
            f"毒负载被当成 live dashboard JSON 下发了（头 80 字节: {body[:80]!r}）")
    try:
        payload = json.loads(body)
    except Exception as exc:  # noqa: BLE001
        failures.append(f"{path}: JSON 解析失败: {exc}（头 80 字节: {body[:80]!r}）")
        return
    if isinstance(payload, dict) and "source" in payload:
        for key in ("stale", "age_sec"):
            if key not in payload and payload.get("source") != "local-fallback":
                failures.append(f"{path}: 走缓存路径但缺少信封字段 '{key}'")
        if payload.get("source") == "local-fallback" and payload.get("stale") is not True:
            failures.append(f"{path}: local-fallback 未标 stale=true")
        if "ipc_drop_count" not in payload or "ipc_degraded" not in payload:
            failures.append(f"{path}: 缺少 ipc_drop_count/ipc_degraded 可见性字段")


def _check_large_snapshot_no_truncation(port: int, topo_file: Path, failures: list[str]) -> None:
    """大于 128KB 的实时快照经文件桥接注入后，/api/topology、/api/topics 与 /api/stream 均不得截断。"""
    large_payload = {
        "self": "flow_launcher",
        "timestamp": time.time(),  # 生产者时刻，旧时间戳会被拒收
        "nodes": [],
        "metrics": {
            # R3/R4: readiness 要求 degrade 三字段齐全、node_count>0
            # 且帧内对账一致（degrade.nodes 与汇总对齐）
            "degrade": {"level": 0, "active": False, "timed_out_count": 0,
                        "node_count": 1,
                        "nodes": [{"name": "n1", "timed_out": False,
                                   "lost": False}]},
            "scene": {
                "predictions": [
                    {"id": i, "pts": [{"x": float(i), "y": -1.75, "z": 0.0}]}
                    for i in range(5600)
                ],
            },
        },
        "tail_sentinel": "ok_after_250kb",
    }
    raw = json.dumps(large_payload, separators=(",", ":")).encode("utf-8")
    if len(raw) <= 250_000:
        failures.append(f"large_snapshot: 测试载荷构造过小 ({len(raw)} <= 250000)")
        return

    tmp_file = topo_file.with_suffix(".tmp")
    tmp_file.write_bytes(raw)
    os.replace(tmp_file, topo_file)

    # 15s: the state file is injected by a separate bridge/monitor thread; under
    # parallel ctest on a 2-core runner the 5s deadline was too tight.
    deadline = time.time() + 15.0
    observed_live = False
    while time.time() < deadline:
        try:
            declared, body = _get(port, "/api/topology", timeout=5.0)
        except Exception as exc:  # noqa: BLE001
            failures.append(f"large_snapshot /api/topology: 请求失败: {exc}")
            return
        if len(body) != declared:
            failures.append(
                f"large_snapshot /api/topology: 实收 {len(body)} != Content-Length {declared}"
            )
            return
        try:
            parsed = json.loads(body)
        except Exception as exc:  # noqa: BLE001
            failures.append(
                f"large_snapshot /api/topology: >128KB 快照 JSON 解析失败 ({len(body)} 字节): {exc}"
            )
            return
        if parsed.get("tail_sentinel") == "ok_after_250kb":
            observed_live = True
            if len(body) <= 250_000:
                failures.append(
                    f"large_snapshot /api/topology: 长度异常 {len(body)} <= 250000"
                )
            break
        time.sleep(0.15)

    if not observed_live:
        failures.append("large_snapshot /api/topology: 15s 内未收到文件桥接注入的 >250KB 快照")
        return

    declared, topics_body = _get(port, "/api/topics", timeout=5.0)
    if len(topics_body) != declared:
        failures.append(
            f"large_snapshot /api/topics: 实收 {len(topics_body)} != Content-Length {declared}"
        )
    else:
        try:
            topics_obj = json.loads(topics_body)
            if topics_obj.get("tail_sentinel") != "ok_after_250kb":
                failures.append("large_snapshot /api/topics: 丢失尾部 sentinel 字段")
        except Exception as exc:  # noqa: BLE001
            failures.append(f"large_snapshot /api/topics: JSON 解析失败: {exc}")

    # SSE (/api/stream) 同样不得在 128KB 处截断
    with socket.create_connection(("127.0.0.1", port), timeout=5.0) as sock:
        sock.settimeout(5.0)
        sock.sendall(
            b"GET /api/stream HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"
        )
        buf = b""
        sse_line = None
        sse_deadline = time.time() + 5.0
        while time.time() < sse_deadline:
            chunk = sock.recv(65536)
            if not chunk:
                break
            buf += chunk
            while b"\n" in buf:
                line, _, buf = buf.partition(b"\n")
                line = line.rstrip(b"\r")
                if line.startswith(b"data:"):
                    sse_line = line[5:].strip()
                    break
            if sse_line is not None:
                break
        if sse_line is None:
            failures.append("large_snapshot /api/stream: 5s 内未收到 SSE data 帧")
            return
        if len(sse_line) <= 250_000:
            failures.append(
                f"large_snapshot /api/stream: SSE 帧疑被截断 ({len(sse_line)} <= 250000 字节)"
            )
            return
        try:
            sse_obj = json.loads(sse_line)
            if sse_obj.get("tail_sentinel") != "ok_after_250kb":
                failures.append("large_snapshot /api/stream: SSE 帧丢失尾部 sentinel 字段")
        except Exception as exc:  # noqa: BLE001
            failures.append(
                f"large_snapshot /api/stream: SSE JSON 解析失败 ({len(sse_line)} 字节): {exc}"
            )


def _wait_ready(port: int, timeout: float = 20.0) -> bool:
    # 走 /api/health/live：token/非 loopback 实例数据面要 token，
    # live 探针免 token 恒 200，是统一的判活口径。
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            code, _ = _raw_status_line(
                port, b"GET /api/health/live HTTP/1.1\r\n"
                      b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n",
                timeout=2.0)
            if code == 200:
                return True
        except Exception:
            pass
        time.sleep(0.25)
    return False


def _make_doc_root(tmp: Path) -> Path:
    """临时 doc root：<tmp>/tools/flowboard/index.html + js/app.js + 8MB .bin。

    `/tools/X` 会解析到 `dirname(html_path)` 去掉 `flowboard` 后的目录
    （monitor_server.c 的 /tools/ 路由），所以这样摆就够。
    """
    board = tmp / "tools" / "flowboard"
    (board / "js").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(REAL_INDEX, board / "index.html")
    if REAL_SMALL_ASSET.exists():
        shutil.copyfile(REAL_SMALL_ASSET, board / "js" / "app.js")
    # 不可压：os.urandom 保证 gzip 收不下去（何况 .bin 本来就不走 gzip）
    (tmp / "tools" / "big_incompressible.bin").write_bytes(os.urandom(BIG_BIN_BYTES))
    return board / "index.html"


def _pid_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
        return True
    except PermissionError:
        return True  # 存在但无权探活，仍算存活
    except ProcessLookupError:
        return False
    except OSError:
        return False


def _wait_pid_dead(pid: int, timeout: float = 5.0) -> bool:
    deadline = time.time() + timeout
    while time.time() < deadline:
        if not _pid_alive(pid):
            return True
        time.sleep(0.1)
    return not _pid_alive(pid)


def _check_demo_instance_lifecycle(tmp: Path, html_path: Path,
                                   topo_file: Path,
                                   failures: list[str]) -> None:
    """⑦ R6 demo 实例化真跑：两个 flowmond 实例各起一个
    sim/run demo（假 scripts/demo.sh，cwd 指向临时目录），
    停第一个只回收它自己的 demo 整组，第二个不受影响；
    再停第二个，同样整组回收无残留。此前 demo pid 是进程
    全局单槽且停服回收未真跑——本用例就是那条真链路。"""
    if os.name != "posix":
        return
    demo_tmp = tmp / "demo_case"
    (demo_tmp / "scripts").mkdir(parents=True, exist_ok=True)
    (demo_tmp / "scripts" / "demo.sh").write_text(
        "#!/bin/bash\n"
        "sleep 60 &\n"
        "echo $! > \"$DEMO_CHILD_FILE\"\n"
        "echo $$ > \"$DEMO_PID_FILE\"\n"
        "wait\n")
    instances = []
    demo_pids: list[int] = []
    try:
        for idx in (1, 2):
            port_d = _free_port()
            env_d = _env_without_ld_library_path(topo_file)
            env_d["DEMO_PID_FILE"] = str(demo_tmp / f"demo{idx}.pid")
            env_d["DEMO_CHILD_FILE"] = str(demo_tmp / f"demo{idx}.child")
            proc_d = subprocess.Popen(
                [str(FLOWMOND), "--port", str(port_d),
                 "--html-path", str(html_path)],
                cwd=str(demo_tmp), env=env_d,
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            instances.append((proc_d, port_d, idx))
            if not _wait_ready(port_d):
                failures.append(f"demo-case{idx}: flowmond 起不来")
                return
            code, body = _raw_status_line(
                port_d, b"POST /api/sim/run HTTP/1.1\r\n"
                        b"Host: 127.0.0.1\r\n"
                        b"Content-Type: application/json\r\n"
                        b"Content-Length: 16\r\n"
                        b"Connection: close\r\n\r\n"
                        b'{"route":"main"}')
            pid = int(body.get("pid", 0)) if isinstance(body, dict) else 0
            if code != 200 or pid <= 0:
                failures.append(
                    f"demo-case{idx} sim/run 应 200 带 pid: {code} {body}")
                return
            demo_pids.append(pid)
            # 同实例第二个 sim/run 仍 409（单槽守卫不因实例化失效）
            code, _ = _raw_status_line(
                port_d, b"POST /api/sim/run HTTP/1.1\r\n"
                        b"Host: 127.0.0.1\r\n"
                        b"Content-Type: application/json\r\n"
                        b"Content-Length: 16\r\n"
                        b"Connection: close\r\n\r\n"
                        b'{"route":"main"}')
            if code != 409:
                failures.append(
                    f"demo-case{idx} 第二个 sim/run 应 409: {code}")
            # 等假 demo 写下组长/子进程 pid 并核对组长即响应 pid
            deadline = time.time() + 5.0
            marker = child = 0
            while time.time() < deadline:
                pf = demo_tmp / f"demo{idx}.pid"
                cf = demo_tmp / f"demo{idx}.child"
                if pf.exists() and cf.exists():
                    marker = int(pf.read_text().strip() or 0)
                    child = int(cf.read_text().strip() or 0)
                    if marker and child:
                        break
                time.sleep(0.1)
            if marker != pid or not _pid_alive(pid) or not _pid_alive(child):
                failures.append(
                    f"demo-case{idx} 假 demo 未真跑: resp_pid={pid} "
                    f"marker={marker} child={child}")
                return
            instances[-1] = (proc_d, port_d, idx, pid, child)
        # 停第一个实例：只回收它自己的 demo 整组
        proc1, _, _, pid1, child1 = instances[0]
        _, _, _, pid2, child2 = instances[1]
        proc1.terminate()
        try:
            proc1.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc1.kill()
            failures.append("demo-case1 flowmond 停服超时")
        if not _wait_pid_dead(pid1) or not _wait_pid_dead(child1):
            failures.append(
                f"停实例1 后其 demo 整组未回收: pid={pid1} child={child1}")
        if not _pid_alive(pid2) or not _pid_alive(child2):
            failures.append(
                f"停实例1 误杀实例2 demo: pid={pid2} child={child2}")
        # 停第二个实例：同样整组回收
        proc2 = instances[1][0]
        proc2.terminate()
        try:
            proc2.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc2.kill()
            failures.append("demo-case2 flowmond 停服超时")
        if not _wait_pid_dead(pid2) or not _wait_pid_dead(child2):
            failures.append(
                f"停实例2 后其 demo 整组未回收: pid={pid2} child={child2}")
    finally:
        for inst in instances:
            proc_d = inst[0]
            if proc_d.poll() is None:
                proc_d.terminate()
                try:
                    proc_d.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc_d.kill()
        for pid in demo_pids:  # 兜底清理，不留 sleep 60 残组
            try:
                os.killpg(pid, 9)
            except OSError:
                pass


def main() -> int:
    if not FLOWMOND.exists():
        print(f"SKIP: {FLOWMOND} 不存在（先构建）")
        return 0

    port = _free_port()
    failures: list[str] = []
    tmp = Path(tempfile.mkdtemp(prefix="monitor_http_integrity_"))
    log = tmp / "flowmond.log"
    try:
        # 0) 先播下复现前提：陈旧 IPC 共享内存段（内含 test_bridges 的字母负载）。
        #    flowmond 启动后会连上它 —— 这是"管线被 kill / 进程崩溃后残留"的忠实模型。
        planted = _plant_stale_dashboard_shm()
        print(f"  陈旧 SHM 前提：{'已播下（test_bridges 发布端不清理段）' if planted else '未播下（test_bridges 未构建，跳过毒负载覆盖）'}")

        topo_file = tmp / "isolated_topology.json"
        html_path = _make_doc_root(tmp)
        proc = subprocess.Popen(
            [str(FLOWMOND), "--port", str(port), "--html-path", str(html_path)],
            cwd=str(ROOT),
            env=_env_without_ld_library_path(topo_file),
            stdout=log.open("w"), stderr=subprocess.STDOUT,
        )
        try:
            if not _wait_ready(port):
                print(f"FAIL: flowmond 起不来（{log}）")
                return 1

            # 0.5) 健康面：pipeline 未发数据时 liveness ok 但
            # readiness 必须 not_ready，status 不无条件 ok；
            # /api/health/ready 回 503。跨站 Origin 控制 POST 403。
            code, health = _get_status(port, "/api/health")
            if code != 200 or health.get("liveness") != "ok":
                failures.append(f"/api/health liveness 异常: {code} {health}")
            if health.get("readiness") != "not_ready" or health.get("status") == "ok":
                failures.append(
                    f"/api/health 无 pipeline 数据却报 ready/ok: {health}")
            if "rejected_payloads" not in health:
                failures.append("/api/health 未暴露 rejected_payloads 计数")
            code, _ = _get_status(port, "/api/health/ready")
            if code != 503:
                failures.append(f"/api/health/ready 未 ready 应 503，实得 {code}")
            with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
                sock.sendall(
                    b"POST /api/sim/run HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                    b"Origin: https://evil.example\r\n"
                    b"Content-Type: application/json\r\n"
                    b"Content-Length: 2\r\nConnection: close\r\n\r\n{}")
                sock.settimeout(10.0)
                resp = sock.recv(4096)
            if b" 403 " not in resp.split(b"\r\n", 1)[0]:
                failures.append(f"跨站 Origin 控制 POST 未被 403: {resp[:80]!r}")

            # 0.6) ⑦ R2 防线负例：Host allowlist（DNS rebinding）、
            # exec 类 GET 跨站触发、fps=0 不假健康、阈值暴露。
            for evil_path in ("/api/health", "/api/debug/nodes"):
                code, _ = _raw_status_line(
                    port, f"GET {evil_path} HTTP/1.1\r\n"
                          f"Host: evil.example\r\nConnection: close\r\n\r\n"
                          .encode())
                if code != 403:
                    failures.append(f"evil Host GET {evil_path} 未被 403: {code}")
            code, _ = _raw_status_line(
                port, b"GET /api/training/status HTTP/1.1\r\n"
                      b"Host: 127.0.0.1\r\nSec-Fetch-Site: cross-site\r\n"
                      b"Connection: close\r\n\r\n")
            if code != 403:
                failures.append(f"跨站 exec GET training/status 未被 403: {code}")
            code, _ = _raw_status_line(
                port, b"GET /api/ops/status HTTP/1.1\r\n"
                      b"Host: 127.0.0.1\r\nOrigin: https://evil.example\r\n"
                      b"Connection: close\r\n\r\n")
            if code != 403:
                failures.append(f"跨站 Origin exec GET ops/status 未被 403: {code}")
            # 0.7) ⑦ R3 防线负例：重复 Host 拒收、畸形 Origin
            # 不判 loopback（127.999.../[::1]evil 两形态亲跑实锤过）。
            for dup_host in (
                b"GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"Host: evil.example\r\nConnection: close\r\n\r\n",
                b"GET /api/health HTTP/1.1\r\nHost: evil.example\r\n"
                b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n",
            ):
                code, _ = _raw_status_line(port, dup_host)
                if code != 403:
                    failures.append(f"重复 Host 未被 403: {code}")
            for bad_origin in (b"http://127.999.999.999",
                               b"http://[::1]evil.example",
                               b"http://127.0.0.1:99999"):
                code, _ = _raw_status_line(
                    port, b"POST /api/sim/run HTTP/1.1\r\n"
                          b"Host: 127.0.0.1\r\nOrigin: " + bad_origin +
                          b"\r\nContent-Type: application/json\r\n"
                          b"Content-Length: 2\r\nConnection: close\r\n\r\n{}")
                if code != 403:
                    failures.append(
                        f"畸形 Origin {bad_origin!r} 未被 403: {code}")
            # 合法 loopback Origin 预检仍回 ACAO
            with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
                sock.sendall(
                    b"OPTIONS /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                    b"Origin: http://127.0.0.1:5173\r\n"
                    b"Connection: close\r\n\r\n")
                sock.settimeout(10.0)
                resp = sock.recv(4096)
            if b"Access-Control-Allow-Origin: http://127.0.0.1:5173" not in resp:
                failures.append(f"合法 loopback Origin 预检未回 ACAO: {resp[:120]!r}")
            # 0.8) ⑦ R4 防线负例：头名后空白/obs-fold/裸 LF 畸形头、
            # 重复 token/Sec-Fetch-Site 拒收（走私面同族）。
            for malformed in (
                b"GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"Host : evil.example\r\nConnection: close\r\n\r\n",
                b"GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b" evil.example\r\nConnection: close\r\n\r\n",
                b"GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\n"
                b"Host: evil.example\r\nConnection: close\r\n\r\n",
                b"GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"X-Flowmond-Token: a\r\nX-Flowmond-Token: b\r\n"
                b"Connection: close\r\n\r\n",
                b"GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"Sec-Fetch-Site: same-origin\r\n"
                b"Sec-Fetch-Site: cross-site\r\n"
                b"Connection: close\r\n\r\n",
            ):
                code, _ = _raw_status_line(port, malformed)
                if code != 403:
                    failures.append(f"畸形/重复头未被 403: {code} {malformed[:60]!r}")
            # 0.9) ⑦ R5 防线负例：重复 CL / TE+CL / CL 尾随垃圾
            # 拒收，小写 content-length 合法执行，请求行裸 LF 与
            # 头值控制字符拒收，Sec-Fetch-Site 值大小写变体拒收，
            # 分段到达的合法请求不许误杀。
            for bad_cl in (
                b"POST /api/vis/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"Content-Length: 9\r\nContent-Length: 999\r\n"
                b"Connection: close\r\n\r\n{\"fps\":0}",
                b"POST /api/vis/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"Content-Length: 9\r\nTransfer-Encoding: chunked\r\n"
                b"Connection: close\r\n\r\n{\"fps\":0}",
                b"POST /api/vis/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"Transfer-Encoding: chunked\r\n"
                b"Connection: close\r\n\r\n0\r\n\r\n",
            ):
                code, _ = _raw_status_line(port, bad_cl)
                if code != 403:
                    failures.append(f"重复 CL/TE 未被 403: {code} {bad_cl[:60]!r}")
            for garbage_cl in (b"9abc", b" 9 9", b"+9", b"09", b"9,9"):
                code, _ = _raw_status_line(
                    port,
                    b"POST /api/vis/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                    b"Content-Length: " + garbage_cl + b"\r\n"
                    b"Connection: close\r\n\r\n{\"fps\":0}")
                if code == 200:
                    failures.append(f"CL 尾随垃圾 {garbage_cl!r} 被执行: {code}")
            code, vis = _raw_status_line(
                port, b"POST /api/vis/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      b"content-length: 10\r\nConnection: close\r\n\r\n"
                      b'{"fps":60}')
            if code != 200 or vis.get("healthy") is not True:
                failures.append(f"小写 content-length 应合法执行: {code} {vis}")
            for malformed5 in (
                # 请求行裸 LF
                b"GET /api/health/live HTTP/1.1\nX-A: 1\r\n"
                b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n",
                # 头值控制字符（VT）藏在 Sec-Fetch-Site 值尾
                b"POST /api/vis/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"Sec-Fetch-Site: cross-site\x0b\r\n"
                b"Content-Length: 9\r\nConnection: close\r\n\r\n"
                b'{"fps":0}',
                # Sec-Fetch-Site 值大小写变体
                b"POST /api/vis/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"Sec-Fetch-Site: Cross-Site\r\n"
                b"Content-Length: 9\r\nConnection: close\r\n\r\n"
                b'{"fps":0}',
                # 头区内嵌 NUL 后藏重复 Host
                b"GET /api/health/live HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                b"X-A: b\x00\r\nHost: evil.example\r\n"
                b"Connection: close\r\n\r\n",
            ):
                code, _ = _raw_status_line(port, malformed5)
                if code != 403:
                    failures.append(
                        f"R5 畸形头未被 403: {code} {malformed5[:60]!r}")
            # 分段到达的合法请求：头切三段、段间停顿，body 再分段
            with socket.create_connection(("127.0.0.1", port),
                                          timeout=10) as sock:
                sock.sendall(b"POST /api/vis/health HTTP/1.1\r\n"
                             b"Host: 127.0.0.1\r")
                time.sleep(0.3)
                sock.sendall(b"\nContent-Length: 10\r\n"
                             b"Connection: close\r\n")
                time.sleep(0.3)
                sock.sendall(b"\r\n{\"fps\":")
                time.sleep(0.2)
                sock.sendall(b"60}")
                sock.settimeout(10.0)
                resp = b""
                while b"\r\n\r\n" not in resp:
                    piece = sock.recv(4096)
                    if not piece:
                        break
                    resp += piece
                if not resp.startswith(b"HTTP/1.1 200"):
                    failures.append(f"分段合法请求被误杀: {resp[:120]!r}")
            # 0.10) ⑦ R6：pipelined carryover + 头上限 16KiB。
            # 同连接一次 sendall 连发两请求，过读字节不许被
            # 静默丢弃（此前只回一个响应）；POST body 后紧跟
            # 下一请求同理按 CL 切分保留尾部。
            with socket.create_connection(("127.0.0.1", port),
                                          timeout=10) as sock:
                sock.sendall(
                    b"GET /api/health/live HTTP/1.1\r\n"
                    b"Host: 127.0.0.1\r\n\r\n"
                    b"GET /api/health HTTP/1.1\r\n"
                    b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n")
                resps = _read_n_responses(sock, 2)
                if [r[0] for r in resps] != [200, 200]:
                    failures.append(
                        f"pipelined 双 GET 应回两个 200: "
                        f"{[r[0] for r in resps]}")
                elif resps[0][1].get("connection") != "keep-alive":
                    failures.append(
                        f"pipelined 首响应应 keep-alive: {resps[0][1]}")
            with socket.create_connection(("127.0.0.1", port),
                                          timeout=10) as sock:
                sock.sendall(
                    b"POST /api/vis/health HTTP/1.1\r\n"
                    b"Host: 127.0.0.1\r\n"
                    b"Content-Length: 10\r\n\r\n"
                    b'{"fps":60}'
                    b"GET /api/health/live HTTP/1.1\r\n"
                    b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n")
                resps = _read_n_responses(sock, 2)
                if [r[0] for r in resps] != [200, 200]:
                    failures.append(
                        f"pipelined POST+GET 应回两个 200: "
                        f"{[r[0] for r in resps]}")
                elif b'"healthy":true' not in resps[0][2]:
                    failures.append(
                        f"pipelined POST 响应异常: {resps[0][2][:80]!r}")
                elif resps[0][1].get("connection") != "keep-alive":
                    failures.append(
                        f"pipelined POST 首响应应 keep-alive: "
                        f"{resps[0][1]}")
            # 8KiB cookie 头合法执行（此前 4KiB 上限误杀 403）
            code, _ = _raw_status_line(
                port, b"GET /api/health/live HTTP/1.1\r\n"
                      b"Host: 127.0.0.1\r\nCookie: " + b"a" * 8192 +
                      b"\r\nConnection: close\r\n\r\n")
            if code != 200:
                failures.append(f"8KiB cookie 头应 200，实得 {code}")
            # 超 16KiB 头区回 431 点名，不伪装畸形 403
            code, body431 = _raw_status_line(
                port, b"GET /api/health/live HTTP/1.1\r\n"
                      b"Host: 127.0.0.1\r\nCookie: " + b"a" * 17000 +
                      b"\r\nConnection: close\r\n\r\n")
            if code != 431 or "header too large" not in str(
                    body431.get("error", "")):
                failures.append(
                    f"超限头应 431 点名，实得 {code} {body431}")
            # 0.11) ⑦ R7：重复 Connection/Accept-Encoding/Expect
            # 一律 403（此前首胜：keep-alive+close 双头第二个
            # close 被忽略，与重复 Host/CL 口径不一致）。
            for dup_hdr in (
                b"GET /api/health/live HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\nConnection: keep-alive\r\n"
                b"Connection: close\r\n\r\n",
                b"GET /api/health/live HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\nConnection: close\r\n"
                b"Connection: keep-alive\r\n\r\n",
                b"GET /api/health/live HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\nAccept-Encoding: gzip\r\n"
                b"Accept-Encoding: identity\r\n"
                b"Connection: close\r\n\r\n",
                b"POST /api/vis/health HTTP/1.1\r\n"
                b"Host: 127.0.0.1\r\nContent-Length: 10\r\n"
                b"Expect: 100-continue\r\nExpect: 100-continue\r\n"
                b"Connection: close\r\n\r\n{\"fps\":60}",
            ):
                code, _ = _raw_status_line(port, dup_hdr)
                if code != 403:
                    failures.append(
                        f"重复 Connection/Accept-Encoding/Expect "
                        f"未被 403: {code} {dup_hdr[:60]!r}")
            # 路由名单对账（R4+R7）：敏感路由单表与 dispatch 分支
            # 必须对齐——POST 分支除只读 map/* 外恰等于控制集，
            # 副作用集（传递污染，见下）恰等于敏感名单。新增
            # 副作用路由漏登记名单在此红，不静默降级为只读面。
            _src = (ROOT / "src" / "core" / "monitor_server.c").read_text()
            import re as _re
            _table = set(_re.findall(
                r'\{"(POST|GET)",\s*"(/api/[^"]+)",\s*ROUTE_(CONTROL_POST|EXEC_GET)\}',
                _src))
            _control = {p for m, p, k in _table if k == "CONTROL_POST"}
            _exec = {p for m, p, k in _table if k == "EXEC_GET"}
            # method 与 kind 必须一致（R5：此前 method 字段无人
            # 消费，写错 method 对账不红）
            for _mth, _pth, _kind in _table:
                if (_kind == "CONTROL_POST") != (_mth == "POST"):
                    failures.append(
                        f"敏感路由 method/kind 不一致: {_mth} {_pth} {_kind}")
            _dispatch = _src[_src.index("static bool dispatch_request"):]
            _post_at = _dispatch.index('strcmp(method, "POST") == 0')
            _get_at = _dispatch.index('strcmp(path, "/api/health")')
            _post_paths = set(_re.findall(
                r'strcmp\(path,\s*"(/api/[^"]+)"\)',
                _dispatch[_post_at:_get_at]))
            _readonly_post = {"/api/map/routes", "/api/map/preview",
                              "/api/map/segment"}
            if _post_paths - _readonly_post != _control:
                failures.append(
                    f"POST dispatch 与控制名单不对账: "
                    f"dispatch={sorted(_post_paths)} control={sorted(_control)}")
            # dispatch 路径比较只许 strcmp 字面形态（R5：strncmp
            # 前缀路由/变量路径能绕过上面的集合对账）
            _dispatch_body = _dispatch[:_dispatch.index(
                "static void handle_client")]
            if _re.search(r'strncmp\(path,\s*"/api/', _dispatch_body):
                failures.append("dispatch 出现 strncmp /api 前缀路由，绕对账")
            _strcmp_all = len(_re.findall(r"strcmp\(path,", _dispatch_body))
            _strcmp_lit = len(_re.findall(
                r'strcmp\(path,\s*"/', _dispatch_body))
            if _strcmp_all != _strcmp_lit:
                failures.append(
                    f"dispatch 有非字面路径比较: {_strcmp_all} vs {_strcmp_lit}")
            # fork 只许 sim/run 一处（控制集内）；system/popen 不许
            # 直接出现在 dispatch（helper 形态由下面传递污染抓）。
            if len(_re.findall(r"\bfork\(\)", _dispatch_body)) != 1:
                failures.append("dispatch fork 点数 != 1（sim/run）")
            if _re.search(r"\b(system|popen)\s*\(", _dispatch_body):
                failures.append("dispatch 出现 system/popen")
            # 副作用传递污染对账（R7+R8，收 R6 架构 G1 与
            # R7 两席差项）：此前 GET exec 对账是分支后 4000
            # 字符窗内找 exec_*/fork 的静态正则，新增 GET 路由
            # 调不以 exec_ 命名的 helper 即绕过名单。R7 改全
            # 文件传递污染后两席仍实锤五格，R8 逐格收：
            #   ①分支全集：分支头按 if 条件括号配平解析，
            #     双括号/else-if/bool 变量中转都认；dispatch
            #     内每个 path 字面比较必须归属某个分支头
            #     （或 bool 中转赋值、或同路径分支体内复查），
            #     无归属即对账失败，不许被上一分支吞段。
            #   ②精确安全名单：_SAFE_EXTERNAL 逐名登记，
            #     删 str/mem/cJSON_ 前缀放行——跨 TU 的
            #     string_store_save() 不再按命名当只读。
            #   ③变量 mode/flags：fopen/freopen 只认字面
            #     "r"/"rb"/"rt"，open/openat 只认字面
            #     O_RDONLY(|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK)，
            #     变量/拼接/表达式一律按写副作用污染。
            #   ④回调边：引用本文件函数名（传参/取址/存表，
            #     不只是调用）即建边，被引用函数污染则引用者
            #     污染；qsort 比较器、注册回调、函数指针表
            #     都逃不掉。间接调用的未知被调用名默认污染。
            #   ⑤嵌套归属：分支 body 按花括号配平定界，嵌套
            #     路径分支的 body 从外层扣除、只归内层；
            #     else 体不归该分支；分支后公共尾巴不归
            #     上一分支。POST/GET 按分支头是否落在
            #     POST 块内判定，不再数深度。
            # R9（R8 两席 8.9/8.9）再收六格：⑥path 比较
            #   全集——只认 strcmp(path,字面) 双向 canonical
            #   形态（反向 bool 中转同认），strncmp/strcasecmp/
            #   memcmp/别名变量/path[i] 字符比较/switch/goto
            #   一律 problems，静态前缀 strncmp 三处逐字登记；
            #   dispatch 内每个 /api/ 字面必须是 strcmp 实参。
            #   ⑦无归属段——dispatch 扣分支头/body/else/bool
            #   赋值后剩余段（序言/公共尾巴/else-if 非路径体/
            #   goto 标签段）同口径扫副作用，命中 problems。
            #   ⑧单语句定界按语句结构（for/while/do/if/switch
            #   头后语句整段），不再首个分号截断。
            #   ⑨全局表——文件作用域初始化器引用污染/未知
            #   函数的全局名登记为污染 callable，dispatch
            #   引用即副作用；间接调用 (*x)()/x->f()/x.f()
            #   默认副作用。⑩安全名单语义——write/fprintf/
            #   printf/fputs/fflush/fclose/close/memset/
            #   pthread_cond_signal 是写面原语，只许出现在
            #   逐名登记的现存 IO/日志/生命周期函数内，新
            #   helper 里出现即污染；dispatch 段内 close 只
            #   认 close(fd) 响应面、memset/memcpy 只认本地
            #   数组/&本地目标，写任意 fd/FILE/ms 即副作用。
            # R10（R9 两席 8.9/8.9）再收五格：⑪状态直写
            #   ——成员/解引用/下标赋值不经调用也是副作用，
            #   ms->running=false 在 helper/分支内即污染，
            #   本地结构体/数组写不误杀；⑫参数写原语与
            #   能力型名字——memcpy/snprintf/free/waitpid/
            #   join/unlock/read/fdopen 只认本地自有目标或
            #   逐名登记函数；⑬别名来源——本地句柄例外只
            #   认初始化自有来源，参数/成员拷贝一跳不洗白；
            #   ⑭全局声明全集——多声明符逐名、小写 typedef
            #   类型、非 static 函数指针、struct 类型表、
            #   函数内 static 状态全登记；⑮间接调用全形态
            #   ——下标/成员/解引用被调用表达式默认副作用。
            # R11（R10 两席 8.9/8.9）再收七格：⑯左值拼写
            #   全集——cast/下标成员/指针算术/解引用括号换
            #   拼写仍是状态写，目标先剥 cast/括号按基名
            #   身份判定；⑰容器别名——本地数组/结构体元素
            #   装参数/成员身份、memcpy(&标量,&成员) 一跳
            #   不洗白；⑱返回成员指针——helper 返回参数
            #   成员地址/参数派生指针，调用结果即别名来源，
            #   解引用写不跨界洗白；⑲宏体——#define 宏体
            #   同口径扫副作用，对象式宏藏语句引用即污染；
            #   ⑳安全名单 mutating 名字——__atomic_*/fread/
            #   fseek/cJSON_Add*/inet_pton/strtod 等按目标
            #   语义判定，不再按名当只读；㉑括号成员间接
            #   调用 (ms->handler)()；㉒attribute 全局声明
            #   剥 __attribute__((...)) 后登记。
            # R12（R11 两席 8.9/8.9）再收四格：㉓容器装入
            #   形态全集——memcpy 容器本体、数组 designated
            #   初始化器、数组结构体元素、复合字面量结构体
            #   成员链，身份装入不分语法拼写；㉔返回 identity
            #   派生指针——return 参数本身/成员值/下标取址/
            #   指针算术/本地中转/三元分支，调用结果直写
            #   成员/下标与赋值中转同口径，外部 getter 返回
            #   别名（getenv/strchr/cJSON_GetObjectItem）同；
            #   ㉕出参 getter 目标语义——discovery/health/
            #   message_bus/flow_temp_path/auto_tuner 等写
            #   出参的安全名单名字按出参位置判定，只许本地
            #   自有目标或逐名登记函数，mutex/cond init/
            #   destroy、fp_env_init、deflateBound、va_end、
            #   cJSON_ParseWithLengthOpts 出参同口径；
            #   ㉖alignas 声明剥离——_Alignas/alignas/_Atomic
            #   与 attribute/declspec 同口径登记全局。
            # R13（R12 两席 8.9/8.9）再收容器装入拼写
            # 残口：㉗值叶子递归——三元/GNU ?: /逗号/
            # 语句表达式/cast 包裹的身份叶子进全部装入
            # 位置（初始化器/元素/字段/designated/memcpy
            # 源）；㉘designated 链 {[0].m=} 与嵌套花
            # 括号同口径；㉙元素复合字面量赋值与 memcpy
            # 目标 cast/指针算术按基名判定；㉚解引用
            # 存入 *ps=/*(ps+1)=/*pp=、复合赋值装入
            # fds[0]+=fd/f+=fd、条件内赋值 if((ps[0]=ms))
            # 与直达赋值同口径，本地指针 points-to 一跳
            # 不洗白。
            # R14（R13 两席 8.9/8.9）再收五组：㉛下标
            # 交换装入 0[ps]=ms 与 ps[0]=ms 同口径；
            # ㉜整数 cast 身份叶子 (void*)(uintptr_t)ms/
            # (long)ms 复合赋值与指针 cast 同口径剥离；
            # ㉝memcpy 复合字面量源 (void*[]){ms} 与
            # 语句表达式声明中转源剥到叶子判定；
            # ㉞解引用 cast 存入 *(void**)ps=ms 与
            # cast 元素 ((void**)ps)[0]=ms 同口径；
            # ㉟声明登记终止符不消费，无初始化声明后
            # 下一声明不漏登记（奇偶漏登记洗白封死）。
            # R15（R14 两席 8.9/8.9）再收三处文法子集：
            # 36.交换下标完整文法——整数字面量全集
            # （hex/后缀/字符字面量）与括号/cast/算术/
            # &elem 容器表达式和正常下标位同口径，装入/
            # 使用/目标分类/返回中转四面同修；37.cast
            # 文法——后置 const/volatile、enum cast、
            # 非 *_t typedef 型名查登记表、恒等尾巴字面
            # 量后缀、双重取负、指针差恒等、解引用 cast
            # 经 char*/整数 cast 中转同口径；38.声明登记
            # 文法——指针后限定符与 register/extern 存储
            # 类进登记，装入/初始化器/dispatch 三面同
            # 口径。三类词法形态抽共享片段单源，不再
            # 各正则自带一份不完整 C 文法子集。
            # R16（R15 两席 8.9/8.9）再收表达式文法：
            # 39.容器表达式——任意层括号/&* 抵消/三元
            # 分支/逗号末操作数容器与正常下标位同口径，
            # 容器根解析单源供装入/身份/本地目标/目标
            # 分类共用；40.解引用 cast 中转括号/cast
            # 层迭代剥离不设上界；41.声明限定符全集
            # ——_Atomic 前/后置与 _Atomic(T)、typedef
            # 型名后 const/volatile/restrict、多词内置
            # 类型进登记，cast 限定符同源。
            # 危险原语/未登记外部调用污染所在函数，再沿
            # 调用+回调边传递；dispatch 分支 body（扣嵌套）
            # 触到污染即副作用分支。POST 副作用集须恰等于
            # 控制集、GET 副作用集须恰等于 exec 集，且
            # problems 必须为空。
            _SAFE_EXTERNAL = {
                "FD_SET", "FD_ZERO", "__atomic_add_fetch",
                "__atomic_sub_fetch", "access", "auto_tuner_get_all",
                "cJSON_AddBoolToObject", "cJSON_AddItemToArray",
                "cJSON_AddItemToObject", "cJSON_AddNumberToObject",
                "cJSON_AddObjectToObject", "cJSON_AddStringToObject",
                "cJSON_CreateArray", "cJSON_CreateObject",
                "cJSON_Delete", "cJSON_Duplicate", "cJSON_GetArraySize",
                "cJSON_GetObjectItemCaseSensitive", "cJSON_IsArray",
                "cJSON_IsBool", "cJSON_IsNumber", "cJSON_IsObject",
                "cJSON_IsString", "cJSON_IsTrue", "cJSON_Parse",
                "cJSON_ParseWithLengthOpts", "cJSON_PrintUnformatted",
                "cJSON_free", "calloc", "clock_gettime",
                "clock_now_monotonic_wall_us", "clock_now_realtime_us",
                "close", "deflate", "deflateBound", "deflateEnd",
                "deflateInit2", "discovery_copy_topology", "fclose",
                "fdopen", "fflush", "flow_temp_path", "fp_env_init",
                "fprintf", "fputs", "fread", "free", "fseek", "ftell",
                "getenv", "health_get_all", "health_is_all_ok",
                "htonl", "htons", "inet_pton", "isfinite", "malloc",
                "memchr", "memcmp", "memcpy", "memset",
                "message_bus_get_all_topic_stats",
                "message_bus_get_stats",
                "monitor_remote_stats_stale_sec", "poll", "printf",
                "pthread_cond_destroy", "pthread_cond_init",
                "pthread_cond_signal", "pthread_cond_timedwait",
                "pthread_detach", "pthread_join",
                "pthread_mutex_destroy", "pthread_mutex_init",
                "pthread_mutex_lock", "pthread_mutex_unlock",
                "qsort", "read", "realloc", "select", "snprintf",
                "strcasecmp", "strcasestr", "strchr", "strcmp",
                "strcspn", "strlen", "strncasecmp", "strncmp",
                "strpbrk", "strrchr", "strstr", "strtod", "usleep",
                "va_copy", "va_end", "va_start", "vsnprintf",
                "waitpid", "write",
            }
            _PRIMITIVES = {
                "fork", "vfork", "clone", "system", "popen", "kill",
                "raise", "signal", "pthread_create", "unlink",
                "remove", "rename", "mkdir", "rmdir", "mkstemp",
                "creat", "truncate", "chmod", "chown", "symlink",
                "link", "setenv", "putenv", "unsetenv", "abort",
                "_exit", "dup2", "setsid", "pipe", "socket", "bind",
                "listen", "accept", "setsockopt", "shutdown",
                "health_heartbeat", "health_register", "health_init",
                "health_record_latency", "health_record_stall",
            }
            _KEYWORDS = {"if", "for", "while", "return", "sizeof",
                         "defined", "else", "switch",
                         "int", "char", "void", "long", "short",
                         "unsigned", "signed", "float", "double",
                         "bool", "_Bool", "struct", "union",
                         "enum", "const", "volatile", "restrict",
                         "static", "extern", "register", "auto",
                         "typedef", "_Thread_local", "inline",
                         "_Atomic", "_Alignas", "alignas",
                         "__attribute__", "__declspec",
                         "__extension__"}
            # 写面原语语义（R9）：名字在 _SAFE_EXTERNAL 里只
            # 表示已知，不表示只读。下列名字只许出现在逐名
            # 登记的现存函数内（响应 IO/stderr 日志/连接与
            # 进程生命周期/出参初始化），新 helper 里出现
            # 即污染所在函数——write(g_log_fd)/fprintf(g_fp)
            # 不再按名当只读。dispatch 段内另有更严口径，
            # 见 _seg_effect。
            _WRITE_ALLOWED = {
                "write": {"safe_write", "exec_python_tool",
                          "server_thread_fn"},
                "fprintf": {"env_sec_clamped", "server_thread_fn",
                            "monitor_server_create",
                            "monitor_server_inject_dashboard_json"},
                "printf": {"server_thread_fn",
                           "monitor_server_stop"},
                "fputs": {"dispatch_request"},
                "fflush": {"dispatch_request"},
                "fclose": {"read_file", "dispatch_request"},
                "close": {"exec_collect", "exec_python_tool",
                          "exec_incident_trace", "guard_403",
                          "finish_response", "dispatch_request",
                          "close_after_drain", "handle_client",
                          "server_thread_fn"},
                "memset": {"readiness_snapshot", "gzip_compress",
                           "exec_collect",
                           "monitor_server_get_freshness_stats"},
                "pthread_cond_signal": {
                    "monitor_server_inject_dashboard_json"},
            }

            # 能力型名字语义（R10）：free/waitpid/join/unlock/
            # read/fdopen/memcpy/snprintf 等不是只读——作用于
            # 参数/成员/全局目标即副作用，只许逐名登记的现存
            # 函数内出现；作用于本函数本地自有目标（本地数组/
            # &本地/open/malloc/read_file 等自有句柄）不误杀。
            # 新 helper 里 free(p)/waitpid(-1)/join(ms->thread)
            # 不再按名当只读。dispatch 段同口径（见 _seg_effect）。
            _CAPABILITY_ALLOWED = {
                "free": {"client_thread_fn", "dashboard_schema_ok",
                         "exec_incident_trace", "exec_python_tool",
                         "gzip_compress", "handle_client",
                         "handle_sse", "monitor_server_destroy",
                         "monitor_server_inject_dashboard_json",
                         "read_post_body", "send_response_full_bytes",
                         "serve_json_snapshot", "server_thread_fn"},
                "realloc": {"ensure_heap_buf", "exec_collect"},
                "cJSON_Delete": {"exec_incident_trace",
                                 "monitor_server_inject_dashboard_json"},
                "cJSON_free": set(),
                "waitpid": {"exec_collect", "route_demo_stop"},
                "pthread_join": {"monitor_server_stop"},
                "pthread_detach": {"server_thread_fn"},
                "pthread_mutex_lock": {
                    "build_cached_dashboard_json_dyn",
                    "build_sse_json_dyn", "client_thread_fn",
                    "fresh_bump", "fresh_snapshot", "handle_sse",
                    "monitor_server_dashboard_age_sec",
                    "monitor_server_get_remote_stats_summary",
                    "monitor_server_inject_dashboard_json",
                    "monitor_server_inject_remote_stats",
                    "monitor_server_set_ipc_health",
                    "monitor_server_stats_age_sec",
                    "monitor_server_stop", "readiness_snapshot",
                    "route_demo_stop", "server_thread_fn"},
                "pthread_mutex_unlock": {
                    "build_cached_dashboard_json_dyn",
                    "build_sse_json_dyn", "client_thread_fn",
                    "fresh_bump", "fresh_snapshot", "handle_sse",
                    "monitor_server_dashboard_age_sec",
                    "monitor_server_get_remote_stats_summary",
                    "monitor_server_inject_dashboard_json",
                    "monitor_server_inject_remote_stats",
                    "monitor_server_set_ipc_health",
                    "monitor_server_stats_age_sec",
                    "monitor_server_stop", "readiness_snapshot",
                    "route_demo_stop", "server_thread_fn"},
                "pthread_cond_timedwait": {"handle_sse"},
                "pthread_cond_wait": set(),
                "read": {"close_after_drain", "exec_collect",
                         "handle_client", "read_post_body"},
                "fdopen": set(),
                "memcpy": {"build_cached_dashboard_json_dyn",
                           "handle_client", "handle_sse",
                           "header_value",
                           "monitor_server_inject_dashboard_json",
                           "read_post_body"},
                "memmove": set(),
                "snprintf": {"build_cached_dashboard_json_dyn",
                             "exec_send_result", "guard_403",
                             "host_is_allowed",
                             "monitor_server_create",
                             "monitor_server_inject_dashboard_json",
                             "monitor_server_inject_remote_stats",
                             "resolve_tools_script_path",
                             "send_response_full_bytes",
                             "send_response_ka", "server_thread_fn"},
                "vsnprintf": {"appendf_dyn"},
                "sprintf": set(), "strcpy": set(),
                "strncpy": set(), "strcat": set(),
                # R11：安全名单内 mutating 名字按目标语义
                # 判定（见 _capability_local_ok），只许本地
                # 自有目标或逐名登记的现存函数。
                "fread": {"read_file"}, "fseek": {"read_file"},
                "ftell": {"read_file"}, "inet_pton": set(),
                "strtod": set(), "clock_gettime": set(),
                "poll": set(), "select": set(), "qsort": set(),
                "deflate": {"gzip_compress"},
                "deflateInit2": {"gzip_compress"},
                "deflateEnd": {"gzip_compress"},
                "va_start": {"appendf_dyn"},
                "va_copy": {"appendf_dyn"},
                "FD_SET": set(), "FD_ZERO": set(),
                "__atomic_add_fetch": {"exec_acquire",
                                       "exec_release"},
                "__atomic_sub_fetch": {"exec_acquire",
                                       "exec_release"},
                # R12：出参 getter 按出参位置判定（见
                # _capability_local_ok），只许本地自有目标
                # 或逐名登记的现存函数；dispatch 段内本地
                # 缓冲调用不误杀，写 ms 成员即副作用。
                "discovery_copy_topology": {
                    "build_sse_json_dyn"},
                "message_bus_get_stats": {
                    "build_sse_json_dyn"},
                "message_bus_get_all_topic_stats": {
                    "build_sse_json_dyn"},
                "health_get_all": set(),
                "auto_tuner_get_all": set(),
                "flow_temp_path": set(),
                "pthread_mutex_init": {
                    "monitor_server_create"},
                "pthread_cond_init": {
                    "monitor_server_create"},
                "pthread_mutex_destroy": {
                    "monitor_server_destroy"},
                "pthread_cond_destroy": {
                    "monitor_server_destroy"},
                "cJSON_ParseWithLengthOpts": {
                    "monitor_server_inject_dashboard_json"},
                "fp_env_init": {"client_thread_fn",
                                "server_thread_fn"},
                "deflateBound": {"gzip_compress"},
                "va_end": {"appendf_dyn"},
            }
            # 状态直写登记（R10）：成员/解引用/下标赋值不经
            # 调用也是副作用。现存函数里写参数成员/出参的
            # 逐名登记；新 helper 里 ms->running=false、
            # *out=x、p[i]=x 即污染。本地结构体字段/本地
            # 数组/本地自有指针的写不误杀（目标语义判定）。
            _STATE_WRITE_ALLOWED = {
                "appendf_dyn", "build_cached_dashboard_json_dyn",
                "build_sse_json_dyn", "client_thread_fn",
                "dashboard_schema_ok", "ensure_heap_buf",
                "exec_collect", "exec_incident_trace",
                "exec_python_tool", "fresh_bump", "gzip_compress",
                "handle_client", "handle_sse", "header_value",
                "json_safe_str", "monitor_server_create",
                "monitor_server_destroy",
                "monitor_server_get_freshness_stats",
                "monitor_server_get_remote_stats_summary",
                "monitor_server_inject_dashboard_json",
                "monitor_server_inject_remote_stats",
                "monitor_server_is_ready",
                "monitor_server_set_ipc_health",
                "monitor_server_start", "monitor_server_stop",
                "parse_content_length_value", "parse_ipv4_strict",
                "path_last_sep", "read_file", "read_post_body",
                "resolve_tools_script_path", "route_demo_stop",
                "send_response_full_bytes", "serve_json_snapshot",
                "server_thread_fn", "sse_flatten_payload",
            }

            _STRIP_RE = _re.compile(
                r"/\*.*?\*/|/\*.*|//[^\n]*"
                r'|"(?:\\.|[^"\\])*"'
                r"|'(?:\\.|[^'\\])*'",
                _re.S)

            def _strip_c(text, keep_strings):
                # 注释/字符串剥离（保长保行）：正则 token 扫描
                # （R11 性能，86 变异形态各跑一遍分析器）。
                def _blank(seg):
                    return "".join(
                        "\n" if c == "\n" else " " for c in seg)
                out, last = [], 0
                for _m in _STRIP_RE.finditer(text):
                    out.append(text[last:_m.start()])
                    _seg = _m.group(0)
                    if keep_strings and _seg[0] in "\"'":
                        out.append(_seg)
                    elif _seg[0] == "'":
                        # 字符字面量是整数字面量（R15）：
                        # 剥成同长 0+空格，'\0'[ps] 交换
                        # 下标与 + '\0' 恒等尾巴按数值
                        # 判定，不被空白吞掉形态。
                        out.append("0" + " " * (len(_seg) - 1))
                    else:
                        out.append(_blank(_seg))
                    last = _m.end()
                out.append(text[last:])
                return "".join(out)

            _DELIM_RE = {
                "(": _re.compile(r"[()]"),
                "{": _re.compile(r"[{}]"),
                "[": _re.compile(r"[\[\]]"),
            }

            def _match_delim(code, i, open_c, close_c):
                # code 已剥字符串/注释，括号不会藏在字面量里。
                # 正则只扫定界符（R21 性能：变异表 294 形态
                # 各跑一遍分析器，逐字扫描撞 CTest 超时）。
                _pat = _DELIM_RE.get(open_c)
                if _pat is None:
                    _pat = _re.compile(
                        _re.escape(open_c) + "|" +
                        _re.escape(close_c))
                    _DELIM_RE[open_c] = _pat
                depth = 0
                for _m in _pat.finditer(code, i):
                    if _m.group(0) == open_c:
                        depth += 1
                    else:
                        depth -= 1
                        if depth == 0:
                            return _m.start()
                return len(code) - 1

            def _stmt_end(code, j):
                # 单条语句的结束位置（不含尾随空白）：花括号
                # 块、if/for/while/switch 头后语句、do-while、
                # else 链都按结构定界，不被 for 头内分号截断
                # （R9：无花括号 for 体曾把副作用截到段外）。
                while j < len(code) and code[j] in " \t\r\n":
                    j += 1
                if j >= len(code):
                    return j
                if code[j] == "{":
                    return _match_delim(code, j, "{", "}") + 1
                m = _re.match(r"(if|for|while|switch)\s*\(",
                              code[j:])
                if m:
                    open_i = code.index("(", j)
                    close_i = _match_delim(code, open_i, "(", ")")
                    end = _stmt_end(code, close_i + 1)
                    if m.group(1) == "if":
                        k = end
                        while k < len(code) and \
                                code[k] in " \t\r\n":
                            k += 1
                        if _re.match(r"else\b", code[k:]):
                            return _stmt_end(code, k + 4)
                    return end
                if _re.match(r"do\b", code[j:]):
                    end = _stmt_end(code, j + 2)
                    k = end
                    while k < len(code) and code[k] in " \t\r\n":
                        k += 1
                    if _re.match(r"while\s*\(", code[k:]):
                        open_i = code.index("(", k)
                        close_i = _match_delim(
                            code, open_i, "(", ")")
                        semi = code.find(";", close_i)
                        return semi + 1 if semi >= 0 else len(code)
                    return end
                # 普通语句：深度 0 的分号收尾（初始化器花括号
                # 内的分号不算）。
                depth, i = 0, j
                while i < len(code):
                    c = code[i]
                    if c in "([{":
                        depth += 1
                    elif c in ")]}":
                        if depth == 0:
                            return i
                        depth -= 1
                    elif c == ";" and depth == 0:
                        return i + 1
                    i += 1
                return len(code)

            def _split_args(seg):
                # seg 为括号内文本（保留字符串版），按顶层逗号切。
                args, depth, cur, i = [], 0, [], 0
                while i < len(seg):
                    c = seg[i]
                    if c in "\"'":
                        j = i + 1
                        while j < len(seg):
                            if seg[j] == "\\":
                                j += 2
                                continue
                            if seg[j] == c:
                                j += 1
                                break
                            j += 1
                        cur.append(seg[i:j])
                        i = j
                        continue
                    if c in "([{":
                        depth += 1
                    elif c in ")]}":
                        depth -= 1
                    if c == "," and depth == 0:
                        args.append("".join(cur))
                        cur = []
                    else:
                        cur.append(c)
                    i += 1
                if cur or args:
                    args.append("".join(cur))
                return [a.strip() for a in args]

            def _call_args(seg_str, seg_code, pos):
                # pos 为被调用名起点；返回实参文本列表或 None。
                m = _re.match(r"[A-Za-z_]\w*\s*\(", seg_code[pos:])
                if not m:
                    return None
                open_i = pos + m.end() - 1
                close_i = _match_delim(seg_code, open_i, "(", ")")
                return _split_args(seg_str[open_i + 1:close_i])

            def _initializer_leaves(inner):
                # 初始化器叶子全集（R12）：designated
                # （[0]=/.field=/field:）与嵌套花括号
                # （数组结构体 {{ms}}）逐层剥到叶子表达式，
                # 身份装入判定不分初始化语法拼写。
                leaves = []
                for _el in _split_args(inner):
                    _el = _el.strip()
                    while True:
                        # designated 链全集（R13）：
                        # [0].m=/[0].i.m=/.m[0]= 与
                        # [0]={.m=} 同口径，链上多一截
                        # 叶子身份不逃逸。
                        _dm = _re.match(
                            r"(?:\[[^\]]*\]|\.[A-Za-z_]\w*)+"
                            r"\s*=\s*|[A-Za-z_]\w*\s*:\s*",
                            _el)
                        if not _dm:
                            break
                        _el = _el[_dm.end():].strip()
                    if _el.startswith("{") and \
                            _match_delim(_el, 0, "{", "}") == \
                            len(_el) - 1:
                        leaves.extend(
                            _initializer_leaves(_el[1:-1]))
                    elif _el:
                        leaves.append(_el)
                return leaves

            # 共享词法片段单源（R15）：整数字面量全集
            # （hex/binary/八进制/十进制/后缀，字符字面
            # 量已在 _strip_c 剥成 0）、限定符、cast
            # 文法只定义一处，身份链/交换下标/恒等尾巴/
            # 解引用存入/目标分类共用，不再各维护一份
            # 不完整的 C 文法子集换拼写即逃逸。
            _INT_LIT = (r"(?:0[xX][0-9a-fA-F]+|0[bB][01]+|"
                        r"\d+)(?:[uUlL]+)?")
            _ZERO_LIT = r"(?:0[xX]0+|0[bB]0+|0+)(?:[uUlL]+)?"
            _ONE_LIT = (r"(?:0[xX]0*1|0[bB]0*1|0*1)"
                        r"(?:[uUlL]+)?")
            _QUAL = r"(?:const|volatile|restrict|_Atomic)"
            # 声明说明符（R16）：alignas/_Alignas 带参
            # 说明符与限定符同位进声明登记文法。
            _DQUAL = (r"(?:const|volatile|restrict|_Atomic|"
                      r"(?:_Alignas|alignas)\s*\([^()]*\))")
            _ATTR = (r"__attribute__\s*\(\("
                     r"(?:[^()]|\([^()]*\))*\)\)")
            # typedef 型名登记表（R15）：_effect_sets 按
            # 全文 typedef 声明填充，(addr)ms 这类非 *_t
            # typedef 整数 cast 查登记表剥离，不只认
            # *_t 后缀；未登记括号表达式 (ms) 不误认。
            _typedef_names = set()
            _local_alias_cache = {}
            # cast 前缀单源（R14+R15）：指针 cast 与整数
            # cast 同口径剥离——(void*)ms 与
            # (uintptr_t)ms/(unsigned long)ms/(int)fd
            # 身份经整数域一绕不洗白；后置 const/
            # volatile、enum/struct/union 裸 cast、
            # unsigned long const 这类修饰词收尾型名
            # 同认，限定符位置不换拼写逃逸。
            _CAST_PAT = (
                r"(?:\(\s*_Atomic\s*\([^()]*\)\s*\)\s*|"
                r"\(\s*(?:(?:struct|union|enum)\s+\w+\s+|"
                r"(?:" + _QUAL + r"|unsigned|signed|long|"
                r"short)\s+)*"
                r"(?:[A-Za-z_][\w\s]*\*+\s*(?:" + _QUAL +
                r")?|"
                r"(?:(?:unsigned|signed|long|short)\s+)*"
                r"(?:char|short|int|long|float|double|"
                r"bool|_Bool|void|size_t|ssize_t|"
                r"ptrdiff_t|intptr_t|uintptr_t|"
                r"u?int(?:8|16|32|64)_t|u?intmax_t|off_t|"
                r"[A-Za-z_]\w*_t)|"
                r"(?:unsigned|signed|long|short)"
                r"(?:\s+(?:unsigned|signed|long|short))*|"
                r"(?:struct|union|enum)\s+\w+)"
                r"(?:\s+" + _QUAL + r")*\s*\)\s*)")
            _CAST_RE = _re.compile(_CAST_PAT)
            _cast_pat_cache = {}
            def _typedef_cast_pat():
                # 登记 typedef 型名的 cast 形态（R15）：
                # (addr)ms/(myptr)ps 与内置型名 cast 同
                # 口径；无登记时返回永不匹配片段。登记
                # 表不变时缓存片段（R16 性能：变异表
                # 逐形态全量跑分析器，守 CTest 超时）。
                if not _typedef_names:
                    return r"(?!x)x"
                _key = tuple(sorted(_typedef_names))
                _pat = _cast_pat_cache.get(_key)
                if _pat is None:
                    _names = "|".join(
                        _re.escape(_n) for _n in sorted(
                            _typedef_names, key=len,
                            reverse=True))
                    _pat = (r"\(\s*(?:" + _QUAL +
                            r"\s+)*(?:" + _names + r")"
                            r"(?:\s+" + _QUAL +
                            r")*\s*\)\s*")
                    _cast_pat_cache.clear()
                    _cast_pat_cache[_key] = _pat
                return _pat

            def _cast_pat_full():
                # 全 cast 片段（含 typedef 登记名），供
                # 解引用存入等正则内嵌，与 _strip_cast_
                # prefix 同一文法。
                return ("(?:" + _CAST_PAT + "|" +
                        _typedef_cast_pat() + ")")

            def _strip_cast_prefix(expr):
                # 剥一层 cast 前缀（内置文法或 typedef
                # 登记名），返回剩余或 None。
                if not expr.startswith("("):
                    return None
                _cm = _CAST_RE.match(expr)
                if _cm:
                    return expr[_cm.end():].strip()
                if _typedef_names:
                    _tm = _re.match(
                        _typedef_cast_pat(), expr)
                    if _tm:
                        return expr[_tm.end():].strip()
                return None

            def _is_int_lit(text):
                # 整数字面量判定（R15）：交换下标数值位
                # 与恒等尾巴共用字面量全集，不只十进制。
                return bool(_re.fullmatch(
                    r"\(?\s*" + _INT_LIT + r"\s*\)?",
                    text.strip()))

            def _swap_load_pat():
                # 下标交换装入（R14+R15 单源）：下标认
                # 整数字面量全集/变量，容器认括号/cast/
                # 指针算术/&elem 装饰。组：1 下标、2 前
                # 装饰、3 容器、4 后装饰、5 链、6 RHS。
                # _func_ctx 与返回中转扫描共用同一文法。
                return (
                    r"(?<![\w.])((?:\(\s*)*" + _INT_LIT +
                    r"(?:\s*\))*|[A-Za-z_]\w*)\s*"
                    r"\[\s*((?:\(\s*)?(?:"
                    + _cast_pat_full() + r")?(?:&\s*)?"
                    r"(?:" + _INT_LIT + r"\s*[+\-]\s*)?)"
                    r"([A-Za-z_]\w*)"
                    r"((?:\s*\[[^\]]*\])?"
                    r"(?:\s*[+\-]\s*" + _INT_LIT + r")?"
                    r"\s*\)?\s*)\]"
                    r"((?:\s*\[[^\]]*\]"
                    r"|\s*(?:->|\.)\s*[A-Za-z_]\w*)*)"
                    r"\s*(?:<<|>>|[-+*/%&|^])?=(?!=)"
                    r"\s*((?:\(\{.*?\}\)|[^;]+));")

            def _deref_store_pat():
                # 解引用存入（R13+R14+R15 单源）：*ps=ms/
                # *(ps+1)=ms/*(void**)ps=ms 与中转 cast
                # *(void**)((char*)ps)=ms/
                # *(void**)(uintptr_t)ps=ms 同口径，括号/
                # cast 任意层（R19 去两层封顶）。
                # 组：1 基名、2 链、3 RHS。
                return (
                    r"(?<![\w])\*\s*"
                    r"(?:\(\s*(?:" + _cast_pat_full() +
                    r")?\s*\)?\s*|" + _cast_pat_full() +
                    r"\s*)*"
                    r"\(?\s*(?:&\s*)?([A-Za-z_]\w*)"
                    r"((?:\s*\[[^\]]*\]"
                    r"|\s*(?:->|\.)\s*[A-Za-z_]\w*)*)"
                    r"(?:\s*[+\-]\s*" + _INT_LIT + r")?"
                    r"\s*\)?\s*\)?\s*"
                    r"(?:<<|>>|[-+*/%&|^])?=(?!=)"
                    r"\s*((?:\(\{.*?\}\)|[^;]+));")

            def _cast_elem_pat():
                # cast/括号元素装入（R14+R15 单源）：
                # ((void**)ps)[0]=ms/(ps)[0]=ms，cast
                # 文法与全 cast 同源（含 typedef 名）。
                return (
                    r"(?<![\w])\(\s*(?:"
                    + _cast_pat_full() + r")?\(?\s*\*?\s*"
                    r"([A-Za-z_]\w*)"
                    r"(?:\s*[+\-]\s*" + _INT_LIT + r")?"
                    r"\s*\)\s*\)?\s*"
                    r"((?:\s*\[[^\]]*\]"
                    r"|\s*(?:->|\.)\s*[A-Za-z_]\w*)+)"
                    r"\s*(?:<<|>>|[-+*/%&|^])?=(?!=)"
                    r"\s*((?:\(\{.*?\}\)|[^;]+));")

            def _identity_chain(expr, _depth=0):
                # 身份链解析（R12+R14+R15）：剥 cast（指针/
                # 整数/typedef 同口径）/外层括号/一元 ~+/
                # 双重取负后认 &/* 前缀 + 基名 + 成员/下标
                # 链 + 恒等算术尾巴（+0/|0/^0/&~0/<<0/*1
                # 字面量全集与指针差 -(char*)0），下标交换
                # 0[ps]/0x0[hs].m/0[(void**)ps] 基名是容器
                # 本身。返回 (前缀, 基名, 链) 或 None。
                _e = expr.strip()
                if _depth > 256:
                    # 超界 fail-closed（R19）：回段内首个
                    # 非关键字标识符为基名，不静默放行。
                    for _idn in _re.findall(
                            r"[A-Za-z_]\w*", _e):
                        if _idn not in (
                                "void", "char", "int", "long",
                                "short", "unsigned", "signed",
                                "const", "volatile",
                                "restrict", "_Atomic",
                                "struct", "union", "enum",
                                "float", "double", "bool",
                                "_Bool") and \
                                _idn not in _typedef_names:
                            return ("", _idn, "[0]")
                    return None
                while True:
                    if _e.startswith("(") and _match_delim(
                            _e, 0, "(", ")") == len(_e) - 1:
                        _e = _e[1:-1].strip()
                        continue
                    _stripped = _strip_cast_prefix(_e)
                    if _stripped is not None:
                        _e = _stripped
                        continue
                    if _e[:1] in ("~", "+") and \
                            not _e.startswith("++"):
                        _e = _e[1:].strip()
                        continue
                    # 双重取负恒等（R15）：-(-(long)ms) 与
                    # --ms（非自减拼写带括号/空格）剥两层，
                    # 单重取负不剥（-fd 不是身份）。
                    _neg = _re.match(r"-\s*-\s*", _e)
                    if _neg:
                        _e = _e[_neg.end():].strip()
                        continue
                    if _e.startswith("-"):
                        _rest = _e[1:].strip()
                        if _rest.startswith("(") and \
                                _match_delim(
                                    _rest, 0, "(", ")") == \
                                len(_rest) - 1 and \
                                _rest[1:].strip().startswith(
                                    "-"):
                            _e = _rest[1:-1].strip()[1:] \
                                .strip()
                            continue
                    # 括号层+链（R15）：((char*)ps)[0]/
                    # (ps)[0]/(h).m/(ms+0)->x 内层身份链
                    # 与外层成员/下标链接续，组合形态不
                    # 因多一层括号逃逸。
                    if _e.startswith("("):
                        _close = _match_delim(_e, 0, "(", ")")
                        _rest = _e[_close + 1:].strip()
                        if _rest.startswith(("[", ".", "->")):
                            _inner_id = _identity_chain(
                                _e[1:_close], _depth + 1)
                            if _inner_id:
                                return (_inner_id[0],
                                        _inner_id[1],
                                        _inner_id[2] + _rest)
                    break
                _tail_cast = (r"(?:\(\s*[\w\s\*]+\s*\)"
                              r"\s*)?")
                _tail = (r"(?:\s*(?:[+\-]\s*(?:"
                         + _INT_LIT + r"|" + _tail_cast +
                         r"(?:" + _ZERO_LIT + r"|NULL))|"
                         r"[|^]\s*" + _tail_cast +
                         r"(?:" + _ZERO_LIT + r"|NULL)|"
                         r"&\s*~\s*" + _tail_cast + _ZERO_LIT +
                         r"|<<\s*" + _ZERO_LIT +
                         r"|>>\s*" + _ZERO_LIT +
                         r"|\*\s*" + _ONE_LIT +
                         r"|/\s*" + _ONE_LIT + r"))*")
                # 下标交换（R14+R15）：下标认整数字面量
                # 全集，容器认括号/cast/指针算术/&elem
                # 表达式，与正常下标位同口径。
                _m = _re.fullmatch(
                    r"(&\s*\*\s*|\*\s*&\s*|&\s*|\*\s*)?"
                    r"(?:\(\s*)*" + _INT_LIT +
                    r"(?:\s*\))*\s*"
                    r"\[\s*(?:\(\s*)?(?:"
                    + _cast_pat_full() + r")?(?:&\s*)?"
                    r"(?:" + _INT_LIT + r"\s*[+\-]\s*)?"
                    r"([A-Za-z_]\w*)"
                    r"(?:\s*\[[^\]]*\])?"
                    r"(?:\s*[+\-]\s*" + _INT_LIT + r")?"
                    r"\s*\)?\s*\]"
                    r"((?:\s*(?:->|\.)\s*\w+"
                    r"|\s*\[[^\]]*\])*)" + _tail, _e) \
                    if _re.match(r"[&*\s]*\(?\s*\d", _e) \
                    else None
                if _m:
                    return ((_m.group(1) or "").replace(
                                " ", ""),
                            _m.group(2),
                            "[0]" + (_m.group(3) or ""))
                _m = _re.fullmatch(
                    r"(&\s*\*\s*|\*\s*&\s*|&\s*|\*\s*)?"
                    r"([A-Za-z_]\w*)"
                    r"((?:\s*(?:->|\.)\s*\w+"
                    r"|\s*\[[^\]]*\])*)" + _tail, _e)
                if _m:
                    return ((_m.group(1) or "").replace(" ", ""),
                            _m.group(2), _m.group(3) or "")
                # 容器表达式身份（R16）：0[((ps))]/
                # 0[&*ps]/(ps?ps:ps)[0] 正则文法子集
                # 认不全的拼写按容器根解析单源判定，
                # 与装入侧 _container_roots 同口径。
                if "[" in _e or "?" in _e or "," in _e \
                        or "({" in _e:
                    _roots = _container_roots(_e)
                    if _roots:
                        _lead = _e.lstrip()
                        _pfx = "&" if _lead.startswith("&") \
                            and not _re.match(
                                r"&\s*\*", _lead) else \
                            "*" if _lead.startswith("*") \
                            and not _re.match(
                                r"\*\s*&", _lead) else ""
                        return (_pfx, sorted(_roots)[0],
                                "[0]" if "[" in _e else "")
                return None

            def _stmt_parts(inner):
                # 语句表达式内部切分单源（R20）：分号
                # 切段、复合语句 } 收尾即语句边界
                # （R19）、label 前缀剥离，容器根/值
                # 叶子/memcpy 中转三面共用同一文法，
                # 不再各维护一份子集。
                _parts, _d2, _cur = [], 0, []
                for _i2, _ch in enumerate(inner):
                    if _ch in "([{":
                        _d2 += 1
                    elif _ch in ")]}":
                        _d2 -= 1
                    if _ch == ";" and _d2 == 0:
                        _parts.append("".join(_cur))
                        _cur = []
                    else:
                        _cur.append(_ch)
                        if _ch == "}" and _d2 == 0:
                            _nxt = inner[_i2 + 1:].lstrip()
                            if _nxt and (
                                    _nxt[0].isalpha()
                                    or _nxt[0] in
                                    "_({") and not _re.match(
                                        r"(?:else|while)\b",
                                        _nxt):
                                _parts.append(
                                    "".join(_cur))
                                _cur = []
                _parts.append("".join(_cur))

                def _strip_labels(_x):
                    while True:
                        _lm = _re.match(
                            r"(?:[A-Za-z_]\w*|"
                            r"case\s+[^:;]+|"
                            r"default)\s*:\s*", _x)
                        if not _lm:
                            return _x
                        _x = _x[_lm.end():]
                _parts = [_strip_labels(_x.strip())
                          for _x in _parts if _x.strip()]
                return [_x for _x in _parts if _x]

            def _stmt_assignments(inner):
                # 复合段内赋值逐条提取（R20）：任意
                # 嵌套深度的赋值语句逐条切 RHS，
                # RHS 止于同层分号/逗号/复合收尾，
                # break;/default:/do-while 尾巴不进
                # RHS。整段一条正则取 RHS 时赋值后
                # 跟第二条语句即污染落空（R19 残口）。
                # 返回名字 -> [(RHS, 是否元素赋值)]，
                # 同名多赋值全保留（分支并集语义）。
                # 括号左值 (q)=/((q))=(q)[0]= 与裸名
                # 同口径（R21）：左值文法只认裸名时
                # memcpy 中转面无兜底整段逃逸，单源
                # 文法子集即全部消费面共同边界。
                # 函数指针 declarator 中转
                # void* (*fp)(void*)=ident（R24）
                # 同认：名字后 declarator 尾巴
                # )(形参表) 不挡赋值提取，语句
                # 表达式 callee 中转不因 declarator
                # 文法子集把 fp 当未知名字。
                _out = {}
                for _am in _re.finditer(
                        r"(?<![\w.])([A-Za-z_]\w*)\s*"
                        r"(?:(?:\)\s*)+(\[[^\]]*\]\s*)?"
                        r"(?:\)\s*)*|"
                        r"(\[[^\]]*\]\s*)(?:\)\s*)*)?"
                        r"(?:\)\s*\((?:[^()]|"
                        r"\([^()]*\))*\)\s*)?"
                        r"(?:<<|>>|[-+*/%&|^])?=(?!=)",
                        inner):
                    _name = _am.group(1)
                    if _name in ("case", "default",
                                 "goto", "return", "if",
                                 "else", "while", "for",
                                 "switch", "sizeof", "do"):
                        continue
                    _pd = _bd = 0
                    _i = _am.end()
                    while _i < len(inner):
                        _ch = inner[_i]
                        if _ch in "([":
                            _pd += 1
                        elif _ch in ")]":
                            if _pd == 0:
                                break
                            _pd -= 1
                        elif _ch == "{":
                            _bd += 1
                        elif _ch == "}":
                            if _bd == 0:
                                break
                            _bd -= 1
                        elif _pd == 0 and _bd == 0 and \
                                _ch in ";,":
                            break
                        _i += 1
                    _rhs = inner[_am.end():_i].strip()
                    if _rhs:
                        _out.setdefault(_name, []).append(
                            (_rhs, bool(_am.group(2) or
                                        _am.group(3))))
                return _out

            def _expand_relay(expr, assigns,
                              _seen=frozenset()):
                # 中转名代入（R20）：末表达式里的中转
                # 名按全部赋值 RHS 代入成变体集，
                # 传递代入到不动点（seen 防环），值
                # 叶子/memcpy 中转与容器根 env 同
                # 口径，不只认裸名末语句。
                for _name, _rhss in assigns.items():
                    if _name in _seen:
                        continue
                    _pat = r"(?<![\w.])" + _name + r"\b"
                    if _re.search(_pat, expr):
                        _out = []
                        for _rhs, _elem in _rhss:
                            _out += _expand_relay(
                                _re.sub(
                                    _pat,
                                    lambda _m, _r=_rhs:
                                    "(" + _r + ")",
                                    expr),
                                assigns,
                                _seen | {_name})
                        return _out
                return [expr]

            def _container_roots(expr, arrays=frozenset(),
                                 _depth=0):
                # 容器根解析单源（R16）：任意层括号/cast/
                # &* 与 *& 抵消/三元分支/逗号末操作数/
                # 赋值表达式/下标交换与正常下标/成员链/
                # 指针算术迭代剥离到根名集，不设层数
                # 上界（深度只防病理嵌套）。下标变量/
                # 三元条件/成员名不是根，不误标。装入
                # 扫描、身份链、本地目标、目标分类共用
                # 同一文法，不再各维护一份子集。
                if _depth > 256:
                    # 超界 fail-closed（R19）：回段内标识符
                    # 根集（滤关键字/typedef 型名），不回
                    # 空根集静默放行；正常深度迭代到不动点。
                    return {_idn for _idn in _re.findall(
                        r"[A-Za-z_]\w*", expr)
                        if _idn not in (
                            "void", "char", "int", "long",
                            "short", "unsigned", "signed",
                            "const", "volatile", "restrict",
                            "_Atomic", "struct", "union",
                            "enum", "float", "double",
                            "bool", "_Bool", "NULL", "true",
                            "false", "goto", "case",
                            "default", "switch", "if",
                            "else", "while", "for", "do",
                            "return", "break", "continue",
                            "sizeof")
                        and _idn not in _typedef_names}
                _e = expr.strip()
                if not _e:
                    return set()
                # 语句表达式容器（R17）：0[({ps;})]/
                # 0[({void**p=ps;p;})] 值是末语句，内部
                # 赋值中转按根映射代入，不因内部分号
                # 切段/声明中转逃逸。判定进剥离迭代
                # （R18）：cast/括号/&* 包裹的语句表达
                # 式剥掉外层后重认，不只在入口认裸形态。
                def _stmt_expr_roots(_x):
                    if not _x.startswith("({"):
                        return None
                    _close = _match_delim(_x, 0, "(", ")")
                    if _close != len(_x) - 1:
                        return None
                    _inner = _x[2:-2]
                    _parts = _stmt_parts(_inner)
                    if not _parts:
                        return set()
                    # env 按复合段内逐条赋值建（R20）：
                    # if/while/switch/do 复合体内多语句
                    # 与赋值后跟 break; 同口径，同名多
                    # 赋值根取并集（分支语义），元素
                    # 赋值不冒充容器本体中转。
                    _env = {}
                    for _name, _rhss in \
                            _stmt_assignments(
                                _inner).items():
                        for _rhs, _elem in _rhss:
                            if not _elem:
                                _env.setdefault(
                                    _name, set()).update(
                                    _container_roots(
                                        _rhs, arrays,
                                        _depth + 1))
                    _roots = _container_roots(
                        _parts[-1], arrays, _depth + 1)
                    _out, _seen = set(), set()
                    _stack = list(_roots)
                    while _stack:
                        _r = _stack.pop()
                        if _r in _env and \
                                _r not in _seen:
                            _seen.add(_r)
                            _stack.extend(_env[_r])
                        else:
                            _out.add(_r)
                    return _out
                _sr = _stmt_expr_roots(_e)
                if _sr is not None:
                    return _sr
                # 快路径（R16 性能）：普通成员/已登记
                # 数组下标根即基名，不走全文法解析。
                _fm = _re.match(
                    r"([A-Za-z_]\w*)\s*(?:->|\.)", _e)
                if _fm:
                    return {_fm.group(1)}
                _fm = _re.match(
                    r"([A-Za-z_]\w*)\s*\[", _e)
                if _fm and _fm.group(1) in arrays:
                    return {_fm.group(1)}
                while True:
                    _e = _e.strip()
                    _sr = _stmt_expr_roots(_e)
                    if _sr is not None:
                        return _sr
                    if _e.startswith("(") and _match_delim(
                            _e, 0, "(", ")") == len(_e) - 1:
                        _e = _e[1:-1].strip()
                        continue
                    _stripped = _strip_cast_prefix(_e)
                    if _stripped is not None:
                        _e = _stripped
                        continue
                    _cm = _re.match(
                        r"&\s*\*\s*|\*\s*&\s*", _e)
                    if _cm:
                        _e = _e[_cm.end():].strip()
                        continue
                    if _e[:1] in ("*", "&"):
                        _e = _e[1:].strip()
                        continue
                    break
                # 赋值表达式容器：(ps = qs)[0] 值即
                # 两侧同一指针，根取并集。
                _depth2, _eq = 0, -1
                for _i, _ch in enumerate(_e):
                    if _ch in "([{":
                        _depth2 += 1
                    elif _ch in ")]}":
                        _depth2 -= 1
                    elif _ch == "=" and _depth2 == 0 and \
                            _e[_i - 1:_i] not in (
                                "=", "!", "<", ">") and \
                            _e[_i + 1:_i + 2] != "=":
                        _eq = _i
                        break
                if _eq > 0:
                    _lhs = _e[:_eq].rstrip(
                        "+-*/%&|^<> ")
                    return _container_roots(
                        _lhs, arrays, _depth + 1) | \
                        _container_roots(
                            _e[_eq + 1:], arrays, _depth + 1)
                # 三元：分支是容器，条件不是（GNU ?:
                # 条件即值除外）。
                _depth2, _q = 0, -1
                for _i, _ch in enumerate(_e):
                    if _ch in "([{":
                        _depth2 += 1
                    elif _ch in ")]}":
                        _depth2 -= 1
                    elif _ch == "?" and _depth2 == 0:
                        _q = _i
                        break
                if _q >= 0:
                    _depth2, _nest, _colon = 0, 0, -1
                    for _i in range(_q + 1, len(_e)):
                        _ch = _e[_i]
                        if _ch in "([{":
                            _depth2 += 1
                        elif _ch in ")]}":
                            _depth2 -= 1
                        elif _depth2 == 0 and _ch == "?":
                            _nest += 1
                        elif _depth2 == 0 and _ch == ":":
                            if _nest == 0:
                                _colon = _i
                                break
                            _nest -= 1
                    if _colon >= 0:
                        _mid = _e[_q + 1:_colon].strip()
                        _roots = _container_roots(
                            _e[:_q] if not _mid else _mid,
                            arrays, _depth + 1)
                        return _roots | _container_roots(
                            _e[_colon + 1:], arrays,
                            _depth + 1)
                # 逗号：值是末操作数。
                _depth2, _last = 0, -1
                for _i, _ch in enumerate(_e):
                    if _ch in "([{":
                        _depth2 += 1
                    elif _ch in ")]}":
                        _depth2 -= 1
                    elif _ch == "," and _depth2 == 0:
                        _last = _i
                if _last >= 0:
                    return _container_roots(
                        _e[_last + 1:], arrays, _depth + 1)
                # 下标：整数字面量在前是交换位，容器在
                # 括号内；变量下标 i[ps] 容器是已登记
                # 数组时同认；其余正常下标容器在前、
                # 下标表达式不是根。
                _depth2, _br = 0, -1
                for _i, _ch in enumerate(_e):
                    if _ch == "[" and _depth2 == 0:
                        _br = _i
                        break
                    if _ch in "([{":
                        _depth2 += 1
                    elif _ch in ")]}":
                        _depth2 -= 1
                if _br > 0:
                    _prefix = _e[:_br].strip()
                    _inner = _e[_br + 1:_match_delim(
                        _e, _br, "[", "]")]
                    if _re.fullmatch(
                            r"(?:\(\s*)*[+-]?\s*" + _INT_LIT +
                            r"(?:\s*\))*", _prefix):
                        return _container_roots(
                            _inner, arrays, _depth + 1)
                    if _re.fullmatch(
                            r"[A-Za-z_]\w*", _prefix) and \
                            _prefix not in arrays:
                        _iroots = _container_roots(
                            _inner, arrays, _depth + 1)
                        if _iroots & set(arrays):
                            return _iroots
                    return _container_roots(
                        _prefix, arrays, _depth + 1)
                # 成员链：根在成员名前。
                _depth2 = 0
                for _i, _ch in enumerate(_e):
                    if _ch in "([{":
                        _depth2 += 1
                    elif _ch in ")]}":
                        _depth2 -= 1
                    elif _depth2 == 0 and (
                            _ch == "." or
                            _e.startswith("->", _i)):
                        return _container_roots(
                            _e[:_i], arrays, _depth + 1)
                # 指针算术：整数字面量一侧不是根。
                _depth2, _last = 0, -1
                for _i, _ch in enumerate(_e):
                    if _ch in "([{":
                        _depth2 += 1
                    elif _ch in ")]}":
                        _depth2 -= 1
                    elif _depth2 == 0 and _ch in "+-" \
                            and _i > 0 and not (
                                _ch == "-" and
                                _e[_i + 1:_i + 2] == ">"):
                        _last = _i
                if _last > 0:
                    # 算术链（R17）：ps+0+0/ps+0-0/
                    # ps-1+0/ps+i 容器根不因偏移拼写
                    # 逃逸。项全集里已登记数组优先，
                    # 否则首个非字面项是容器基（指针
                    # 差 fail-safe 同认左项）。
                    _terms, _d2, _cur = [], 0, []
                    for _i, _ch in enumerate(_e):
                        if _ch in "([{":
                            _d2 += 1
                        elif _ch in ")]}":
                            _d2 -= 1
                        if _d2 == 0 and _ch in "+-" \
                                and _i > 0 and not (
                                    _ch == "-" and
                                    _e[_i + 1:_i + 2] == ">"):
                            _terms.append("".join(_cur))
                            _cur = []
                        else:
                            _cur.append(_ch)
                    _terms.append("".join(_cur))
                    _cands = []
                    for _t in _terms:
                        _t = _t.strip()
                        if _t and not _re.fullmatch(
                                r"(?:\(\s*)*" + _INT_LIT +
                                r"(?:\s*\))*", _t):
                            _cands.append(_t)
                    for _t in _cands:
                        _r = _container_roots(
                            _t, arrays, _depth + 1)
                        if _r & set(arrays):
                            return _r
                    if _cands:
                        return _container_roots(
                            _cands[0], arrays, _depth + 1)
                    return set()
                if _re.fullmatch(r"[A-Za-z_]\w*", _e) \
                        and _e not in ("NULL", "true",
                                       "false"):
                    return {_e}
                return set()

            def _generic_assignments(body):
                # 通用间接装入扫描（R16）：左值以 ] 或 )
                # 收尾的赋值（下标/括号/三元/逗号容器、
                # 多层解引用 cast 存入）逐个按容器根
                # 解析判定，正则装入模式认不全的拼写
                # 不再逃逸；普通变量/成员赋值已有专
                # 用扫描，不重复扫保性能。
                _out = []
                for _m in _re.finditer(
                        r"(?<![=!<>+\-*/%&|^])"
                        r"(<<|>>|[-+*/%&|^])?=(?!=)", body):
                    _j = _m.start() - 1
                    while _j >= 0 and body[_j] in " \t":
                        _j -= 1
                    if _j < 0 or body[_j] not in "])":
                        continue
                    # 无提示门控（R17）：R16 门控字符集
                    # 不含 +/-/成员链，0[ps+0+0]/
                    # 0[hs->ps] 整段不进扫描——前置
                    # 过滤就是判定边界，过滤条件对
                    # 容器拼写不变的唯一稳妥口径是
                    # 不过滤，左值结构本身定界。
                    _lhs = _lhs_before(body, _m.start())
                    if not _lhs.strip():
                        continue
                    # 普通元素链已有专用元素扫描同口径
                    # 覆盖（R17 性能）：通用扫描只收
                    # 专用文法认不全的左值结构，跳过
                    # 条件按左值形态不对容器拼写过滤。
                    if _re.fullmatch(
                            r"[A-Za-z_]\w*"
                            r"(?:\s*\[[^\]]*\]"
                            r"|\s*(?:->|\.)\s*[A-Za-z_]\w*)+",
                            _lhs.strip()):
                        continue
                    _out.append((
                        _lhs.strip(),
                        _rhs_trim(
                            body[_m.end():_m.end() + 800]),
                        bool(_m.group(1))))
                return _out

            def _value_leaves(expr):
                # 值叶子全集（R13）：三元/GNU ?: /逗号/
                # 语句表达式/赋值表达式的运行时值叶子，
                # 身份装入判定递归进全部装入位置，不只
                # 直达 RHS。逗号只认末操作数（值语义），
                # 三元条件不是值（GNU ?: 条件即值除外）。
                _e = expr.strip()
                if not _e:
                    return []
                if _e.startswith("({"):
                    # 完整语句表达式或被分号截断的形态
                    # （元素 RHS 正则在内部分号处截断）。
                    # 末表达式中转名按复合段内逐条赋值
                    # 代入（R20），与容器根 env 同口径，
                    # 复合体内多语句不因中转洗白。
                    # 语句表达式作子表达式（callee
                    # ({ident;})(ms)/下标/成员尾巴，
                    # R24）不是整值：匹配闭合后仍有
                    # 尾巴时落回顶层逗号/三元切分，
                    # 整段作单叶子交 callee 名集/
                    # 身份链判定，不在内部分号处
                    # 截断成垃圾叶子整段逃逸。
                    _close = _match_delim(
                        _e, 0, "(", ")")
                    _pd = 0
                    for _ch in _e:
                        if _ch == "(":
                            _pd += 1
                        elif _ch == ")":
                            _pd -= 1
                            if _pd == 0:
                                break
                    if _pd == 0 and _close < len(_e) - 1:
                        pass  # 子表达式，落回下方切分
                    else:
                        _inner = _e[2:-2] if \
                            _e.endswith("})") and \
                            _close == len(_e) - 1 \
                            else _e[2:].rstrip(" })")
                        _parts = _stmt_parts(_inner)
                        if not _parts:
                            return []
                        _assigns = _stmt_assignments(
                            _inner)
                        _leaves = []
                        for _variant in _expand_relay(
                                _parts[-1], _assigns):
                            _leaves += _value_leaves(
                                _variant)
                        return _leaves
                while _e.startswith("(") and _match_delim(
                        _e, 0, "(", ")") == len(_e) - 1:
                    _e = _e[1:-1].strip()
                _stripped = _strip_cast_prefix(_e)
                if _stripped is not None:
                    return _value_leaves(_stripped)
                if _e[:1] in ("~", "+") and \
                        not _e.startswith("++"):
                    return _value_leaves(_e[1:])
                # 顶层赋值表达式的值是 RHS（链式装入）。
                _depth = 0
                for _i, _ch in enumerate(_e):
                    if _ch in "([{":
                        _depth += 1
                    elif _ch in ")]}":
                        _depth -= 1
                    elif _ch == "=" and _depth == 0 and \
                            _e[_i - 1:_i] not in \
                            ("=", "!", "<", ">", "+", "-",
                             "*", "/", "%", "&", "|", "^") \
                            and _e[_i + 1:_i + 2] != "=":
                        return _value_leaves(_e[_i + 1:])
                # 顶层逗号：值是末操作数。
                _depth, _last = 0, -1
                for _i, _ch in enumerate(_e):
                    if _ch in "([{":
                        _depth += 1
                    elif _ch in ")]}":
                        _depth -= 1
                    elif _ch == "," and _depth == 0:
                        _last = _i
                if _last >= 0:
                    return _value_leaves(_e[_last + 1:])
                # 顶层三元：分支叶子（GNU ?: 条件即值）。
                _depth, _q = 0, -1
                for _i, _ch in enumerate(_e):
                    if _ch in "([{":
                        _depth += 1
                    elif _ch in ")]}":
                        _depth -= 1
                    elif _ch == "?" and _depth == 0:
                        _q = _i
                        break
                if _q >= 0:
                    _depth, _nest, _colon = 0, 0, -1
                    for _i in range(_q + 1, len(_e)):
                        _ch = _e[_i]
                        if _ch in "([{":
                            _depth += 1
                        elif _ch in ")]}":
                            _depth -= 1
                        elif _depth == 0 and _ch == "?":
                            _nest += 1
                        elif _depth == 0 and _ch == ":":
                            if _nest == 0:
                                _colon = _i
                                break
                            _nest -= 1
                    if _colon >= 0:
                        _mid = _e[_q + 1:_colon].strip()
                        # GNU ?: 只认 ? : 相邻：字符串剥离后
                        # 分支变空白不许误认 GNU（基线
                        # d.reason = last ? "a" : "b"）。
                        _gnu = not _mid and _colon - _q <= 2
                        _leaves = _value_leaves(
                            _e[:_q] if _gnu else
                            _e[_q + 1:_colon])
                        return _leaves + _value_leaves(
                            _e[_colon + 1:])
                return [_e]

            def _rhs_trim(rhs):
                # RHS 截到语句/条件边界（R13）：条件内赋值
                # if ((ps[0] = ms)) 的 RHS 不吞后续语句。
                _depth = 0
                for _i, _ch in enumerate(rhs):
                    if _ch in "([{":
                        _depth += 1
                    elif _ch in ")]}":
                        if _depth == 0:
                            return rhs[:_i].strip()
                        _depth -= 1
                    elif _ch == ";" and _depth == 0:
                        return rhs[:_i].strip()
                return rhs.strip()

            def _balanced_expr(text, start):
                # 平衡表达式提取（R22）：从 start 扫到
                # 顶层分号/闭合符，语句表达式内部分号
                # 不截断——return ({malloc(1);x;}) 与
                # 中转初始化 r=({malloc(1);x;}) 按
                # [^;]+ 提取只剩 ({malloc(1)，值叶子
                # 判定整段落空、return 面与标量面
                # 口径不一致。提取入口与判定单源。
                _depth = 0
                for _i in range(start, len(text)):
                    _ch = text[_i]
                    if _ch in "([{":
                        _depth += 1
                    elif _ch in ")]}":
                        if _depth == 0:
                            return text[start:_i].strip()
                        _depth -= 1
                    elif _ch == ";" and _depth == 0:
                        return text[start:_i].strip()
                return text[start:].strip()

            def _balanced_rhs_groups(body, matches,
                                     rhs_group):
                # RHS 平衡提取单源（R24）：赋值正则
                # [^;]+ 在语句表达式内部分号处
                # 截断，q=({ident;})(ms) 只剩
                # ({ident 整段不进值叶子判定；
                # 元素/解引用/交换/cast/括号/复合
                # /标量七面共用平衡提取，RHS 止于
                # 顶层分号/未匹配闭合符。返回
                # (组元组 + RHS 起点,) 列表，组
                # 下标为原组号减一。
                _out = []
                for _m in matches:
                    _groups = list(_m.groups())
                    _start = _m.start(rhs_group)
                    _groups[rhs_group - 1] = \
                        _balanced_expr(body, _start)
                    _out.append(
                        tuple(_groups) + (_start,))
                return _out

            def _comma_split(code):
                # 顶层逗号语句切分（R14）：ps[0]=ms, qs[0]=ms;
                # 与 int f=0, g=fd; 的后半截被前一匹配的
                # [^;]+ RHS 整段吞掉、装入/赋值扫描漏检，
                # 与声明奇偶漏登记同族。把括号/下标/初始化
                # 器花括号外的顶层逗号换成分号（保长保位，
                # body_str 位置对齐不变），逗号表达式
                # q=(0,ms) 在括号内不切、q=0,ms 切开后
                # q 只认 0 不误标。只扫特殊字符保性能。
                if "," not in code:
                    return code
                out, stack = list(code), []
                _pd = _bd2 = _init_depth = 0
                for _m in _re.finditer(r"[()\[\]{},]", code):
                    _i, _ch = _m.start(), _m.group(0)
                    if _ch == "(":
                        _pd += 1
                    elif _ch == ")":
                        _pd -= 1
                    elif _ch == "[":
                        _bd2 += 1
                    elif _ch == "]":
                        _bd2 -= 1
                    elif _ch == "{":
                        _j = _i - 1
                        while _j >= 0 and code[_j] in " \t\r\n":
                            _j -= 1
                        _prev = code[_j] if _j >= 0 else ""
                        _is_init = _prev in "=,([?:]" or \
                            bool(_re.search(
                                r"\breturn\s*$",
                                code[max(0, _i - 16):_i]))
                        if _prev == ")":
                            _seg = code[max(0, _j - 48):_j + 1]
                            _is_init = bool(_re.search(
                                r"\(\s*(?:struct|union|enum)"
                                r"\b[^()]*\)\s*$", _seg)) or \
                                bool(_re.search(
                                    r"\(\s*[A-Za-z_]"
                                    r"[\w\s]*\*+\s*\)\s*$",
                                    _seg))
                        stack.append(_is_init)
                        if _is_init:
                            _init_depth += 1
                    elif _ch == "}":
                        if stack and stack.pop():
                            _init_depth -= 1
                    elif _ch == "," and _pd == 0 and \
                            _bd2 == 0 and _init_depth == 0:
                        out[_i] = ";"
                return "".join(out)

            def _container_leaf_alias(leaf, is_array, params,
                                      alias, globals_,
                                      alias_returning):
                # 容器叶子身份装入（R12+R13）：数组元素装
                # 成员身份、结构体裸参数/取址成员、返回
                # 别名调用结果都算；三元/逗号/语句表达式
                # 叶子与复合字面量叶子递归判定；本地结构
                # 体字段数据拷贝（d = {ms->y}）不算。
                for _leaf in _value_leaves(leaf):
                    # callee 名判定先于复合字面量
                    # 分支（R24）：语句表达式 callee
                    # ({ident;})(ms) 含 { 但不是复合
                    # 字面量，按 { 抢先判定整段漏。
                    if _call_leaf_names(
                            _leaf, alias_returning) & \
                            alias_returning:
                        return True
                    if "{" in _leaf:
                        _b = _leaf.index("{")
                        _inner = _leaf[_b + 1:_match_delim(
                            _leaf, _b, "{", "}")]
                        if any(_container_leaf_alias(
                                _el, True, params, alias,
                                globals_, alias_returning)
                               for _el in
                               _initializer_leaves(_inner)):
                            return True
                        continue
                    _id = _identity_chain(_leaf)
                    if not _id:
                        continue
                    _pre, _root, _chain = _id
                    if is_array and "->" in _chain:
                        return True
                    if _root in (params | alias | globals_) \
                            and (is_array or not _chain or
                                 _pre.startswith("&")):
                        return True
                return False

            def _memcpy_src_alias(src, params, alias,
                                  globals_, alias_returning):
                # memcpy 源身份判定单源（R14）：&身份、
                # 复合字面量源 (void*[]){ms}/&(void*){ms}/
                # &(struct H){ms} 剥到初始化叶子、语句
                # 表达式声明中转 ({ void* q=&ms; q; })
                # 按中转初始化判定，与 &ms 直达同口径；
                # 数据拷贝 memcpy(buf,path)/
                # memcpy(a,(int[]){v}) 不误杀。
                _src = src.strip()
                if _src.startswith("({"):
                    _inner = _src[2:-2] if \
                        _src.endswith("})") and \
                        _match_delim(_src, 0, "(", ")") == \
                        len(_src) - 1 else _src[2:]
                    _parts = _stmt_parts(_inner)
                    if not _parts:
                        return False
                    # 中转按复合段内逐条赋值代入（R20），
                    # 与容器根/值叶子同口径，复合体内
                    # 多语句/while-break 不逃逸。
                    _assigns = _stmt_assignments(_inner)
                    return any(
                        _memcpy_src_alias(
                            _variant, params, alias,
                            globals_, alias_returning)
                        for _variant in _expand_relay(
                            _parts[-1], _assigns))
                for _leaf in _value_leaves(_src):
                    if _call_leaf_names(
                            _leaf, alias_returning) & \
                            alias_returning:
                        return True
                    if "{" in _leaf:
                        _b = _leaf.index("{")
                        _inner = _leaf[_b + 1:_match_delim(
                            _leaf, _b, "{", "}")]
                        if any(_container_leaf_alias(
                                _el, True, params, alias,
                                globals_, alias_returning)
                               for _el in
                               _initializer_leaves(_inner)):
                            return True
                        continue
                    _sid = _identity_chain(_leaf)
                    if _sid and _sid[0].startswith("&") and \
                            ("->" in _sid[2] or
                             _sid[1] in (params | alias |
                                         globals_)):
                        return True
                return False

            def _is_primitive(name, seg_str, seg_code, pos,
                              args=None):
                if name in _PRIMITIVES:
                    return True
                if _re.fullmatch(r"exec[lv]p?e?", name) or \
                        name.startswith("posix_spawn"):
                    return True
                if name in ("fopen", "freopen"):
                    # 只认字面只读 mode；变量/拼接/"r+" 全污染。
                    if args is None:
                        args = _call_args(
                            seg_str, seg_code, pos)
                    mode_i = 1 if name == "fopen" else 2
                    return not (args and len(args) > mode_i and
                                _re.fullmatch(r'"r[bt]?"',
                                              args[mode_i]))
                if name in ("open", "openat"):
                    # 只认字面 O_RDONLY(|只读修饰)；变量 flags、
                    # O_CREAT 等写标志、表达式全污染。
                    if args is None:
                        args = _call_args(
                            seg_str, seg_code, pos)
                    flag_i = 1 if name == "open" else 2
                    if not args or len(args) <= flag_i:
                        return True
                    toks = [t.strip() for t in
                            args[flag_i].split("|")]
                    return not (toks and toks[0] == "O_RDONLY" and
                                all(t in ("O_CLOEXEC", "O_NOFOLLOW",
                                          "O_NONBLOCK")
                                    for t in toks[1:]))
                return False

            def _is_safe_external(name):
                # fopen/open 本名放行：mode/flags 已由
                # _is_primitive 先行判定，只读形态不算副作用。
                # 无前缀放行：名单外一律默认污染（R8 精确名单）。
                return (name in _SAFE_EXTERNAL or name in _KEYWORDS
                        or name in _typedef_names
                        or name in ("fopen", "freopen",
                                    "open", "openat",
                                    "_Generic",
                                    "__builtin_choose_expr",
                                    "__builtin_types_"
                                    "compatible_p"))

            def _is_capability(name):
                # 能力型名字全集（R10+R11）：登记表 + 家族
                # 形态 __atomic_*/__sync_*/cJSON_Add*，新名字
                # 不靠逐个枚举才进语义判定。
                return name in _CAPABILITY_ALLOWED or \
                    name.startswith(("__atomic_", "__sync_",
                                     "cJSON_Add"))

            def _capability_local_ok(name, args, ctx):
                # 目标语义（R11）：mutating 名字作用于本地
                # 自有目标才不算副作用；出参/流/成员目标
                # 一律污染。waitpid/join/detach 无本地豁免。
                if name in ("waitpid", "pthread_join",
                            "pthread_detach"):
                    return False
                if not args:
                    return False
                if name == "fread":
                    return _is_local_target(args[0], ctx) and \
                        len(args) > 3 and \
                        _is_local_target(args[3], ctx)
                if name == "read":
                    return _is_local_target(args[0], ctx) and \
                        len(args) > 1 and \
                        _is_local_target(args[1], ctx)
                if name in ("inet_pton",):
                    return len(args) > 2 and \
                        _is_local_target(args[2], ctx)
                if name in ("strtod", "clock_gettime"):
                    # 出参：NULL 或 &本地才算只读面。
                    _i = 1
                    return len(args) > _i and (
                        args[_i] in ("NULL", "0") or
                        _is_local_target(args[_i], ctx))
                if name == "select":
                    return all(
                        a in ("NULL", "0") or
                        _is_local_target(a, ctx)
                        for a in args[1:5]) and len(args) > 1
                if name == "FD_SET":
                    return len(args) > 1 and \
                        _is_local_target(args[1], ctx)
                # R12 出参位置：discovery/bus 系出参在
                # arg1 起，health/auto/flow_temp 出参在
                # arg0（默认分支），parse_opts 出参 arg2。
                if name in ("discovery_copy_topology",
                            "message_bus_get_all_topic_stats"):
                    return len(args) > 1 and \
                        _is_local_target(args[1], ctx)
                if name == "message_bus_get_stats":
                    return len(args) > 1 and all(
                        a in ("NULL", "0") or
                        _is_local_target(a, ctx)
                        for a in args[1:4])
                if name == "cJSON_ParseWithLengthOpts":
                    return len(args) > 2 and (
                        args[2] in ("NULL", "0") or
                        _is_local_target(args[2], ctx))
                return _is_local_target(args[0], ctx)

            def _strip_attributes(text):
                # 剥 __attribute__((...))/__declspec(...)/
                # _Alignas(...)/alignas(...)/_Atomic(...)/
                # C23 [[...]]（R11+R12+R18）：声明名提取
                # 不被说明符尾巴带偏，alignas 全局/静态
                # 本地与 attribute 同口径。
                if "__attribute__" not in text and \
                        "__declspec" not in text and \
                        "__extension__" not in text and \
                        "alignas" not in text and \
                        "_Alignas" not in text and \
                        "_Atomic" not in text and \
                        "[[" not in text:
                    return text
                text = _re.sub(r"__extension__\b", " ",
                               text)
                out, i = [], 0
                while i < len(text):
                    if text.startswith("[[", i):
                        _d, _j = 0, i
                        while _j < len(text):
                            if text[_j] == "[":
                                _d += 1
                            elif text[_j] == "]":
                                _d -= 1
                                if _d == 0:
                                    break
                            _j += 1
                        i = min(_j + 1, len(text))
                        out.append(" ")
                        continue
                    _m = _re.match(
                        r"(?:__(?:attribute__|declspec)"
                        r"|_Alignas|alignas|_Atomic)\s*\(",
                        text[i:])
                    if _m:
                        _open = i + _m.end() - 1
                        i = _match_delim(text, _open, "(", ")") + 1
                        out.append(" ")
                    else:
                        out.append(text[i])
                        i += 1
                return "".join(out)

            _normalize_cache = {}
            def _normalize_decl(text):
                _cached = _normalize_cache.get(text)
                if _cached is not None:
                    return _cached
                _result = _normalize_decl_uncached(text)
                if len(_normalize_cache) > 512:
                    _normalize_cache.clear()
                _normalize_cache[text] = _result
                return _result

            def _normalize_decl_uncached(text):
                # declarator 归一（R17+R18，保长保位）：
                # declarator 尾 attribute（GNU 与 C23
                # [[...]] 两拼写、声明头同）、括号
                # declarator、__extension__ 前缀与裸
                # 声明同口径登记/传播——void* q
                # __attribute__((unused))=ms、
                # void* q [[maybe_unused]]=ms、
                # void* (q)=ms、__extension__ void* q
                # 不因 declarator 文法子集逃逸。attr
                # 整段换空格（括号成对去除，平衡不变），
                # (name) 后接 =/;/,/[/) 时去括号
                # （表达式 (q)=/(q)[0] 同义不误伤）。
                if "__attribute__" not in text and \
                        "__declspec" not in text and \
                        "__extension__" not in text and \
                        "[[" not in text and \
                        "(" not in text:
                    return text
                # 只扫关键字出现处（R17 性能：逐字
                # 正则会让变异表全量跑撞 CTest 超时）。
                _out, _pos = [], 0
                for _m in _re.finditer(
                        r"__(?:attribute__|declspec)"
                        r"\s*\(|__extension__\b|\[\[",
                        text):
                    if _m.start() < _pos:
                        continue
                    _out.append(text[_pos:_m.start()])
                    if _m.group(0).startswith(
                            "__extension__"):
                        _end = _m.end()
                    elif _m.group(0) == "[[":
                        _d, _end = 0, _m.start()
                        while _end < len(text):
                            if text[_end] == "[":
                                _d += 1
                            elif text[_end] == "]":
                                _d -= 1
                                if _d == 0:
                                    _end += 1
                                    break
                            _end += 1
                    else:
                        _end = _match_delim(
                            text, _m.end() - 1,
                            "(", ")") + 1
                    _out.append("".join(
                        "\n" if _c == "\n" else " "
                        for _c in text[_m.start():_end]))
                    _pos = _end
                _out.append(text[_pos:])
                text = "".join(_out)
                def _paren_repl(_m):
                    _seg = _m.group(0)
                    _name = _m.group(1)
                    _at = _seg.index(_name)
                    return (" " * _at + _name +
                            " " * (len(_seg) - _at -
                                   len(_name)))
                # 任意层括号 declarator (((q))) 迭代剥
                # 到不动点（R17+R19）：每轮括号数严格
                # 减少，不设任意层数上界。
                while True:
                    _new = _re.sub(
                        r"\(\s*([A-Za-z_]\w*)\s*\)"
                        r"(?=\s*(?:=(?!=)|;|,|\[|\)))",
                        _paren_repl, text)
                    if _new == text:
                        break
                    text = _new
                return text

            # 外部 getter 返回别名（R12）：返回值是入参/
            # 环境/对象内部指针，赋值中转后写成员/下标
            # 与返回成员指针同口径，不跨界洗白。
            _ALIAS_RETURNING_EXTERNAL = {
                "getenv", "memchr", "strchr", "strrchr",
                "strstr", "strcasestr", "strpbrk",
                "cJSON_GetObjectItemCaseSensitive",
            }
            _OWNED_CALLS = {
                "open", "fopen", "malloc", "calloc",
                "cJSON_CreateArray", "cJSON_CreateObject",
                "cJSON_Parse", "cJSON_ParseWithLengthOpts",
                "cJSON_PrintUnformatted", "cJSON_Duplicate",
                "read_file", "gzip_compress",
            }

            def _match_open(code, close_i):
                # 与 _match_delim 对偶的反向平衡扫描
                # （R24）：包裹 callee 的开括号定位，
                # 只扫括号定界符保性能。
                _depth = 0
                for _m in _re.finditer(r"[()]", code[:close_i + 1][::-1]):
                    if _m.group(0) == ")":
                        _depth += 1
                    else:
                        _depth -= 1
                        if _depth == 0:
                            return close_i - _m.start()
                return None

            def _callee_leaf_names(expr, _depth=0):
                # callee 值叶子名集单源（R24）：被调用
                # 表达式本身是值叶子表达式时按
                # _value_leaves 同一文法取全部可能
                # 被调用名——逗号末操作数 (0,ident)、
                # 三元/GNU 三元分支 (1?ident:malloc)/
                # (ident?:ident)、语句表达式末语句
                # ({ident;})、赋值 (fp=ident)、
                # _Generic 关联分支、choose_expr
                # 分支、取址/解引用/cast/函数指针
                # cast 包裹与裸名同口径。混合分支
                # 名集取并集（任一分支是 known
                # helper 即进别名判定、全分支自有
                # 才算自有），未命名分支（成员/
                # 下标/未知表达式）以 None 占位，
                # 不因另一分支自有整段洗白。单源
                # 函数的文法子集就是全部消费面的
                # 共同边界（R20-R23 同病），callee
                # 位置须与值叶子文法同源。
                if _depth > 64:
                    return {None}
                _e = expr.strip()
                if not _e:
                    return {None}
                _e = _re.sub(r"^__extension__\b\s*", "", _e)
                _gm = _re.match(
                    r"(_Generic|__builtin_choose_expr)\s*\(",
                    _e)
                if _gm and _match_delim(
                        _e, _gm.end() - 1, "(", ")") == \
                        len(_e) - 1:
                    _args = _split_args(
                        _e[_gm.end():-1])
                    _names = set()
                    if _gm.group(1) == "_Generic":
                        for _a in _args[1:]:
                            _am = _re.match(
                                r"(?:default|[^:]+?)\s*:\s*"
                                r"(.+)$", _a.strip(),
                                _re.S)
                            _names |= _callee_leaf_names(
                                _am.group(1) if _am else _a,
                                _depth + 1)
                    else:
                        for _a in _args[1:3]:
                            _names |= _callee_leaf_names(
                                _a, _depth + 1)
                    return _names or {None}
                _leaves = _value_leaves(_e)
                if len(_leaves) != 1 or _leaves[0] != _e:
                    _names = set()
                    for _lf in _leaves:
                        _names |= _callee_leaf_names(
                            _lf, _depth + 1)
                    return _names or {None}
                # 单叶子剥包裹层：&* 前缀/外层括号/
                # cast/函数指针 cast，剥后重进值
                # 叶子判定（包裹内逗号/三元/语句
                # 表达式不因外层括号落空）。
                while True:
                    _e = _e.strip()
                    _e = _re.sub(
                        r"^__extension__\b\s*", "", _e)
                    if _e[:1] in ("&", "*") and \
                            not _e.startswith("&&"):
                        _e = _e[1:].strip()
                        continue
                    if _e.startswith("({"):
                        break
                    if _e.startswith("(") and \
                            _match_delim(
                                _e, 0, "(", ")") == \
                            len(_e) - 1:
                        _e = _e[1:-1].strip()
                        continue
                    _sc = _strip_cast_prefix(_e)
                    if _sc is not None and _sc:
                        _e = _sc.strip()
                        continue
                    if _e.startswith("("):
                        # 函数指针 cast 前缀
                        # (void*(*)(void*))ident 与
                        # 内置 cast 同口径剥离：括号
                        # 内是型名文法（含 * 或型名
                        # 词）且后跟表达式才剥，
                        # (0,ident) 逗号表达式不误剥
                        # （已由值叶子先行拆分）。
                        _close = _match_delim(
                            _e, 0, "(", ")")
                        _inner = _e[1:_close].strip()
                        _rest = _e[_close + 1:].strip()
                        if _rest and (
                                "*" in _inner or
                                _re.fullmatch(
                                    r"[A-Za-z_][\w\s]*",
                                    _inner) and
                                _inner.split()[0] in (
                                    "void", "char", "int",
                                    "long", "short",
                                    "unsigned", "signed",
                                    "float", "double",
                                    "bool", "_Bool",
                                    "struct", "union",
                                    "enum", "const",
                                    "volatile",
                                    "restrict") or
                                _inner in _typedef_names):
                            _e = _rest
                            continue
                    break
                _leaves = _value_leaves(_e)
                if len(_leaves) != 1 or _leaves[0] != _e:
                    _names = set()
                    for _lf in _leaves:
                        _names |= _callee_leaf_names(
                            _lf, _depth + 1)
                    return _names or {None}
                if _re.fullmatch(r"[A-Za-z_]\w*", _e):
                    return {_e}
                # callee 本身是调用表达式（链式
                # 调用 ident(ms)(x)）：按内层调用
                # 名 fail-safe，与裸调用同口径。
                _names = _call_leaf_names(_e, _depth=_depth + 1)
                return _names or {None}

            def _call_leaf_names(leaf, alias_returning=frozenset(), _depth=0):
                # 值叶子调用名集单源（R21-R25）：
                # 普通调用、declarator 归一剥掉单
                # 标识符实参括号的形态（ident(ms)
                # ->ident ms）、括号/取址/解引用
                # 包裹被调用名、callee 值叶子包裹
                # （(0,ident)(ms)/(1?ident:ident)
                # (ms)/({ident;})(ms) 及归一形态
                # (0,ident) ms）同口径识别——归一
                # 改变 token 形态后按字面调用文法
                # 对账，known helper/getter/自有
                # 调用整段不进判定。取址/cast/
                # 下标/指针算术包裹的调用叶子
                # （&((char*)ident(ms))[0]）剥包裹
                # 层后认内层调用名集，与裸调用同
                # 口径；(&malloc)(1)/(*malloc)(1)/
                # (0,malloc)(1) 按名认自有，不靠
                # 未知调用兜底误报。非调用叶子回
                # 空集，调用但 callee 未命名回
                # {None}。实参括号定位先于简单名
                # 捷径（R25）：逗号/三元 callee 左
                # 操作数是裸自有/safe 调用时
                # (malloc(1),ident)(ms)/
                # (malloc(1)?ident:ident)(ms)，
                # 叶内首个调用名不是被调用名，
                # 按首名短路整段洗白；匹配到叶子
                # 末尾的开括号才是实参段，其前
                # 整段 callee 过值叶子名集。顶层
                # 二元运算尾巴（ident(ms)+n/
                # n+ident(ms)/(malloc(1),ident)
                # (ms)+n）按操作数名集并集，任一
                # 操作数别名即别名、全自有才自有。
                if _depth > 64:
                    return {None}
                _lf = leaf.strip()
                while _lf:
                    if _lf[:1] in ("&", "*") and \
                            not _lf.startswith("&&"):
                        _lf = _lf[1:].strip()
                        continue
                    if _lf.startswith("(") and \
                            _match_delim(_lf, 0, "(", ")") \
                            == len(_lf) - 1:
                        _lf = _lf[1:-1].strip()
                        continue
                    _sc = _strip_cast_prefix(_lf)
                    if _sc is not None:
                        _lf = _sc.strip()
                        continue
                    if _lf.endswith("]"):
                        _d, _open = 0, -1
                        for _i in range(len(_lf) - 1,
                                        -1, -1):
                            if _lf[_i] == "]":
                                _d += 1
                            elif _lf[_i] == "[":
                                _d -= 1
                                if _d == 0:
                                    _open = _i
                                    break
                        if _open > 0:
                            _lf = _lf[:_open].strip()
                            continue
                    _tm = _re.search(
                        r"\s*[+\-]\s*\d+\s*$", _lf)
                    if _tm and _tm.start() > 0:
                        _lf = _lf[:_tm.start()].strip()
                        continue
                    break
                def _top_binary(text, allow_assign=False):
                    # 顶层二元运算符位置（R25）：
                    # 括号/下标/花括号外的算术/位/
                    # 比较/逻辑/赋值运算符，-> 成员
                    # 链与 ++/-- 后缀不是二元运算，
                    # 一元前缀（位置 0）不算。callee
                    # 段含顶层二元运算时末尾括号是
                    # 右操作数实参或分组尾巴，不是
                    # 整叶实参段；整叶含顶层二元
                    # 运算时按操作数名集并集判定。
                    _d = 0
                    for _i, _ch in enumerate(text):
                        if _ch in "([{":
                            _d += 1
                        elif _ch in ")]}":
                            _d -= 1
                        elif _d == 0 and _i > 0 and \
                                _ch in "+-*/%&|^<>=":
                            if text.startswith("->", _i) or \
                                    text[_i - 1:_i] == "-" \
                                    and _ch == ">":
                                continue
                            if _ch in "+-" and \
                                    text[_i + 1:_i + 2] \
                                    == _ch:
                                continue
                            if _ch in "+-" and \
                                    text[_i - 1:_i] == _ch:
                                continue
                            # 一元 +/-/&/* 贴在运算符
                            # 后（a*-b/a+&x）不是二元。
                            _prev = text[:_i].rstrip()
                            if _prev and _prev[-1] in \
                                    "+-*/%&|^<>=(,?:":
                                continue
                            # 赋值 callee (fp=ident)
                            # (ms) 的 = 是值叶子赋值，
                            # 不是二元运算尾巴。
                            if allow_assign and \
                                    _ch == "=" and \
                                    text[_i + 1:_i + 2] \
                                    != "=":
                                continue
                            return _i
                    return -1
                # 实参括号定位先行（R25）：匹配到
                # 叶子末尾的开括号即实参段，其前
                # 整段是 callee 表达式，过 callee
                # 值叶子名集判定——逗号/三元 callee
                # 左操作数裸调用 (malloc(1),ident)
                # (ms) 不被首名捷径抢先洗白。callee
                # 段以运算符收尾（ident(ms)+(1)
                # 分组尾巴）或含顶层二元运算
                # （n+ident(ms)）时末尾括号不是
                # 整叶实参段，落回二元切分。
                for _i, _ch in enumerate(_lf):
                    if _ch == "(" and _i > 0 and \
                            _match_delim(
                                _lf, _i, "(", ")") == \
                            len(_lf) - 1:
                        _callee = _lf[:_i].rstrip()
                        if _callee and \
                                _callee[-1] not in \
                                "+-*/%&|^<>=!~?:" and \
                                _top_binary(
                                    _callee,
                                    allow_assign=True) < 0:
                            return _callee_leaf_names(
                                _callee, _depth + 1)
                        break
                # 顶层二元运算按操作数名集并集
                # （R25）：指针算术/比较尾巴不因
                # 换拼写整段不进判定，左操作数
                # 自有不洗白右操作数别名。
                _bin = _top_binary(_lf)
                if _bin > 0:
                    _op_len = 2 if _lf[_bin:_bin + 2] \
                        in ("==", "!=", "<=", ">=",
                            "&&", "||", "<<", ">>",
                            "+=", "-=", "*=", "/=",
                            "%=", "&=", "|=", "^=") \
                        else 1
                    _left = _lf[:_bin].strip()
                    _right = _lf[_bin + _op_len:].strip()
                    if _left and _right:
                        return _call_leaf_names(
                            _left, alias_returning,
                            _depth + 1) | \
                            _call_leaf_names(
                                _right, alias_returning,
                                _depth + 1)
                # 简单/包裹名捷径只认整叶调用或
                # 后缀成员/下标链（R25）：其后跟
                # 逗号/三元/归一裸名时首名是左
                # 操作数调用，不是被调用名。
                _cm = _re.match(
                    r"(?:\(\s*[&*]*\s*)*([A-Za-z_]\w*)"
                    r"(?:\s*\))*\s*\(",
                    _lf)
                if _cm and _cm.group(1) not in (
                        "_Generic",
                        "__builtin_choose_expr"):
                    _close = _match_delim(
                        _lf, _cm.end() - 1, "(", ")")
                    _rest = _lf[_close + 1:].strip() \
                        if _close >= 0 else ""
                    if not _rest or _re.fullmatch(
                            r"(?:(?:->|\.)\s*"
                            r"[A-Za-z_]\w*"
                            r"|\[[^\[\]]*\]"
                            r"|\+\+|--)+", _rest):
                        return {_cm.group(1)}
                _nm = _re.fullmatch(
                    r"(?:\(\s*[&*]*\s*)*([A-Za-z_]\w*)"
                    r"(?:\s*\))*\s+([A-Za-z_]\w*)",
                    _lf)
                if _nm and (_nm.group(1) in
                            alias_returning or
                            _nm.group(1) in
                            _ALIAS_RETURNING_EXTERNAL or
                            _nm.group(1) in _OWNED_CALLS or
                            _nm.group(1) == "fdopen"):
                    return {_nm.group(1)}
                # 归一形态 callee 值叶子 + 单标识符
                # 实参：(0,ident) ms/(malloc(1),
                # ident) ms 的实参括号已被归一剥
                # 掉，只剩 callee 括号段 + 裸名。
                _nm2 = _re.fullmatch(
                    r"(.+\))\s+([A-Za-z_]\w*)",
                    _lf, _re.S)
                if _nm2:
                    return _callee_leaf_names(
                        _nm2.group(1), _depth + 1)
                return set()

            def _call_arg_list(leaf):
                # 调用实参表（R24）：裸调用/包裹
                # callee/归一单标识符实参同口径
                # 取实参，fdopen 自有 fd 判定不
                # 因 callee 包裹把 callee 括号段
                # 误认实参段。
                _lf = leaf.strip()
                for _i, _ch in enumerate(_lf):
                    if _ch == "(" and _i > 0 and \
                            _match_delim(
                                _lf, _i, "(", ")") == \
                            len(_lf) - 1:
                        return _split_args(
                            _lf[_i + 1:-1])
                _nm2 = _re.fullmatch(
                    r".+\)\s+([A-Za-z_]\w*)",
                    _lf, _re.S)
                if _nm2:
                    return [_nm2.group(1)]
                _cm = _re.match(
                    r"[A-Za-z_]\w*\s*\(", _lf)
                if _cm:
                    _open = _cm.end() - 1
                    return _split_args(_lf[
                        _open + 1:_match_delim(
                            _lf, _open, "(", ")")])
                return []

            def _wrapped_calls(seg, seg_str=None):
                # 包裹 callee 调用扫描单源（R24）：
                # )( 相邻即 callee 括号段 + 实参
                # 段，callee 过值叶子名集判定，
                # 返回 [(名集, 实参表, 起点)]。
                # safe 名按名放行不短路写目标
                # 语义（R23 残口）：(*memcpy)/
                # (&memcpy)/(memcpy)/(1?memcpy:
                # memcpy) 写 ms 与裸 memcpy 同
                # 口径进 capability 目标判定，
                # 本地目标不误报；包裹 primitive/
                # write/unknown 同理进名字判定，
                # 不因换包裹拼写整段绕过。cast
                # (size_t)(x)、控制条件相邻
                # if (x) (memcpy)(...)、函数指针
                # declarator void (*fp)(void) 与
                # 抽象 declarator (*)(void*) 不是
                # 调用，不误认；_Generic/
                # choose_expr 前缀 callee 整段
                # 进名集（关联分支不只认末操作
                # 数）。helper/dispatch/宏/memcpy
                # 身份装入四面共用同一扫描。
                if not _re.search(r"\)\s*\(", seg):
                    return []
                _out = []
                for _m in _re.finditer(r"\)\s*\(", seg):
                    _close = _m.start()
                    _arg_open = _m.end() - 1
                    _callee_open = _match_open(
                        seg, _close)
                    if _callee_open is None:
                        continue
                    _before = seg[:_callee_open].rstrip()
                    if _re.search(
                            r"\b(?:if|while|for|switch|"
                            r"sizeof)$", _before):
                        continue
                    _callee_expr = seg[
                        _callee_open:_close + 1]
                    _arg_close = _match_delim(
                        seg, _arg_open, "(", ")")
                    _args = _split_args(
                        (seg_str or seg)[
                            _arg_open + 1:_arg_close]) \
                        if _arg_close > _arg_open else []
                    # 函数指针 declarator/抽象
                    # declarator：(*fp)(型名表) 且
                    # 前文是型名上下文（void*/
                    # void/typedef/型名收尾）是
                    # 声明不是调用；实参是表达式
                    # （ms/b/8）或前文是语句位置
                    # （;/=/return）照认调用。
                    _inner = _callee_expr[1:-1].strip()
                    if _re.fullmatch(
                            r"\*+\s*(?:[A-Za-z_]\w*)?",
                            _inner):
                        def _type_like(_a):
                            _a = _a.strip()
                            if _a in ("void", "..."):
                                return True
                            if _a in _typedef_names:
                                return True
                            if _re.search(
                                    r"\(\s*\*\s*"
                                    r"[A-Za-z_]\w*\s*\)"
                                    r"\s*\(", _a):
                                return True
                            _tm2 = _re.fullmatch(
                                r"(?:(?:const|volatile|"
                                r"restrict|unsigned|"
                                r"signed|long|short|"
                                r"int|char|void|float|"
                                r"double|bool|_Bool|"
                                r"struct\s+\w+|union\s+"
                                r"\w+|enum\s+\w+|"
                                r"[A-Za-z_]\w*_t|"
                                r"[A-Z]\w*)\s+)*"
                                r"(?:const|volatile|"
                                r"restrict|unsigned|"
                                r"signed|long|short|"
                                r"int|char|void|float|"
                                r"double|bool|_Bool|"
                                r"struct\s+\w+|union\s+"
                                r"\w+|enum\s+\w+|"
                                r"[A-Za-z_]\w*_t|"
                                r"[A-Z]\w*)"
                                r"(?:\s*\*+\s*"
                                r"(?:[A-Za-z_]\w*)?)?"
                                r"(?:\s*\[[^\]]*\])?",
                                _a)
                            return bool(_tm2) and (
                                "*" in _a or
                                _a.split()[0] in (
                                    "void", "char",
                                    "int", "long",
                                    "short", "unsigned",
                                    "signed", "float",
                                    "double", "bool",
                                    "_Bool", "struct",
                                    "union", "enum",
                                    "const", "volatile",
                                    "restrict") or
                                _a.endswith("_t") or
                                _a[:1].isupper())
                        _last_m = _re.search(
                            r"([A-Za-z_]\w*)$", _before)
                        _last = _last_m.group(1) \
                            if _last_m else ""
                        if (not _args or all(
                                _type_like(_a)
                                for _a in _args if _a)) \
                                and (_before.endswith("*")
                                     or _last in (
                                         "void", "char",
                                         "int", "long",
                                         "short",
                                         "unsigned",
                                         "signed",
                                         "float",
                                         "double", "bool",
                                         "_Bool", "struct",
                                         "union", "enum",
                                         "typedef",
                                         "static",
                                         "extern") or
                                     _last in
                                     _typedef_names or
                                     _last.endswith("_t")):
                            continue
                    if _strip_cast_prefix(
                            seg[_callee_open:]) \
                            is not None:
                        continue
                    _prefix = _re.search(
                        r"\b(_Generic|"
                        r"__builtin_choose_expr)\s*$",
                        _before)
                    if _prefix:
                        _names = _callee_leaf_names(
                            _prefix.group(1) +
                            _callee_expr)
                    else:
                        _names = _callee_leaf_names(
                            _callee_expr)
                    _out.append((
                        _names, _args, _callee_open))
                return _out


            def _ext_getter_local(leaf, name, roots):
                # 外部 getter 实参只引用本地自有则结果
                # 是本地别名（R12 口径，R21 抽单源供
                # 标量赋值/return 中转叶子判定共用）；
                # getenv 环境别名恒算，不在此列。
                if name not in _ALIAS_RETURNING_EXTERNAL \
                        or name == "getenv":
                    return False
                _aids = set(_re.findall(
                    r"\b([A-Za-z_]\w*)\b", leaf))
                _aids.discard(name)
                return "->" not in leaf and not (
                    _aids & roots)

            def _sig_params(sig_params):
                # 形参面走同一 declarator 归一（R18）：
                # 形参尾/头 attribute（GNU 与 C23 两
                # 拼写）先剥再取形参名，unused 不冒充
                # 形参名、真形参不漏登记。
                params = set()
                for _p in _split_args(sig_params):
                    _p = _normalize_decl(_p)
                    _ids = _re.findall(r"[A-Za-z_]\w*", _p)
                    _ids = [i for i in _ids if i not in (
                        "const", "unsigned", "signed", "struct",
                        "enum", "volatile", "void", "static",
                        "restrict", "_Atomic", "__attribute__",
                        "__declspec", "__extension__",
                        "alignas", "_Alignas")]
                    if len(_ids) >= 2:
                        params.add(_ids[-1])
                    elif _ids and "*" in _p:
                        params.add(_ids[-1])
                return params

            _func_ctx_cache = {}

            def _func_ctx(body, body_str, sig_params, globals_,
                          alias_returning=frozenset()):
                # 函数上下文 memoize（R21 性能）：变异表
                # 294 形态各跑一遍分析器，绝大多数函数
                # 体逐字不变——结果是 (body, body_str,
                # 形参, 全局集, return-alias 集, typedef
                # 登记表) 的确定性函数，按全输入键缓存，
                # 返回集拷贝防调用方改动污染缓存。
                _key = (body, body_str, sig_params,
                        frozenset(globals_),
                        frozenset(alias_returning),
                        tuple(sorted(_typedef_names)))
                _hit = _func_ctx_cache.get(_key)
                if _hit is not None:
                    return tuple(set(_x) for _x in _hit)
                _result = _func_ctx_uncached(
                    body, body_str, sig_params, globals_,
                    alias_returning)
                if len(_func_ctx_cache) > 4096:
                    _func_ctx_cache.clear()
                _func_ctx_cache[_key] = tuple(
                    frozenset(_x) for _x in _result)
                return _result

            def _func_ctx_uncached(body, body_str, sig_params,
                                   globals_,
                                   alias_returning=frozenset()):
                # 参数/本地/别名/自有四集（R10）：本地句柄例外
                # 只认初始化来源为自有（open/fopen/malloc/
                # read_file/本地数组派生），参数/成员/全局拷贝
                # 一跳别名不洗白。sig_params 为形参文本。
                # R11：容器元素装参数/成员身份、memcpy(&标量,
                # &成员)、返回成员指针的调用结果，都是别名
                # 来源，容器一跳/跨函数一跳不洗白。
                params = _sig_params(sig_params)
                body = _normalize_decl(body)
                locals_, arrays = set(), set()
                # 声明登记（R14）：终止符只前瞻不消费——
                # 无初始化声明的分号被吃掉会让下一条声明
                # 漏登记（奇偶漏登记），别名经未登记变量
                # 装入容器即洗白；登记入口本身对账。
                # 声明头文法（R15）：存储类 register/
                # extern/auto、指针后限定符 void* const q、
                # struct/union/enum 型名本体、无空格
                # void*q 都进登记，与裸声明同口径。
                _decl_ms = list(_re.finditer(
                    r"(?:^|[;{}(\n]\s*)"
                    r"(?:static\s+|extern\s+|register\s+|"
                    r"auto\s+|_Thread_local\s+|inline\s+|"
                    r"_Atomic\s+|" + _ATTR + r"\s*|"
                    r"__declspec\s*\([^()]*\)\s*|"
                    + _DQUAL + r"\s+)*"
                    r"(?:_Atomic\s*\([^()]*\)|"
                    r"(?:struct|union|enum)\s+\w+|"
                    r"(?:(?:unsigned|signed|long|short|int|"
                    r"char|void|float|double|bool|_Bool|"
                    + _QUAL + r")\s+)*"
                    r"(?:unsigned|signed|long|short|int|"
                    r"char|void|float|double|bool|_Bool)|"
                    r"[A-Za-z_]\w*)"
                    r"(?:(?:\s+(?:" + _DQUAL + r"\s+)*)?"
                    r"\s*\*+\s*(?:" + _DQUAL + r"\s+)*\s*|"
                    r"\s+(?:" + _DQUAL + r"\s+)*)"
                    r"(?:" + _ATTR + r"\s*)?"
                    r"([A-Za-z_]\w*)\s*(\[[^\]]*\])?\s*"
                    r"(?:" + _ATTR + r"\s*)?"
                    r"(?==|;|,|\))", body))
                for _dm in _decl_ms:
                    locals_.add(_dm.group(1))
                    if _dm.group(2):
                        arrays.add(_dm.group(1))
                for _dm in _re.finditer(
                        r"\b(?:struct|union|enum)\s+"
                        r"(?:[A-Za-z_]\w*\s*)?"
                        r"(?:\{[^}]*\}\s*)?"
                        r"([A-Za-z_]\w*)\s*"
                        r"(\[[^\]]*\])?\s*(?==|;|,)",
                        body):
                    locals_.add(_dm.group(1))
                    if _dm.group(2):
                        arrays.add(_dm.group(1))
                # 多声明符逐名登记（R14）：void* ps[1], *q;
                # 第二声明符无类型重复同样是本地，漏登记
                # 与奇偶漏登记同族。只沿声明头锚定的逗号
                # 链解析（初始化器按括号平衡跳过），逗号
                # 表达式/形参表不误登记。
                for _dm in _decl_ms:
                    _pos = _dm.end()
                    while True:
                        if _pos < len(body) and \
                                body[_pos] == "=":
                            _depth, _pos = 0, _pos + 1
                            while _pos < len(body):
                                _ch = body[_pos]
                                if _ch in "([{":
                                    _depth += 1
                                elif _ch in ")]}":
                                    if _depth == 0:
                                        break
                                    _depth -= 1
                                elif _depth == 0 and \
                                        _ch in ",;":
                                    break
                                _pos += 1
                        if _pos >= len(body) or \
                                body[_pos] != ",":
                            break
                        _nm = _re.match(
                            r",\s*(?:(?:" + _DQUAL +
                            r"\s+)*\*+\s*(?:" + _DQUAL +
                            r"\s+)*)?\s*([A-Za-z_]\w*)\s*"
                            r"(\[[^\]]*\])?\s*(?==|,|;)",
                            body[_pos:])
                        if not _nm:
                            break
                        locals_.add(_nm.group(1))
                        if _nm.group(2):
                            arrays.add(_nm.group(1))
                        _pos += _nm.end()
                locals_ -= params
                # 声明登记用原文（多声明符逗号链），装入/
                # 赋值扫描用逗号切分版（R14）。
                body = _comma_split(body)
                alias, owned = set(), set(arrays)
                # 匹配列表预计算（R11 性能）：86 变异形态各跑
                # 一遍分析器，regex 扫描不随传播轮次重复。
                # 容器初始化器按花括号配平取内文（R12）：
                # 嵌套 {{ms}}/designated {[0]=...} 不被
                # 首个 } 截断，叶子判定见 _initializer_leaves。
                _container_ms = []
                for _cm0 in _re.finditer(
                        r"\b([A-Za-z_]\w*)\s*"
                        r"(\[[^\]]*\])?\s*=\s*\{", body):
                    _brace = body.index("{", _cm0.start())
                    _close = _match_delim(body, _brace,
                                          "{", "}")
                    _container_ms.append((
                        _cm0.group(1), bool(_cm0.group(2)),
                        body[_brace + 1:_close]))
                _element_ms = _balanced_rhs_groups(
                    body, _re.finditer(
                        r"\b([A-Za-z_]\w*)"
                        r"((?:\s*\[[^\]]*\]"
                        r"|\s*(?:->|\.)\s*[A-Za-z_]\w*)+)"
                        r"\s*=(?!=)\s*"
                        r"((?:\(\{.*?\}\)|[^;]+));",
                        body), 3)
                # 解引用存入与复合赋值装入（R13+R14）：
                # *ps=ms/*(ps+1)=ms/*fds=fd/*pp=ms 与
                # fds[0]+=fd/f+=fd 左值换拼写、赋值换
                # 运算符，身份装入判定同口径。R14 再认
                # 解引用 cast 存入 *(void**)ps=ms/
                # *((void**)(ps+1))=ms、下标交换装入
                # 0[ps]=ms/0[hs].m=ms、cast/括号元素
                # ((void**)ps)[0]=ms/(ps)[0]=ms/(h).m=ms。
                _deref_ms = _balanced_rhs_groups(
                    body, _re.finditer(
                        _deref_store_pat(), body), 3)
                # 性能门控：无下标交换/cast 元素形态提示
                # 不扫全函数体（变异自测 170 形态各跑
                # 一遍分析器，单次时长须守 CTest 超时）。
                _swap_hint = _re.search(
                    r"[\d\)]\s*\[\s*[A-Za-z_(&\d]", body) or \
                    any(("[" + _a + "]") in body or
                        ("[ " + _a) in body or
                        ("[\t" + _a) in body
                        for _a in arrays)
                _swap_ms = _balanced_rhs_groups(
                    body, _re.finditer(
                        _swap_load_pat(), body), 6) \
                    if _swap_hint else []
                _paren_hint = _re.search(
                    r"\)\s*(?:\[|\.|->)", body)
                _cast_elem_ms = _balanced_rhs_groups(
                    body, _re.finditer(
                        _cast_elem_pat(), body), 3) \
                    if _paren_hint else []
                _paren_elem_ms = _balanced_rhs_groups(
                    body, _re.finditer(
                        r"(?<![\w])\(\s*([A-Za-z_]\w*)"
                        r"((?:\s*\[[^\]]*\]"
                        r"|\s*(?:->|\.)\s*[A-Za-z_]\w*)*)"
                        r"\s*\)"
                        r"((?:\s*\[[^\]]*\]"
                        r"|\s*(?:->|\.)\s*[A-Za-z_]\w*)+)"
                        r"\s*(?:<<|>>|[-+*/%&|^])?=(?!=)"
                        r"\s*((?:\(\{.*?\}\)|[^;]+));",
                        body), 4) if _paren_hint else []
                _compound_ms = _balanced_rhs_groups(
                    body, _re.finditer(
                        r"\b([A-Za-z_]\w*)"
                        r"((?:\s*\[[^\]]*\]"
                        r"|\s*(?:->|\.)\s*[A-Za-z_]\w*)*)"
                        r"\s*(?:<<|>>|[-+*/%&|^])=(?!=)"
                        r"\s*((?:\(\{.*?\}\)|[^;]+));",
                        body), 3)
                # memcpy 身份装入认包裹 callee
                # （R24）：(*memcpy)(ps,&ms) 与裸
                # memcpy 同口径进身份账，capability
                # 目标判定认本地 ps 不等于身份装入
                # 可洗白。
                _memcpy_args = [
                    _call_args(body_str, body, _mm.start())
                    for _mm in _re.finditer(
                        r"\b(?:memcpy|memmove)\s*\(", body)]
                _memcpy_args += [
                    _wargs for _wnames, _wargs, _wpos
                    in _wrapped_calls(body, body_str)
                    if _wnames & {"memcpy", "memmove"}]
                _assign_ms = _balanced_rhs_groups(
                    body, _re.finditer(
                        r"\b([A-Za-z_]\w*)\s*=(?!=)"
                        r"\s*((?:\(\{.*?\}\)|[^;]+));",
                        body), 2)
                # 通用间接装入（R16）：容器表达式文法
                # （任意层括号/&*/三元/逗号容器）与多
                # 层解引用 cast 存入按容器根解析标记，
                # 与正则装入模式同口径不设层数上界。
                _generic_ms = []
                for _glhs, _grhs, _gcomp in \
                        _generic_assignments(body):
                    _groots = _container_roots(
                        _glhs, arrays) & locals_
                    if _groots:
                        _generic_ms.append((
                            _groots,
                            "[" in _glhs or
                            _glhs.lstrip().startswith("*"),
                            _grhs,
                            set(_re.findall(
                                r"[A-Za-z_]\w*", _grhs)),
                            "->" in _grhs))
                # 本地指针 points-to（R13）：pp=&q/p=ps/
                # hp=&h 后经 pp/p/hp 装入身份，被指本地
                # 容器/标量同进别名账，不一跳洗白。
                _points_to = {}
                for _am0 in _assign_ms:
                    _pid = _identity_chain(
                        _rhs_trim(_am0[1]))
                    if _pid and _pid[1] in locals_ and \
                            (_pid[0].startswith("&") or
                             _pid[1] in arrays):
                        _points_to[_am0[0]] = _pid[1]
                def _load_alias(rhs, lhs_bracket,
                                ext_local_ok=False):
                    # 装入 RHS 身份判定（R13 单源）：值叶子
                    # 递归（三元/逗号/语句表达式）、复合字
                    # 面量叶子、返回别名调用，元素/解引用/
                    # 复合赋值/memcpy 源同口径。字段数据
                    # 拷贝 d.x=ms->y 不算（无下标左值）。
                    if "->" not in rhs and not (
                            set(_re.findall(
                                r"[A-Za-z_]\w*", rhs)) &
                            (params | alias | globals_ |
                             alias_returning)):
                        return False
                    for _leaf in _value_leaves(_rhs_trim(rhs)):
                        # callee 名判定先于复合字面量
                        # 分支（R24，同容器叶子面）。
                        _lns = _call_leaf_names(
                            _leaf, alias_returning)
                        if any(
                                _ln in alias_returning
                                and not (
                                    ext_local_ok and
                                    _ext_getter_local(
                                        _leaf, _ln,
                                        params | alias |
                                        globals_))
                                for _ln in _lns):
                            return True
                        if "{" in _leaf:
                            _b = _leaf.index("{")
                            _inner = _leaf[_b + 1:_match_delim(
                                _leaf, _b, "{", "}")]
                            if any(_container_leaf_alias(
                                    _el, True, params, alias,
                                    globals_, alias_returning)
                                   for _el in
                                   _initializer_leaves(_inner)):
                                return True
                            continue
                        _id = _identity_chain(_leaf)
                        if _id and (
                                (lhs_bracket and
                                 "->" in _id[2]) or
                                (_id[1] in (params | alias |
                                            globals_) and
                                 (not _id[2] or lhs_bracket or
                                  _id[0].startswith("&")))):
                            return True
                    return False

                def _mark_alias(_name):
                    alias.add(_name)
                    owned.discard(_name)
                    _tgt = _points_to.get(_name)
                    if _tgt:
                        alias.add(_tgt)
                        owned.discard(_tgt)

                # 赋值/初始化传播：RHS 引用参数/成员/全局/别名
                # 即别名；RHS 是自有调用或只引用本地即自有。
                # 迭代到不动点（R19）：反向别名链 a1=a2;...
                # a8=ms 任意跳数不因轮次封顶逃逸；快照
                # 不变或重访（振荡）即停。
                _seen_snaps = set()
                _prev_snap = None
                while True:
                    _snap = (frozenset(alias),
                             frozenset(owned))
                    if _snap == _prev_snap or                             _snap in _seen_snaps:
                        break
                    _seen_snaps.add(_snap)
                    _prev_snap = _snap
                    # 容器别名（R11）：本地数组/结构体初始化器
                    # 或元素赋值装入参数/成员/全局身份，容器
                    # 本身即别名（close(fds[0])/a[0]->running
                    # 不再算本地自有）。数据拷贝（下标 RHS/
                    # 数值/字符串）不算身份装入。
                    for _cname, _is_arr, _inner in \
                            _container_ms:
                        if _cname not in locals_:
                            continue
                        if any(_container_leaf_alias(
                                _el, _is_arr or
                                _cname in arrays, params,
                                alias, globals_,
                                alias_returning)
                               for _el in
                               _initializer_leaves(_inner)):
                            alias.add(_cname)
                            owned.discard(_cname)
                    for _em in _element_ms:
                        # 元素赋值链全集（R12+R13）：hs[0].m=ms、
                        # a[0]=ms->ptr、h.p=ms、三元/语句表达
                        # 式 RHS、元素复合字面量 hs[0]=(struct
                        # H){ms}、条件内赋值 if((ps[0]=ms))
                        # 都算身份装入；d.x=ms->y 数据拷贝不算。
                        _ename = _em[0]
                        if _ename in locals_ and _load_alias(
                                _em[2],
                                "[" in _em[1]):
                            _mark_alias(_ename)
                    for _dm0 in _deref_ms:
                        # 解引用存入（R13+R14）：*ps=ms、
                        # *(ps+1)=ms、*fds=fd、*pp=ms、
                        # *(void**)ps=ms。
                        _dname = _dm0[0]
                        if _dname in locals_ and _load_alias(
                                _dm0[2], True):
                            _mark_alias(_dname)
                    for _swm in _swap_ms:
                        # 下标交换装入（R14）：0[ps]=ms 与
                        # ps[0]=ms 同口径。数值下标容器必
                        # 是括号内名字；变量下标只认容器
                        # 是已登记数组（a[q]=ms 的 q 是
                        # 下标不误标，i[ps]=ms 的 ps 是
                        # 数组照标）。
                        _sname = _swm[2]
                        if _sname in locals_ and (
                                _is_int_lit(_swm[0])
                                or (_sname in arrays and
                                    not _swm[1].strip()
                                    and not _swm[3]
                                    .strip())) and \
                                _load_alias(
                                    _swm[5], True):
                            _mark_alias(_sname)
                    for _cem in _cast_elem_ms:
                        # cast/括号元素装入（R14）：
                        # ((void**)ps)[0]=ms/(ps)[0]=ms。
                        _cename = _cem[0]
                        if _cename in locals_ and \
                                _load_alias(
                                    _cem[2],
                                    "[" in _cem[1]):
                            _mark_alias(_cename)
                    for _pem in _paren_elem_ms:
                        # 括号链装入（R14）：(h).m=ms/
                        # (hs[0]).m=ms 与直达链同口径，
                        # (d).x=ms->y 数据拷贝不算。
                        _pename = _pem[0]
                        if _pename in locals_ and \
                                _load_alias(
                                    _pem[3],
                                    "[" in (_pem[1] +
                                            _pem[2])):
                            _mark_alias(_pename)
                    for _groots, _gbr, _grhs, _gids, \
                            _garrow in _generic_ms:
                        if (_garrow or _gids & (
                                params | alias | globals_ |
                                alias_returning)) and \
                                _load_alias(_grhs, _gbr):
                            for _gname in _groots:
                                _mark_alias(_gname)
                    for _cm1 in _compound_ms:
                        # 复合赋值装入（R13）：fds[0]+=fd、
                        # f|=fd 与直达赋值同口径。
                        _cname1 = _cm1[0]
                        if _cname1 in locals_ and _load_alias(
                                _cm1[2],
                                "[" in _cm1[1] or
                                not _cm1[1]):
                            _mark_alias(_cname1)
                    # memcpy 身份一跳（R11+R12+R13）：&标量
                    # 目标与容器本体目标此后都是别名，
                    # free(ps[0])/close(f) 不洗白；目标剥
                    # cast/括号/指针算术按基名判定
                    # （(void*)ps、ps+0、ps+1-1、&ps[0]），
                    # 源三元叶子同口径。源须是 &身份形态，
                    # 数据拷贝 memcpy(buf,path) 不算。
                    for _ma in _memcpy_args:
                        if not _ma or len(_ma) < 2:
                            continue
                        _did = _identity_chain(_ma[0])
                        _src_ok = _memcpy_src_alias(
                            _ma[1], params, alias, globals_,
                            alias_returning)
                        if _did and _did[1] in locals_ and \
                                (_did[0].startswith("&") or
                                 _did[1] in arrays or
                                 "[" in _did[2]) and _src_ok:
                            _mark_alias(_did[1])
                    for _am in _assign_ms:
                        _name, _rhs = _am[0], _am[1]
                        _rhs_start = _am[2]
                        if _name not in locals_:
                            continue
                        _call = _re.search(
                            r"\b([A-Za-z_]\w*)\s*\(", _rhs)
                        # RHS 按值叶子分类（R21）：三元/
                        # 逗号/语句表达式任一叶子是身份
                        # 或 known return-alias 调用即
                        # 别名，全部叶子自有（owned 调用/
                        # 外部 getter 本地实参/fdopen 自有
                        # fd）才 owned——按首个调用名短路
                        # 时 q=ms?ms:malloc(1) 与
                        # q=(malloc(2),ms) 整段洗白，容器
                        # 叶子面照抓、标量面漏，同一判定
                        # 两面口径不一致。owned 先行后
                        # q=ident(ms)（归一 ident ms）同
                        # 口径，守卫不挡 known helper；
                        # 未知调用/数据 RHS 叶子不判，
                        # 落回下方守卫不误杀真实基线。
                        _need_leaf = (
                            "?" in _rhs or "," in _rhs or
                            "({" in _rhs or
                            (_call and _call.group(1) in
                             (alias_returning |
                              _OWNED_CALLS |
                              {"fdopen"})) or
                            _call_leaf_names(
                                _rhs_trim(_rhs),
                                alias_returning) &
                            (alias_returning |
                             _OWNED_CALLS | {"fdopen"}) or
                            _re.fullmatch(
                                r"\s*[A-Za-z_]\w*\s+"
                                r"[A-Za-z_]\w*\s*", _rhs))
                        if _need_leaf:
                            _leaves = _value_leaves(
                                _rhs_trim(_rhs))
                            _lnames = [
                                _call_leaf_names(
                                    _lf, alias_returning)
                                for _lf in _leaves]
                            def _fdopen_owned(_lf):
                                _a = _call_arg_list(_lf)
                                return bool(_a) and bool(
                                    _re.fullmatch(
                                        r"[A-Za-z_]\w*",
                                        _a[0].strip())) and \
                                    _a[0].strip() in owned
                            _roots = (params | alias |
                                      globals_)
                            if _leaves and any(
                                    any(
                                        (_ln in
                                         alias_returning
                                         and not
                                         _ext_getter_local(
                                             _lf, _ln,
                                             _roots))
                                        or (_ln == "fdopen"
                                            and not
                                            _fdopen_owned(
                                                _lf))
                                        for _ln in _lns)
                                    for _lf, _lns in zip(
                                        _leaves, _lnames)):
                                alias.add(_name)
                                owned.discard(_name)
                                continue
                            if _leaves and all(
                                    _lns and all(
                                        _ln in _OWNED_CALLS
                                        or _ext_getter_local(
                                            _lf, _ln, _roots)
                                        or (_ln == "fdopen"
                                            and
                                            _fdopen_owned(
                                                _lf))
                                        for _ln in _lns)
                                    for _lf, _lns in zip(
                                        _leaves, _lnames)):
                                owned.add(_name)
                                continue
                            if _leaves and _load_alias(
                                    _rhs, True,
                                    ext_local_ok=True):
                                alias.add(_name)
                                owned.discard(_name)
                                continue
                        if _call and _call.group(1) in \
                                alias_returning:
                            # 返回 identity 派生指针（R11+R12）：
                            # 调用结果是参数派生别名，*p 写/
                            # free(p) 污染。外部 getter 实参
                            # 只引用本地自有（strchr(本地数组)/
                            # cJSON_Get(本地 root)）结果是本地
                            # 别名不误杀；getenv 无实参根，
                            # 环境别名恒算。
                            _ext_local = False
                            if _call.group(1) in \
                                    _ALIAS_RETURNING_EXTERNAL \
                                    and _call.group(1) != \
                                    "getenv":
                                _a = _call_args(
                                    body_str, body,
                                    _rhs_start +
                                    _call.start()) or []
                                _aids = set(_re.findall(
                                    r"\b([A-Za-z_]\w*)\b",
                                    " ".join(_a)))
                                _ext_local = not (
                                    "->" in " ".join(_a) or
                                    _aids & (params | alias |
                                             globals_))
                            if _ext_local:
                                owned.add(_name)
                            else:
                                alias.add(_name)
                                owned.discard(_name)
                            continue
                        if _call and _call.group(1) in _OWNED_CALLS:
                            owned.add(_name)
                            pass  # 别名粘性（R11）：同名多作用域赋值不洗白
                            continue
                        if _call and _call.group(1) == "fdopen":
                            _a = _call_args(body_str, body,
                                            _rhs_start
                                            + _call.start())
                            if _a and _re.fullmatch(
                                    r"[A-Za-z_]\w*", _a[0]) and \
                                    _a[0] in owned:
                                owned.add(_name)
                                pass  # 别名粘性（R11）：同名多作用域赋值不洗白
                            else:
                                alias.add(_name)
                            continue
                        _rhs_ids = set(_re.findall(
                            r"\b([A-Za-z_]\w*)\b", _rhs))
                        if "->" in _rhs or _rhs_ids & (
                                params | alias | globals_):
                            # owned 不挡后续身份赋值
                            # （R20）：q=malloc(1); q=ms
                            # 后 q 是别名，owned/alias
                            # 并存时消费面 alias 优先
                            # （_is_local_target/
                            # _target_classify 先查
                            # alias），不因先自有洗白。
                            # 调用/数据 RHS（body=
                            # read_post_body(fd,...)/
                            # json=cJSON_Print(root)）
                            # 是自有结果/数据拷贝，owned
                            # 守卫保留，不误杀真实基线。
                            if _name not in owned or                                     _load_alias(_rhs, True):
                                alias.add(_name)
                        elif _rhs_ids & owned or \
                                _re.fullmatch(
                                    r"\s*&\s*[A-Za-z_]\w*"
                                    r"(?:\s*[+\-]\s*\w+)?\s*",
                                    _rhs) and _rhs_ids <= locals_:
                            # 裸拷贝不抢先标 owned（R19）：
                            # a1=a2;...;a8=ms 反向链里源
                            # 尚未判别名时标 owned 会挡住
                            # 后续传播；源已 owned 或
                            # &本地才算自有。
                            owned.add(_name)
                            pass  # 别名粘性（R11）：同名多作用域赋值不洗白
                return params, locals_, arrays, alias, owned

            def _is_local_target(expr, ctx):
                params, locals_, arrays, alias, owned = ctx
                _e = expr.strip()
                # 复合字面量容器（R12）：叶子装参数/成员
                # 身份即非本地，叶子只装本地自有才算本地。
                if "{" in _e:
                    _b = _e.index("{")
                    _inner = _e[_b + 1:_match_delim(
                        _e, _b, "{", "}")]
                    _leaves = [_identity_chain(_vl)
                               for _el in
                               _initializer_leaves(_inner)
                               for _vl in _value_leaves(_el)]
                    if any(_id and (_id[1] in
                                    (params | alias) or
                                    "->" in _id[2])
                           for _id in _leaves):
                        return False
                    if any(_id and _id[1] in
                           (locals_ | arrays | owned)
                           for _id in _leaves):
                        return True
                # 自有调用结果作目标（snprintf(read_file())
                # 类）算本地；未知/getter 调用结果不算。
                # 包裹 callee 自有调用（(0,malloc)(1)/
                # _Generic 分支 malloc）同口径，全
                # 分支自有才算本地（R24）。
                _cnames = _call_leaf_names(_e)
                if _cnames:
                    return _cnames <= _OWNED_CALLS
                # 下标交换/cast 元素本地目标（R14）：
                # free(0[a])/free(((void**)a)[0]) 本地
                # 数组/自有容器不误杀，别名容器不放行。
                _sm = _re.match(
                    r"(?:(?:\(\s*)*" + _INT_LIT +
                    r"(?:\s*\))*)\s*"
                    r"\[\s*(?:\(\s*)?(?:"
                    + _cast_pat_full() + r")?(?:&\s*)?"
                    r"(?:" + _INT_LIT + r"\s*[+\-]\s*)?"
                    r"([A-Za-z_]\w*)"
                    r"(?:\s*\[[^\]]*\])?"
                    r"(?:\s*[+\-]\s*" + _INT_LIT + r")?"
                    r"\s*\)?\s*\]", _e) or \
                    _re.match(
                        r"\(\s*(?:\(\s*[A-Za-z_]"
                        r"[\w\s\*]*\*\s*\)\s*)?\(?\s*"
                        r"\*?\s*([A-Za-z_]\w*)"
                        r"(?:\s*[+\-]\s*\d+)?\s*\)\s*\)?"
                        r"\s*(?:\[|\.|->)", _e)
                if _sm:
                    _sb = _sm.group(1)
                    return _sb not in params and \
                        _sb not in alias and \
                        _sb in (arrays | owned)
                if "[" in _e or "?" in _e or "&*" in _e \
                        or "*&" in _e or "({" in _e:
                    _roots = _container_roots(_e, arrays)
                    if _roots:
                        # 本地结构体成员容器（R17）：
                        # free(0[h.ps]) 的 h 是本地对象
                        # 不是数组/自有指针，成员装入
                        # 身份时 h 已进 alias 集不放行；
                        # -> 链根须自有不放宽。
                        _member_local = "." in _e and \
                            "->" not in _e
                        return all(
                            _r not in params and
                            _r not in alias and
                            (_r in (arrays | owned) or
                             (_member_local and
                              _r in locals_))
                            for _r in _roots)
                _e = _re.sub(r"^\(\s*[A-Za-z_][\w\s\*]*\)\s*",
                             "", _e)
                if _re.fullmatch(r"&[A-Za-z_]\w*", _e):
                    return _e[1:] in locals_
                _m = _re.match(r"([A-Za-z_]\w*)", _e)
                if not _m:
                    return False
                _base = _m.group(1)
                if _base in params or _base in alias:
                    return False
                if _base in arrays or _base in owned:
                    return True
                # 本地变量本身（非别名）：free(body) 的 body
                # 是本地持有者；参数/成员拷贝已进 alias 集，
                # 不在此列。
                return _base in locals_ and _e == _base

            def _target_classify(expr, ctx):
                # 左值目标分类（R11）：剥 cast/括号/解引用后
                # 按基名身份判定。返回 True=状态写（基名是
                # 参数/别名/未知且经成员/下标/解引用/算术
                # 间接），本地结构体字段/本地数组/本地自有
                # 指针不误杀；普通变量赋值不是状态写。
                params, locals_, arrays, alias, owned = ctx
                e = expr.strip()
                e = _re.sub(r"^(?:return|else|do)\b\s*", "", e)
                # 语句表达式容器左值（R17）：({a;})[0]
                # 本地数组不误杀、0[({ps;})] 别名容器
                # 照判，按容器根单源分类不落 indirect。
                if "({" in e:
                    _roots = _container_roots(e, arrays)
                    if _roots:
                        return any(
                            _r in params or _r in alias or
                            _r not in locals_
                            for _r in _roots)
                # 复合字面量结构体成员链（R12）：
                # ((struct H){ms}).p->running 叶子装参数
                # 身份即状态写，与复合字面量数组同口径；
                # 叶子只装本地自有不误杀。
                if "{" in e:
                    _b = e.index("{")
                    _inner = e[_b + 1:_match_delim(
                        e, _b, "{", "}")]
                    _leaves = [_identity_chain(_vl)
                               for _el in
                               _initializer_leaves(_inner)
                               for _vl in _value_leaves(_el)]
                    if any(_id and (_id[1] in
                                    (params | alias) or
                                    "->" in _id[2] or
                                    _id[1] not in locals_)
                           for _id in _leaves):
                        return True
                    if any(_id for _id in _leaves):
                        return False
                indirect = False
                while True:
                    e = e.strip()
                    if e.startswith("*"):
                        indirect = True
                        e = e[1:]
                        continue
                    if e.startswith("("):
                        _close = _match_delim(e, 0, "(", ")")
                        _inner = e[1:_close].strip()
                        _rest = e[_close + 1:].strip()
                        if _rest.startswith("[") and \
                                _is_int_lit(_inner):
                            # (0)[a] 是交换下标不是括号
                            # 容器，落到下方 swap 判定，
                            # 本地数组不误杀（R15）。
                            break
                        if _rest.startswith(("->", ".", "[")):
                            # (ms+0)->x / (*ms).x / ((T*)ms)[0]
                            indirect = True
                            e = _inner
                            continue
                        if not _rest:
                            e = _inner
                            continue
                        if _re.fullmatch(
                                r"(?:[A-Za-z_]\w*\s*)+"
                                r"(?:\*+\s*)?(?:"
                                + _QUAL + r"\s*)?",
                                _inner):
                            e = _rest  # cast 前缀剥掉
                            continue
                        e = _inner
                        continue
                    break
                # 下标交换左值（R14）：0[ms].running 与
                # ms[0].running 同口径，容器是括号内名字；
                # a[q] 的 q 是本地下标不误判容器（下标
                # 变量常是别名派生长度，容器判定须看
                # 容器本身是参数/别名数组/未登记）。
                _swm = _re.match(
                    r"((?:\(\s*)*" + _INT_LIT +
                    r"(?:\s*\))*|[A-Za-z_]\w*)\s*"
                    r"\[\s*(?:\(\s*)?(?:"
                    + _cast_pat_full() + r")?(?:&\s*)?"
                    r"(?:" + _INT_LIT + r"\s*[+\-]\s*)?"
                    r"([A-Za-z_]\w*)"
                    r"(?:\s*\[[^\]]*\])?"
                    r"(?:\s*[+\-]\s*" + _INT_LIT + r")?"
                    r"\s*\)?\s*\]", e)
                if _swm and (_is_int_lit(_swm.group(1))
                             or (_swm.group(1) not in arrays
                                 and _swm.group(1)
                                 not in owned and (
                                     _swm.group(2) in params
                                     or _swm.group(2)
                                     not in locals_
                                     or (_swm.group(2)
                                         in alias and
                                         _swm.group(2)
                                         in arrays)))):
                    _cb = _swm.group(2)
                    return _cb in params or _cb in alias or \
                        _cb not in locals_
                if "[" in e or "?" in e or "," in e \
                        or "&*" in e or "*&" in e \
                        or "({" in e:
                    _roots = _container_roots(e, arrays)
                    if _roots:
                        return any(
                            _r in params or _r in alias or
                            _r not in locals_
                            for _r in _roots)
                _m = _re.match(r"([A-Za-z_]\w*)", e)
                if not _m:
                    return indirect
                _base, _rest = _m.group(1), e[_m.end():].strip()
                if _rest.startswith("("):
                    # 调用结果直写（R11+R12）：*helper()=、
                    # helper()->x=、helper()[0]= 身份未知
                    # 即状态写（返回 identity/成员/getter
                    # 别名不跨界洗白），自有调用除外。
                    _close = _match_delim(_rest, 0, "(", ")")
                    _after = _rest[_close + 1:].strip()
                    return (indirect or _after.startswith(
                        ("->", ".", "["))) and \
                        _base not in _OWNED_CALLS
                if _rest.startswith(("->", ".", "[")):
                    indirect = True
                if not indirect:
                    return False
                return _base in params or _base in alias or \
                    _base not in locals_

            def _lhs_before(seg, pos):
                # 赋值/后缀 ++ 的左值文本：向左平衡括号/
                # 下标扫描，停在语句/逗号/三元边界。
                _depth, _i = 0, pos
                while _i > 0:
                    _c = seg[_i - 1]
                    if _c in ")]}":
                        _depth += 1
                    elif _c in "([{":
                        # 复合字面量花括号整段进左值（R12）；
                        # 语句块 { 在深度 0 处仍是边界。
                        if _depth == 0:
                            break
                        _depth -= 1
                    elif _depth == 0 and _c not in (
                            " \t\r\n") and not (
                            _c.isalnum() or _c in "_.*&+-<>"):
                        break
                    _i -= 1
                return seg[_i:pos]

            def _state_write_hit(seg, ctx):
                # 成员/解引用/下标赋值与 ++/--（R10+R11）：
                # cast/下标成员/指针算术/解引用括号换拼写
                # 仍是状态写，目标分类见 _target_classify。
                for _m in _re.finditer(
                        r"(?<![=!<>+\-*/%&|^])"
                        r"(?:<<|>>|[-+*/%&|^])?=(?!=)", seg):
                    if _target_classify(
                            _lhs_before(seg, _m.start()), ctx):
                        return True
                for _m in _re.finditer(r"\+\+|--", seg):
                    # 后缀：左值在前；前缀：目标在后。普通
                    # 变量 ++ 不是状态写（全局另有引用判定）。
                    if _target_classify(
                            _lhs_before(seg, _m.start()), ctx):
                        return True
                    _after = seg[_m.end():_m.end() + 160]
                    _am = _re.match(
                        r"\s*((?:\(\s*\*\s*[A-Za-z_]\w*\s*\)"
                        r"|\(\s*[A-Za-z_][\w\s\*]*\)\s*"
                        r"|\*\s*)?[A-Za-z_]\w*"
                        r"(?:\s*(?:->|\.)\s*[A-Za-z_]\w*"
                        r"|\s*\[[^\]]*\])*)", _after)
                    if _am and _target_classify(_am.group(1), ctx):
                        return True
                    # 前缀 ++ 调用/复合字面量链（R12）：
                    # ++nt_h(ms)->counter、++((struct H)
                    # {ms}).p->counter 按平衡扫描取目标。
                    _tgt, _depth = [], 0
                    for _ch in _after.strip():
                        if _ch in "([{":
                            _depth += 1
                        elif _ch in ")]}":
                            if _depth == 0:
                                break
                            _depth -= 1
                        elif _depth == 0 and _ch in ";,":
                            break
                        _tgt.append(_ch)
                    if _tgt and _target_classify(
                            "".join(_tgt), ctx):
                        return True
                return False

            def _indirect_call_hit(seg):
                # 间接调用全形态（R10+R11+R24）：
                # 被调用表达式未命名（成员/下标/
                # 解引用成员链/未知分支）即副作用，
                # (ms->handler)() 不逃逸。包裹
                # callee 名集可静态判定
                # （(*malloc)(1)/(*memcpy)(a,b)/
                # (0,ident)(ms)）时不按 indirect
                # 一刀污染，交名字判定面按
                # capability/write/primitive/未知
                # 语义判定——safe 名写目标不短路、
                # 本地目标不误报（R23 残口）；
                # 未知包裹名由包裹扫描在调用方
                # 按未知名字污染，declarator/cast
                # 已在包裹扫描内排除。
                for _wnames, _wargs, _wpos in \
                        _wrapped_calls(seg):
                    if not _wnames or None in _wnames:
                        return True
                return bool(_re.search(
                    r"\b[A-Za-z_]\w*(?:\s*(?:->|\.)\s*"
                    r"[A-Za-z_]\w*|\s*\[[^\]]*\])+\s*\("
                    r"|(?:->|\.)\s*[A-Za-z_]\w*"
                    r"(?:\s*\[[^\]]*\])?\s*\)+\s*\("
                    r"|\]\s*\)+\s*\(",
                    seg))

            def _effect_sets(text):
                code = _strip_c(text, False)
                code_str = _strip_c(text, True)
                # typedef 型名登记（R15）：全文 typedef
                # 声明逐名登记（含函数指针/数组/多声明
                # 符），cast 文法查登记表剥 (addr)ms。
                _typedef_names.clear()
                for _tm in _re.finditer(
                        r"\btypedef\b([^;{}]*"
                        r"(?:\{[^}]*\}[^;{}]*)?);", code):
                    _tseg = _normalize_decl(_re.sub(
                        r"\{[^}]*\}", " ", _tm.group(1)))
                    for _tpart in _tseg.split(","):
                        _fnptr = _re.search(
                            r"\(\s*\*\s*([A-Za-z_]\w*)"
                            r"\s*\)", _tpart)
                        if _fnptr:
                            _typedef_names.add(
                                _fnptr.group(1))
                            continue
                        _tids = [
                            _i for _i in _re.findall(
                                r"[A-Za-z_]\w*", _tpart)
                            if _i not in (
                                "struct", "union", "enum",
                                "const", "volatile",
                                "restrict", "_Atomic",
                                "unsigned",
                                "signed", "long", "short",
                                "int", "char", "void",
                                "float", "double", "bool",
                                "_Bool", "static", "extern",
                                "register", "auto",
                                "typedef", "sizeof")]
                        if _tids:
                            _typedef_names.add(_tids[-1])
                problems = []
                funcs = {}
                for m in _re.finditer(
                        r"(?m)^(?:(?:static|inline)\s+|"
                        r"\[\[(?:[^\]]|\](?!\]))*\]\]\s*|"
                        r"__(?:attribute__|declspec)\s*"
                        r"\((?:[^()]|\([^()]*\))*\)\s*)*"
                        r"[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*"
                        r"\((?:[^;{}]*)\)"
                        r"(?:\s*(?:\[\[(?:[^\]]|\](?!\]))*\]\]|"
                        r"__(?:attribute__|declspec)\s*"
                        r"\((?:[^()]|\([^()]*\))*\)))*"
                        r"\s*\{", code):
                    if any(a <= m.start() < b
                           for a, b in funcs.values()):
                        continue  # 函数体内匹配不是新函数定义
                    close_i = _match_delim(code, m.end() - 1,
                                           "{", "}")
                    funcs[m.group(1)] = (m.start(), close_i + 1)
                if "dispatch_request" not in funcs:
                    return set(), set(), set(), set(), \
                        ["dispatch_request 未找到"]
                # 文件作用域变量全集（R9 全局表）：引用全局
                # 状态的函数默认污染（敏感路由表除外），
                # write(g_log_fd)/fprintf(g_fp)/全局计数器
                # 不再按名当只读。初始化器引用先记账，污染
                # 传播后判定污染 callable（见下）。
                _masked = list(code)
                for _a, _b in funcs.values():
                    for _i in range(_a, _b):
                        if _masked[_i] != "\n":
                            _masked[_i] = " "
                _masked = _re.sub(
                    r"(?m)^#[^\n]*",
                    lambda m: " " * len(m.group(0)),
                    "".join(_masked))
                _globals, _global_inits = set(), {}
                # 按花括号深度切文件作用域语句：结构体字段
                # 不是全局变量，敏感表/全局表初始化器整段
                # 是一条语句。
                _stmts, _depth, _cur = [], 0, []
                for _ch in _masked:
                    _cur.append(_ch)
                    if _ch == "{":
                        _depth += 1
                    elif _ch == "}":
                        _depth -= 1
                    elif _ch == ";" and _depth == 0:
                        _stmts.append("".join(_cur))
                        _cur = []
                for _chunk in _stmts:
                    # attribute 剥离（R11）：static int g
                    # __attribute__((used)); 名字照常登记。
                    _decl = _normalize_decl(
                        _strip_attributes(_chunk)).strip() \
                        .rstrip(";").strip()
                    if not _decl or _decl.startswith("typedef") \
                            or (_re.search(r"\btypedef\b", _decl)
                                and "=" not in _decl):
                        continue
                    # struct/enum/union 定义本身跳过，但
                    # struct tbl g_tbl[] = {...} 是全局表，
                    # 须登记（R10 全局声明全集）。
                    if _re.match(r"(struct|enum|union)\b", _decl) \
                            and "{" in _decl and "=" not in _decl:
                        _after = _decl[_decl.rindex("}") + 1:].strip()
                        if not _after:
                            continue  # 纯类型定义
                    elif _re.match(r"(struct|enum|union)\b",
                                   _decl) and "=" not in _decl \
                            and _re.fullmatch(
                                r"(struct|enum|union)\s+\w+\s*\{.*\}",
                                _decl, _re.S):
                        continue
                    # 函数原型跳过：无初始化、括号在等号前；
                    # 函数指针声明 void (*g_h)(void) = f 有
                    # 初始化，不在此列。
                    _eq = _decl.find("=")
                    _paren = _decl.find("(")
                    if _eq < 0 and _paren >= 0 and \
                            not _re.search(
                                r"\(\s*\*\s*[A-Za-z_]\w*\s*\)",
                                _decl):
                        continue
                    # 多声明符逐名登记（R10）：顶层逗号切分，
                    # 首个含类型，其余是声明符本体；小写
                    # typedef 类型/void 函数指针/struct 类型
                    # 表都不再靠类型白名单放行。
                    _parts, _d, _cur2 = [], 0, []
                    for _ch in _decl:
                        if _ch in "([{":
                            _d += 1
                        elif _ch in ")]}":
                            _d -= 1
                        if _ch == "," and _d == 0:
                            _parts.append("".join(_cur2))
                            _cur2 = []
                        else:
                            _cur2.append(_ch)
                    _parts.append("".join(_cur2))
                    for _part in _parts:
                        _lhs, _, _rhs = _part.partition("=")
                        _lhs = _lhs.strip()
                        _dm = _re.search(
                            r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)",
                            _lhs)
                        if _dm:
                            _gname = _dm.group(1)
                        else:
                            _lhs2 = _re.sub(
                                r"\{.*\}", " ", _lhs,
                                flags=_re.S)
                            _nm = _re.search(
                                r"([A-Za-z_]\w*)\s*"
                                r"(?:\[[^\]]*\])?\s*$", _lhs2)
                            if not _nm:
                                continue
                            _gname = _nm.group(1)
                            if _gname in (
                                    "struct", "enum", "union",
                                    "typedef", "static", "const",
                                    "extern", "volatile",
                                    "unsigned", "signed", "void",
                                    "int", "char", "long",
                                    "short", "float", "double",
                                    "bool"):
                                continue
                            # 首声明符须至少有类型+名字两词
                            # （或 struct {...} name 形态），
                            # 宏残段单词不登记。
                            if _part is _parts[0] and \
                                    len(_re.findall(
                                        r"[A-Za-z_]\w*",
                                        _lhs2)) < 2:
                                continue
                        _globals.add(_gname)
                        if _rhs:
                            _global_inits[_gname] = _re.findall(
                                r"\b([A-Za-z_]\w*)\b", _rhs)
                _globals.discard("kSensitiveRoutes")
                # 返回 identity 派生指针（R11+R12）：helper
                # 返回参数本身/成员值/&p[0]/p+1/&*ms/(ms)/
                # 本地中转/三元分支/全局地址，调用结果即
                # 别名来源（_func_ctx 赋值传播消费，直写链
                # 由 _target_classify 调用结果判定兜底）；
                # 返回自有调用/本地自有/算术长度不算
                # （sse_flatten 返回长度不误伤）。本地中转
                # 别名按赋值/容器/元素/memcpy 装入传播，
                # 与 _func_ctx 同口径，传递闭包迭代。
                _alias_returning = set(
                    _ALIAS_RETURNING_EXTERNAL)
                _ret_cache = {}
                for _fn, (_a, _b) in funcs.items():
                    _bd = code[_a:_b]
                    _ret_cache[_fn] = (
                        _bd,
                        _sig_params(_bd[
                            _bd.index("(") + 1:
                            _match_delim(_bd, _bd.index("("),
                                         "(", ")")]),
                        # return 提取入口认无空格拼写
                        # （R23）：return(x)/return+x/
                        # return&ms->topo/return({..})
                        # 与带空格同口径，提取正则的
                        # 空白门控曾让整段不进
                        # return-alias 判定；void
                        # return; 空表达式下方过滤。
                        [_balanced_expr(_bd, m.end())
                         for m in _re.finditer(
                             r"\breturn(?![\w])\s*", _bd)
                         if _balanced_expr(_bd, m.end())],
                        None)
                def _local_alias_scan(_fn):
                    # return 中转别名集 memoize（R21
                    # 性能）：与 _func_ctx 同口径按全
                    # 输入键缓存（函数体/形参/全局集/
                    # return-alias 集/typedef 登记表），
                    # 变异表逐形态不重算未变函数。
                    _bd0, _params0, _rets0, _raw0 = \
                        _ret_cache[_fn]
                    _key = (_bd0, frozenset(_params0),
                            frozenset(_globals),
                            frozenset(_alias_returning),
                            tuple(sorted(_typedef_names)))
                    _hit = _local_alias_cache.get(_key)
                    if _hit is not None:
                        return set(_hit)
                    _result = _local_alias_scan_uncached(_fn)
                    if len(_local_alias_cache) > 4096:
                        _local_alias_cache.clear()
                    _local_alias_cache[_key] = frozenset(
                        _result)
                    return _result

                def _local_alias_scan_uncached(_fn):
                    # 本地中转别名集（缓存原始匹配，传播
                    # 随 _alias_returning 迭代重算集合逻辑）。
                    _bd, _params, _rets, _raw = \
                        _ret_cache[_fn]
                    if _raw is None:
                        _bd = _comma_split(
                            _normalize_decl(_bd))
                        _containers = []
                        for _cm0 in _re.finditer(
                                r"\b([A-Za-z_]\w*)\s*"
                                r"(\[[^\]]*\])?\s*=\s*\{",
                                _bd):
                            _brace = _bd.index(
                                "{", _cm0.start())
                            _containers.append((
                                _cm0.group(1),
                                bool(_cm0.group(2)),
                                _bd[_brace + 1:
                                    _match_delim(
                                        _bd, _brace,
                                        "{", "}")]))
                        _elems = [(m.group(1), m.group(2),
                                   _balanced_expr(
                                       _bd, m.start(3)))
                                  for m in _re.finditer(
                                      r"\b([A-Za-z_]\w*)"
                                      r"((?:\s*\[[^\]]*\]"
                                      r"|\s*(?:->|\.)\s*"
                                      r"[A-Za-z_]\w*)+)"
                                      r"\s*(?:<<|>>|"
                                      r"[-+*/%&|^])?=(?!=)"
                                      r"\s*([^;]+);", _bd)]
                        # 返回中转装入同口径（R14）：下标
                        # 交换/解引用 cast/cast 元素装入
                        # 后 return 元素不洗白。
                        if _re.search(
                                r"[\d\)]\s*\["
                                r"\s*[A-Za-z_(&\d]", _bd):
                            _elems += [
                                (m.group(3), "[0]",
                                 _balanced_expr(
                                     _bd, m.start(6)))
                                for m in _re.finditer(
                                    _swap_load_pat(), _bd)
                                if _is_int_lit(m.group(1))]
                        _elems += [(m.group(1), "[0]",
                                    _balanced_expr(
                                        _bd, m.start(3)))
                                   for m in _re.finditer(
                                       _deref_store_pat(),
                                       _bd)]
                        if _re.search(
                                r"\)\s*(?:\[|\.|->)",
                                _bd):
                            _elems += [
                                (m.group(1), m.group(2),
                                 _balanced_expr(
                                     _bd, m.start(3)))
                                for m in _re.finditer(
                                    _cast_elem_pat(), _bd)]
                        _elems += [
                            (_gname,
                             "[0]" if "[" in _glhs or
                             _glhs.lstrip().startswith("*")
                             else "",
                             _grhs)
                            for _glhs, _grhs, _gcomp in
                            _generic_assignments(_bd)
                            for _gname in
                            _container_roots(_glhs)]
                        _raw = (
                            _containers,
                            _elems,
                            [(m.group(1),
                              _balanced_expr(
                                  _bd, m.start(2)))
                             for m in _re.finditer(
                                 r"\b([A-Za-z_]\w*)\s*"
                                 r"=(?!=)\s*([^;]+);", _bd)],
                            [_call_args(_bd, _bd, m.start())
                             for m in _re.finditer(
                                 r"\b(?:memcpy|memmove)"
                                 r"\s*\(", _bd)] +
                            [_wargs for _wnames, _wargs,
                             _wpos in _wrapped_calls(
                                 _bd, _bd)
                             if _wnames &
                             {"memcpy", "memmove"}])
                        _ret_cache[_fn] = (_bd, _params,
                                           _rets, _raw)
                    _alias = set()
                    while True:
                        _alias_before = len(_alias)
                        for _cname, _is_arr, _inner in \
                                _raw[0]:
                            if _cname in _params or \
                                    _cname in _globals:
                                continue
                            if any(_container_leaf_alias(
                                    _el, _is_arr, _params,
                                    _alias, _globals,
                                    _alias_returning)
                                   for _el in
                                   _initializer_leaves(
                                       _inner)):
                                _alias.add(_cname)
                        for _ename, _chain, _erhs in _raw[1]:
                            if _ename in _params or \
                                    _ename in _globals:
                                continue
                            for _leaf in _value_leaves(
                                    _rhs_trim(_erhs)):
                                _id = _identity_chain(_leaf)
                                if _call_leaf_names(
                                        _leaf,
                                        _alias_returning) & \
                                        _alias_returning or \
                                        ("{" in _leaf and
                                         _container_leaf_alias(
                                            _leaf,
                                            "[" in _chain,
                                            _params, _alias,
                                            _globals,
                                            _alias_returning)) or \
                                        (_id and (
                                            ("[" in _chain and
                                             "->" in _id[2]) or
                                            (_id[1] in (
                                                _params |
                                                _alias |
                                                _globals) and
                                             (not _id[2] or
                                              "[" in _chain or
                                              _id[0].startswith(
                                                  "&"))))):
                                    _alias.add(_ename)
                                    break
                        for _ma in _raw[3]:
                            if not _ma or len(_ma) < 2:
                                continue
                            _did = _identity_chain(_ma[0])
                            if _did and _memcpy_src_alias(
                                    _ma[1], _params, _alias,
                                    _globals,
                                    _alias_returning):
                                _alias.add(_did[1])
                        for _name, _rhs in _raw[2]:
                            if _name in _params or \
                                    _name in _globals:
                                continue
                            _call = _re.search(
                                r"\b([A-Za-z_]\w*)\s*\(",
                                _rhs)
                            # return 中转标量赋值按值叶子
                            # 分类（R21，与 _func_ctx 同
                            # 口径）：r=1?x:malloc(1)/
                            # r=(malloc(1),x) 后 return r
                            # 不因首个 owned 调用洗白，
                            # r=ident(x) 归一形态同认；
                            # 全叶子自有才不进别名集。
                            _need_leaf = (
                                "?" in _rhs or
                                "," in _rhs or
                                "({" in _rhs or
                                (_call and
                                 _call.group(1) in
                                 (_alias_returning |
                                  _OWNED_CALLS)) or
                                _call_leaf_names(
                                    _rhs_trim(_rhs),
                                    _alias_returning) &
                                (_alias_returning |
                                 _OWNED_CALLS) or
                                _re.fullmatch(
                                    r"\s*[A-Za-z_]\w*\s+"
                                    r"[A-Za-z_]\w*\s*",
                                    _rhs))
                            if _need_leaf:
                                _leaves = _value_leaves(
                                    _rhs_trim(_rhs))
                                _lnames = [
                                    _call_leaf_names(
                                        _lf,
                                        _alias_returning)
                                    for _lf in _leaves]
                                _roots = (_params |
                                          _alias |
                                          _globals)
                                def _leaf_id_alias(_lf):
                                    _id = _identity_chain(
                                        _lf)
                                    return bool(_id) and (
                                        "->" in _id[2] or
                                        _id[1] in _roots)
                                if _leaves and any(
                                        any(
                                            _ln in
                                            _alias_returning
                                            and not
                                            _ext_getter_local(
                                                _lf, _ln,
                                                _roots)
                                            for _ln in _lns)
                                        or
                                        _leaf_id_alias(_lf)
                                        for _lf, _lns in zip(
                                            _leaves,
                                            _lnames)):
                                    _alias.add(_name)
                                    continue
                                if _leaves and all(
                                        _lns and all(
                                            _ln in
                                            _OWNED_CALLS or
                                            _ext_getter_local(
                                                _lf, _ln,
                                                _roots)
                                            for _ln in _lns)
                                        for _lf, _lns in zip(
                                            _leaves,
                                            _lnames)):
                                    continue
                            if _call and _call.group(1) in \
                                    _OWNED_CALLS:
                                continue
                            if (_call and _call.group(1) in
                                    _alias_returning and not (
                                        _call.group(1) in
                                        _ALIAS_RETURNING_EXTERNAL
                                        and _call.group(1) !=
                                        "getenv" and
                                        "->" not in _rhs and not
                                        set(_re.findall(
                                            r"\b([A-Za-z_]"
                                            r"\w*)\b", _rhs)) & (
                                            _params | _alias |
                                            _globals))) or \
                                    "->" in _rhs or set(
                                        _re.findall(
                                            r"\b([A-Za-z_]"
                                            r"\w*)\b", _rhs)) & (
                                        _params | _alias |
                                        _globals):
                                _alias.add(_name)
                        if len(_alias) == _alias_before:
                            break
                    return _alias
                def _return_identity(_expr, _params,
                                     _local_alias):
                    # return 面值叶子与标量/容器面单源
                    # （R22）：过 _value_leaves 认三元/
                    # GNU ?:（条件即值）/逗号末操作数/
                    # 语句表达式中转代入，任一叶子是
                    # known return-alias 调用或身份链
                    # 根为参数/全局/本地中转别名即别名；
                    # 未知根成员链 fail-safe 同认。旧
                    # 实现自写三元切分漏 GNU 条件与
                    # 语句表达式，换落点整段不进判定。
                    for _leaf in _value_leaves(_expr):
                        if _call_leaf_names(
                                _leaf,
                                _alias_returning) & \
                                _alias_returning:
                            return True
                        _id = _identity_chain(_leaf)
                        if _id and (_id[1] in (
                                _params | _globals |
                                _local_alias) or
                                "->" in _id[2]):
                            return True
                    return False
                while True:
                    _changed = False
                    for _fn in funcs:
                        if _fn in _alias_returning:
                            continue
                        _bd, _params, _rets, _ = \
                            _ret_cache[_fn]
                        if not _rets:
                            continue
                        _local_alias = None
                        for _expr in _rets:
                            # 本地中转扫描只在返回根不是
                            # 参数/全局时才需要（性能）。
                            _id0 = _identity_chain(_expr)
                            if not (_id0 and (
                                    _id0[1] in (
                                        _params |
                                        _globals) or
                                    "->" in _id0[2])):
                                # 直达参数/全局身份外都可能
                                # 经本地中转（return r 与
                                # return ({r;}) 同口径，
                                # R22），扫描 memoize。
                                if _local_alias is None:
                                    _local_alias = \
                                        _local_alias_scan(_fn)
                            if _return_identity(
                                    _expr, _params,
                                    _local_alias or set()):
                                _alias_returning.add(_fn)
                                _changed = True
                                break
                    if not _changed:
                        break
                # 宏体（R11）：#define 宏体同口径扫副作用，
                # 对象式宏把语句藏进宏体、引用点只剩裸名
                # 不再逃逸。续行先拼合，注释已剥。
                _macros = {}
                _joined = _re.sub(r"\\\n", " ", code_str)
                for _dm in _re.finditer(
                        r"(?m)^\s*#\s*define\s+"
                        r"([A-Za-z_]\w*)(?:\([^)]*\))?"
                        r"\s+(.*)$", _joined):
                    _macros[_dm.group(1)] = _dm.group(2)
                # 调用边 + 回调引用边 + 原语/未登记污染。
                edges, tainted, _ctxs = {}, set(), {}
                for fname, (a, b) in funcs.items():
                    body, body_str = code[a:b], code_str[a:b]
                    _sig = body[body.index("(") + 1:
                                _match_delim(body, body.index("("),
                                             "(", ")")]
                    _ctx = _func_ctx(body, body_str, _sig,
                                     _globals,
                                     _alias_returning)
                    _ctxs[fname] = _ctx
                    es = set()
                    for cm in _re.finditer(r"\b([A-Za-z_]\w*)\s*\(",
                                           body):
                        cname = cm.group(1)
                        if cname == fname:
                            continue
                        if cname in funcs:
                            es.add(cname)
                        elif cname in _WRITE_ALLOWED and \
                                fname not in _WRITE_ALLOWED[cname]:
                            # 写面原语只许登记函数内出现（R9）；
                            # 例外只认初始化来源自有的本地
                            # fd/FILE（R10 别名来源）：
                            # int f = ms->listen_fd; close(f)
                            # 的 f 是别名，不算自有句柄。
                            _args = _call_args(
                                body_str, body, cm.start())
                            _tgt = _args[0] if _args else ""
                            _local_fd = cname in (
                                "write", "fprintf", "fputs",
                                "fflush", "fclose", "close") and \
                                _is_local_target(_tgt, _ctx)
                            _local_mem = cname == "memset" and \
                                _is_local_target(_tgt, _ctx)
                            if not (_local_fd or _local_mem):
                                tainted.add(fname)
                        elif _is_capability(cname) and \
                                fname not in \
                                _CAPABILITY_ALLOWED.get(cname, ()):
                            # 能力型名字（R10+R11）：目标非本地
                            # 自有即污染，目标位置按名字语义
                            # （fread 流/inet_pton 出参/strtod
                            # endptr/atomic 指针/cJSON_Add
                            # 对象）；waitpid/join/detach 无豁免。
                            _args = _call_args(
                                body_str, body, cm.start())
                            if not _capability_local_ok(
                                    cname, _args or [], _ctx):
                                tainted.add(fname)
                        elif _is_primitive(cname, body_str, body,
                                           cm.start()):
                            tainted.add(fname)
                        elif not _is_safe_external(cname):
                            tainted.add(fname)
                    # 包裹 callee 调用（R24）：名集逐名
                    # 按裸调用同一判定——safe 名写目标
                    # （(*memcpy)(ms,b,8)）进 capability
                    # 目标判定不按名短路，本地目标不
                    # 误报；包裹 write/primitive/未知
                    # 名同口径，未命名分支由 indirect
                    # 面污染。
                    for _wnames, _wargs, _wpos in \
                            _wrapped_calls(body, body_str):
                        for cname in _wnames:
                            if cname is None or \
                                    cname == fname:
                                continue
                            if cname in funcs:
                                es.add(cname)
                            elif cname in _WRITE_ALLOWED \
                                    and fname not in \
                                    _WRITE_ALLOWED[cname]:
                                _tgt = _wargs[0] \
                                    if _wargs else ""
                                _local_fd = cname in (
                                    "write", "fprintf",
                                    "fputs", "fflush",
                                    "fclose", "close") \
                                    and _is_local_target(
                                        _tgt, _ctx)
                                _local_mem = \
                                    cname == "memset" and \
                                    _is_local_target(
                                        _tgt, _ctx)
                                if not (_local_fd or
                                        _local_mem):
                                    tainted.add(fname)
                            elif _is_capability(cname) \
                                    and fname not in \
                                    _CAPABILITY_ALLOWED.get(
                                        cname, ()):
                                if not \
                                        _capability_local_ok(
                                            cname, _wargs,
                                            _ctx):
                                    tainted.add(fname)
                            elif _is_primitive(
                                    cname, body_str, body,
                                    _wpos, _wargs):
                                tainted.add(fname)
                            elif not _is_safe_external(
                                    cname):
                                tainted.add(fname)
                    # 状态直写（R10）：成员/解引用/下标赋值
                    # 不经调用也是副作用，新 helper 写
                    # ms->running 即污染；现存写面逐名登记。
                    if fname != "dispatch_request" and \
                            fname not in _STATE_WRITE_ALLOWED and \
                            _state_write_hit(body, _ctx):
                        tainted.add(fname)
                    # 静态本地状态（R10）：函数内 static 变量
                    # 是跨调用状态，引用即污染（static const
                    # 只读表除外）。
                    for _sm in _re.finditer(
                            r"\bstatic\s+(?!const\b)"
                            r"[A-Za-z_][\w\s\*]*?\b"
                            r"([A-Za-z_]\w*)\s*"
                            r"(?:\[[^\]]*\])?\s*(?:=|;)",
                            _strip_attributes(body)):
                        if fname != "dispatch_request":
                            tainted.add(fname)
                    # 间接调用全形态（R10）：下标/成员/解引用
                    # 被调用表达式默认副作用。
                    if fname != "dispatch_request" and \
                            _indirect_call_hit(body):
                        tainted.add(fname)
                    # 回调边：引用本文件函数名即建边（传参、
                    # 取址、存表），不要求是调用形态。
                    for rm in _re.finditer(r"\b([A-Za-z_]\w*)\b",
                                           body):
                        rname = rm.group(1)
                        if rname in funcs and rname != fname:
                            es.add(rname)
                        elif rname in _globals:
                            # 引用全局状态默认污染（R9）。
                            tainted.add(fname)
                    edges[fname] = es
                changed = True
                while changed:
                    changed = False
                    for fname, es in edges.items():
                        if fname == "dispatch_request" or \
                                fname in tainted:
                            continue
                        if es & tainted:
                            tainted.add(fname)
                            changed = True
                # 宏体副作用判定（R11）：宏体含状态写/原语/
                # 写面/能力型/未登记调用/全局或污染函数引用
                # 即污染宏，helper 引用即污染、dispatch 段
                # 引用即副作用。与 helper 污染迭代到不动点。
                _empty_ctx = (set(), set(), set(), set(), set())
                _macro_code = {k: _strip_c(v, False)
                               for k, v in _macros.items()}
                _effectful_macros = set()
                while True:
                    _new_macro = False
                    for _mname, _mbody in _macros.items():
                        if _mname in _effectful_macros:
                            continue
                        _mcode = _macro_code[_mname]
                        _hit = _state_write_hit(
                            _mcode, _empty_ctx) or \
                            _indirect_call_hit(_mcode)
                        if not _hit:
                            for _cm in _re.finditer(
                                    r"\b([A-Za-z_]\w*)\s*\(",
                                    _mcode):
                                _cn = _cm.group(1)
                                if _cn in tainted or \
                                        _cn in _WRITE_ALLOWED or \
                                        _is_capability(_cn) or \
                                        _is_primitive(
                                            _cn, _mbody, _mcode,
                                            _cm.start()) or (
                                            _cn not in funcs
                                            and not
                                            _is_safe_external(_cn)):
                                    _hit = True
                                    break
                        if not _hit:
                            # 包裹 callee 宏体（R24）：
                            # (*memcpy)(...)/包裹未知/
                            # primitive 与裸调用同口径，
                            # safe 名不按名短路。
                            for _wnames, _wargs, _wpos \
                                    in _wrapped_calls(
                                        _mcode, _mbody):
                                if any(
                                        _cn is None or
                                        _cn in tainted or
                                        _cn in
                                        _WRITE_ALLOWED or
                                        _is_capability(_cn)
                                        or _is_primitive(
                                            _cn, _mbody,
                                            _mcode, _wpos,
                                            _wargs) or (
                                            _cn not in funcs
                                            and not
                                            _is_safe_external(
                                                _cn))
                                        for _cn in _wnames):
                                    _hit = True
                                    break
                        if not _hit and set(_re.findall(
                                r"[A-Za-z_]\w*", _mcode)) & (
                                _globals | _effectful_macros):
                            _hit = True
                        if _hit:
                            _effectful_macros.add(_mname)
                            _new_macro = True
                    _new_taint = False
                    for _fn, (_a, _b) in funcs.items():
                        if _fn == "dispatch_request" or \
                                _fn in tainted:
                            continue
                        if set(_re.findall(
                                r"[A-Za-z_]\w*",
                                code[_a:_b])) & _effectful_macros:
                            tainted.add(_fn)
                            _new_taint = True
                    _changed = True
                    while _changed:
                        _changed = False
                        for _fn, _es in edges.items():
                            if _fn == "dispatch_request" or \
                                    _fn in tainted:
                                continue
                            if _es & tainted:
                                tainted.add(_fn)
                                _changed = True
                                _new_taint = True
                    if not _new_macro and not _new_taint:
                        break
                # 全局表污染 callable（R9）：初始化器引用
                # 污染函数或未知小写标识（未知 callable）的
                # 全局名，dispatch 引用即副作用。
                tainted_globals = set()
                for _gname, _rhs_ids in _global_inits.items():
                    if any(i in tainted or (
                            i not in funcs
                            and i not in _SAFE_EXTERNAL
                            and i not in _KEYWORDS
                            and not i.isupper()
                            and i not in ("true", "false", "NULL"))
                           for i in _rhs_ids):
                        tainted_globals.add(_gname)
                da, db = funcs["dispatch_request"]
                dbody, dbody_str = code[da:db], code_str[da:db]
                # POST 块定界（分支头落在块内即 POST 路由）。
                post_span = None
                pm = _re.search(
                    r'if\s*\(\s*strcmp\(method,\s*"POST"\)\s*==\s*0\s*\)\s*\{',
                    dbody_str)
                if pm:
                    brace = dbody_str.index("{", pm.start())
                    post_span = (pm.start(), _match_delim(
                        dbody, brace, "{", "}") + 1)
                else:
                    problems.append("POST 块未找到")
                # bool 变量中转：name = ...strcmp(path,"...")...;
                bool_paths, bool_spans = {}, []
                for bm in _re.finditer(
                        r"\b(?:bool\s+)?([A-Za-z_]\w*)\s*=\s*([^;]*);",
                        dbody_str):
                    ps = _re.findall(
                        r'strcmp\(path,\s*"([^"]+)"\)', bm.group(2))
                    ps += _re.findall(
                        r'strcmp\("([^"]+)",\s*path\)', bm.group(2))
                    if ps:
                        bool_paths.setdefault(
                            bm.group(1), set()).update(ps)
                        bool_spans.append((bm.start(), bm.end()))
                # 分支头：if 条件含 path 字面比较或 bool 中转变量。
                branches = []
                for im in _re.finditer(r"\bif\s*\(", dbody):
                    open_i = dbody.index("(", im.start())
                    close_i = _match_delim(dbody, open_i, "(", ")")
                    cond_str = dbody_str[open_i:close_i + 1]
                    paths = set(_re.findall(
                        r'strcmp\(path,\s*"([^"]+)"\)', cond_str))
                    paths |= set(_re.findall(
                        r'strcmp\("([^"]+)",\s*path\)', cond_str))
                    if not paths:
                        for var, ps in bool_paths.items():
                            if _re.search(r"\b" + var + r"\b",
                                          dbody[open_i:close_i + 1]):
                                paths |= ps
                    if not paths:
                        continue
                    # body 定界：花括号配平或单语句；else 体
                    # 不归本分支（归否定面）。
                    j = close_i + 1
                    while j < len(dbody) and dbody[j] in " \t\r\n":
                        j += 1
                    body_end = _stmt_end(dbody, j)
                    # else 体（非 else-if）单独定界：其副作用
                    # 对所有非本路径执行，无分支归属，见下。
                    else_span = None
                    k = body_end
                    while k < len(dbody) and dbody[k] in " \t\r\n":
                        k += 1
                    if dbody.startswith("else", k) and not \
                            _re.match(r"else\s+if\b", dbody[k:]):
                        e = k + 4
                        while e < len(dbody) and \
                                dbody[e] in " \t\r\n":
                            e += 1
                        else_span = (e, _stmt_end(dbody, e))
                    branches.append({
                        "head": (im.start(), close_i + 1),
                        "body": (j, body_end),
                        "else": else_span,
                        "paths": paths,
                        "post": bool(post_span and
                                     post_span[0] <= im.start()
                                     < post_span[1]),
                    })
                # 分支全集：dispatch 内每个 path 字面比较必须
                # 有归属（分支头条件 / bool 中转赋值 / 同路径
                # 分支体内复查），否则是吞段或表驱动绕过。
                for _pat in (r'strcmp\(path,\s*"([^"]+)"\)',
                             r'strcmp\("([^"]+)",\s*path\)'):
                    for lm in _re.finditer(_pat, dbody_str):
                        p = lm.group(1)
                        if any(s <= lm.start() < e
                               for s, e in bool_spans):
                            continue
                        owner = [br for br in branches
                                 if br["head"][0] <= lm.start()
                                 < br["head"][1]]
                        if owner:
                            continue
                        inner = [br for br in branches
                                 if br["body"][0] <= lm.start()
                                 < br["body"][1]
                                 and p in br["paths"]]
                        if not inner:
                            problems.append(
                                f"path 比较无分支归属: {p}")
                # path 比较全集（R9）：只认 strcmp(path,字面)
                # 双向 canonical 形态；静态前缀 strncmp 三处
                # 逐字登记、strchr(path,'?') 剥 query 一处。
                # strncmp/strcasecmp/strncasecmp/memcmp 等换
                # 拼写、别名变量比较、非字面比较一律 problems，
                # 整条路由不再隐形。
                _aliases = set(_re.findall(
                    r"\b([A-Za-z_]\w*)\s*=\s*"
                    r"(?:\([^)]*\)\s*)?path\s*"
                    r"(?:\+\s*\d+)?\s*;", dbody_str))
                _static_prefix = {
                    ("strncmp", '"/js/"', "4"),
                    ("strncmp", '"/css/"', "5"),
                    ("strncmp", '"/tools/"', "7"),
                }
                _cmp_spans = []
                for cm in _re.finditer(
                        r"\b(strcmp|strncmp|strcasecmp|"
                        r"strncasecmp|memcmp|bcmp|strstr|"
                        r"strcasestr|strchr|strrchr|strpbrk|"
                        r"strspn|strcspn)\s*\(", dbody):
                    _args = _call_args(dbody_str, dbody,
                                       cm.start())
                    if not _args:
                        continue
                    _pathish = [a for a in _args
                                if a == "path" or a in _aliases
                                or _re.fullmatch(
                                    r"path\s*\+.*", a)
                                or _re.fullmatch(
                                    r"&\s*path\b.*", a)]
                    if not _pathish:
                        continue
                    _open = dbody.index("(", cm.start())
                    _span = (cm.start(), _match_delim(
                        dbody, _open, "(", ")") + 1)
                    _lit = [a for a in _args
                            if _re.fullmatch(r'"[^"]*"', a)]
                    if cm.group(1) == "strcmp" and \
                            _pathish == ["path"] and len(_lit) == 1 \
                            and len(_args) == 2:
                        _cmp_spans.append(_span)
                    elif (cm.group(1),
                          _args[1] if len(_args) > 1 else "",
                          _args[2] if len(_args) > 2 else "") \
                            in _static_prefix and \
                            _args[0] == "path":
                        _cmp_spans.append(_span)
                    elif cm.group(1) == "strchr" and \
                            _args == ["path", "'?'"]:
                        _cmp_spans.append(_span)
                    else:
                        problems.append(
                            "dispatch 非 canonical path 比较: "
                            + cm.group(1))
                # dispatch 内每个 /api/ 字面必须是上面
                # canonical 比较的实参（表驱动/helper 传参
                # 形态在此现形）。
                for lm in _re.finditer(r'"(/api/[^"]*)"',
                                       dbody_str):
                    if not any(s <= lm.start() < e
                               for s, e in _cmp_spans):
                        problems.append(
                            "dispatch /api/ 字面非 strcmp 实参: "
                            + lm.group(1))
                # path[i] 字符比较只许 path[0] 判空与
                # path[plen] 写 NUL、声明 path[512]；goto/
                # switch 在 dispatch 一律非 canonical。
                for lm in _re.finditer(
                        r"\bpath\s*\[\s*([^\]]*)\]", dbody):
                    _idx = lm.group(1).strip()
                    if _idx in ("0", "plen"):
                        continue
                    if _idx == "512" and dbody[
                            max(0, lm.start() - 5):
                            lm.start()].endswith("char "):
                        continue
                    problems.append(
                        f"dispatch 非 canonical path 下标: {_idx}")
                if _re.search(r"\*\s*\(\s*path\s*\+", dbody):
                    problems.append("dispatch *(path+N) 比较")
                if _re.search(r"\bgoto\b", dbody):
                    problems.append("dispatch 出现 goto")
                if _re.search(r"\bswitch\s*\(", dbody):
                    problems.append("dispatch 出现 switch")
                # dispatch 外的 /api/ 字面：只许敏感表与 guard
                # 已知两处，表驱动 handler 在此现形。
                for lm in _re.finditer(r'"(/api/[^"]*)"', code_str):
                    if da <= lm.start() < db:
                        continue
                    seg = code_str[max(0, lm.start() - 40):
                                   lm.end() + 40]
                    if "ROUTE_" in seg or \
                            lm.group(1) in ("/api/",
                                            "/api/health/live"):
                        continue
                    problems.append(
                        f"dispatch 外 /api/ 字面: {lm.group(1)}")
                # dispatch 本地数组名（memset/memcpy 目标
                # 语义判定用，R9）。
                _local_arrays = set(_re.findall(
                    r"(?m)(?:^|[;{]\s*)(?:static\s+)?[A-Za-z_]"
                    r"[\w\s\*]*?\b([A-Za-z_]\w*)\s*"
                    r"\[[^\]]*\]\s*(?:=|;)", dbody))
                _dctx = _ctxs["dispatch_request"]
                def _seg_effect_name(s0, e0):
                    seg, seg_str = dbody[s0:e0], dbody_str[s0:e0]
                    # 间接调用全形态（R10）：下标/成员/解引用
                    # 被调用表达式默认副作用。
                    if _indirect_call_hit(seg):
                        return "indirect-call"
                    # 状态直写（R10）：分支内 ms->running=false
                    # 不经调用也是副作用；本地结构体/数组写
                    # 不误杀。
                    if _state_write_hit(seg, _dctx):
                        return "state-write"
                    if _re.search(
                            r"\bstatic\s+(?!const\b)"
                            r"[A-Za-z_][\w\s\*]*?\b"
                            r"[A-Za-z_]\w*\s*"
                            r"(?:\[[^\]]*\])?\s*(?:=|;)",
                            _strip_attributes(seg)):
                        return "static-local"
                    for cm in _re.finditer(
                            r"\b([A-Za-z_]\w*)\s*\(", seg):
                        cname = cm.group(1)
                        if cname in tainted_globals:
                            return cname
                        if cname in _WRITE_ALLOWED or \
                                _is_capability(cname):
                            # dispatch 段内写面/能力型语义
                            # （R9+R10）：write/fprintf 等一律
                            # 副作用；close 只认 close(fd)；
                            # free/memcpy/snprintf/read/fdopen/
                            # unlock 等只认本地自有目标，
                            # waitpid/join/detach 无豁免——
                            # free(ms)/snprintf(ms->path)/
                            # read(ms->listen_fd) 即副作用。
                            if cname in ("write", "fprintf",
                                         "printf", "fputs",
                                         "fflush", "fclose",
                                         "pthread_cond_signal"):
                                return cname
                            _args = _call_args(
                                seg_str, seg, cm.start())
                            _tgt = _args[0] if _args else ""
                            if cname == "close":
                                if _tgt != "fd":
                                    return cname
                                continue
                            if _capability_local_ok(
                                    cname, _args or [], _dctx):
                                continue
                            return cname
                        if cname in tainted or _is_primitive(
                                cname, seg_str, seg,
                                cm.start()) or (
                                cname not in funcs
                                and not _is_safe_external(cname)):
                            return cname
                    # 包裹 callee 调用（R24）：dispatch
                    # 段内 (*memcpy)(ms,b,8) 与裸
                    # memcpy 同口径进写目标判定，
                    # safe 名不按名短路、本地目标
                    # 不误报；包裹 write/primitive/
                    # 未知/污染名同判定。
                    for _wnames, _wargs, _wpos in \
                            _wrapped_calls(seg, seg_str):
                        for cname in _wnames:
                            if cname is None:
                                return "indirect-call"
                            if cname in tainted_globals:
                                return cname
                            if cname in _WRITE_ALLOWED \
                                    or _is_capability(
                                        cname):
                                if cname in (
                                        "write", "fprintf",
                                        "printf", "fputs",
                                        "fflush", "fclose",
                                        "pthread_cond_"
                                        "signal"):
                                    return cname
                                _tgt = _wargs[0] \
                                    if _wargs else ""
                                if cname == "close":
                                    if _tgt != "fd":
                                        return cname
                                    continue
                                if _capability_local_ok(
                                        cname, _wargs,
                                        _dctx):
                                    continue
                                return cname
                            if cname in tainted or \
                                    _is_primitive(
                                        cname, seg_str,
                                        seg, _wpos,
                                        _wargs) or (
                                        cname not in funcs
                                        and not
                                        _is_safe_external(
                                            cname)):
                                return cname
                    # 回调边：引用污染函数/污染全局名/污染宏
                    # （R11 对象式宏引用点）即副作用。
                    for rm in _re.finditer(
                            r"\b([A-Za-z_]\w*)\b", seg):
                        if rm.group(1) in tainted or \
                                rm.group(1) in tainted_globals or \
                                rm.group(1) in _globals or \
                                rm.group(1) in _effectful_macros:
                            return rm.group(1)
                    return None
                def _seg_effect(s0, e0):
                    return _seg_effect_name(s0, e0) is not None
                post_effect, get_effect = set(), set()
                post_paths, get_paths = set(), set()
                for br in branches:
                    a, b = br["body"]
                    # 嵌套归属：扣掉严格嵌套的路径分支整段
                    # （头+body），其副作用只归内层。
                    cuts = sorted(
                        (o["head"][0], o["body"][1])
                        for o in branches
                        if o is not br and a <= o["head"][0]
                        and o["body"][1] <= b)
                    segs, cur = [], a
                    for cs, ce in cuts:
                        if cur < cs:
                            segs.append((cur, cs))
                        cur = max(cur, ce)
                    if cur < b:
                        segs.append((cur, b))
                    # 条件内副作用（如 && run_tool()）归本分支。
                    effect = _seg_effect(*br["head"]) or any(
                        _seg_effect(s, e) for s, e in segs)
                    if br["else"] and _seg_effect(*br["else"]):
                        problems.append(
                            "else 体副作用无分支归属: "
                            + ",".join(sorted(br["paths"])))
                    if br["post"]:
                        post_paths |= br["paths"]
                        if effect:
                            post_effect |= br["paths"]
                    else:
                        get_paths |= br["paths"]
                        if effect:
                            get_effect |= br["paths"]
                # 无归属段扫描（R9）：dispatch 扣分支头/
                # body/else/bool 赋值后，剩余段（序言、公共
                # 尾巴、else-if 非路径体、goto 标签段、静态
                # 前缀分支体）同口径扫副作用——无条件调用/
                # 预分发钩子不再静默。现存剩余段只有解析、
                # guard、响应与静态文件面，逐名安全。
                _owned = sorted(
                    [(br["head"][0], br["body"][1])
                     for br in branches]
                    + [br["else"] for br in branches if br["else"]]
                    + list(bool_spans))
                _scan_from = dbody.index("{") + 1
                _scan_to = len(dbody) - 1
                _rest, _cur = [], _scan_from
                for _cs, _ce in _owned:
                    if _cur < _cs:
                        _rest.append((_cur, min(_cs, _scan_to)))
                    _cur = max(_cur, _ce)
                if _cur < _scan_to:
                    _rest.append((_cur, _scan_to))
                for _rs, _re_ in _rest:
                    _hit_name = _seg_effect_name(_rs, _re_)
                    if _hit_name:
                        problems.append(
                            "dispatch 无归属段副作用: "
                            + _hit_name)
                # bool 中转赋值 RHS 副作用归其路径。
                for bm in _re.finditer(
                        r"\b(?:bool\s+)?([A-Za-z_]\w*)\s*=\s*([^;]*);",
                        dbody_str):
                    ps = set(_re.findall(
                        r'strcmp\(path,\s*"([^"]+)"\)',
                        bm.group(2)))
                    ps |= set(_re.findall(
                        r'strcmp\("([^"]+)",\s*path\)',
                        bm.group(2)))
                    if not ps:
                        continue
                    if _seg_effect(bm.start(), bm.end()):
                        if post_span and post_span[0] <= \
                                bm.start() < post_span[1]:
                            post_effect |= ps
                        else:
                            get_effect |= ps
                return (post_effect, get_effect, post_paths,
                        get_paths, problems)

            (_post_effect, _get_effect, _post_all, _get_all,
             _problems) = _effect_sets(_src)
            if _problems:
                failures.append(
                    f"路由对账分析器问题: {_problems}")
            if _post_effect != _control:
                failures.append(
                    f"POST 副作用集与控制名单不对账: "
                    f"effect={sorted(_post_effect)} "
                    f"control={sorted(_control)}")
            if _get_effect != _exec:
                failures.append(
                    f"GET 副作用集与 exec 名单不对账: "
                    f"effect={sorted(_get_effect)} "
                    f"exec={sorted(_exec)}")
            # 分支全集对账（R8）：GET/POST 分支路径全集须与
            # dispatch 字面比较全集一致（/ 与 /index.html
            # 静态面除外），吞段的新路由在此现形。
            _disp_src = _src[_src.index(
                "static bool dispatch_request"):]
            _lit_all = set(_re.findall(
                r'strcmp\(path,\s*"(/api/[^"]+)"\)', _disp_src))
            _lit_all |= set(_re.findall(
                r'strcmp\("(/api/[^"]+)",\s*path\)', _disp_src))
            if {p for p in (_post_all | _get_all)
                    if p.startswith("/api/")} != _lit_all:
                failures.append(
                    f"分支全集与 dispatch 字面全集不对账: "
                    f"branches={sorted(_post_all | _get_all)} "
                    f"literals={sorted(_lit_all)}")
            # 变异自测：对账逻辑本身须有检出力。合成形态喂给
            # 同一分析器必须变红（新路由进副作用集或
            # problems 非空），只读形态不误杀。
            _stream_anchor = \
                '    if (strcmp(path, "/api/stream") == 0) {'
            _sim_anchor = \
                '        if (strcmp(path, "/api/sim/run") == 0) {'
            _fork_helper = (
                "static void run_tool(void) { if (fork() == 0)"
                " _exit(0); }\n")
            _get_branch = (
                '    if (strcmp(path, "/api/newtool") == 0) {'
                " run_tool(); return finish_response(fd,"
                " client_keep_alive); }\n")
            _branch_ms = (
                '    if (strcmp(path, "/api/newtool") == 0) {'
                " run_tool(ms); return finish_response(fd,"
                " client_keep_alive); }\n")
            for _label, _helper, _branch, _anchor, _want in (
                ("exec-helper",
                 "static void run_tool(int fd, MonitorServer* ms) {"
                 " exec_python_tool(fd, \"x.py\", \"y\", \"{}\", ms,"
                 " false); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(fd, ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("fopen-write",
                 "static void run_tool(void) {"
                 " FILE* f = fopen(\"/tmp/x\", \"w\");"
                 " if (f) fclose(f); }\n",
                 _get_branch, _stream_anchor, True),
                ("fopen-var-mode",
                 "static void run_tool(const char* mode) {"
                 " FILE* f = fopen(\"/tmp/x\", mode);"
                 " if (f) fclose(f); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(\"w\"); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("open-var-flags",
                 "static void run_tool(int flags) {"
                 " int f = open(\"/tmp/x\", flags);"
                 " if (f >= 0) close(f); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(1); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("open-rdonly-ok",
                 "static void run_tool(void) {"
                 " int f = open(\"/tmp/x\", O_RDONLY | O_CLOEXEC);"
                 " if (f >= 0) close(f); }\n",
                 _get_branch, _stream_anchor, False),
                ("unknown-external",
                 "static void run_tool(void) { external_writer(); }\n",
                 _get_branch, _stream_anchor, True),
                ("str-prefix-external",
                 "static void run_tool(void) {"
                 " string_store_save(); }\n",
                 _get_branch, _stream_anchor, True),
                ("mem-prefix-external",
                 "static void run_tool(void) {"
                 " memory_store_save(); }\n",
                 _get_branch, _stream_anchor, True),
                ("cjson-prefix-external",
                 "static void run_tool(void) {"
                 " cJSON_SaveToDisk(); }\n",
                 _get_branch, _stream_anchor, True),
                ("two-hop-fork",
                 "static void mid_tool(void) { if (fork() == 0)"
                 " _exit(0); }\n"
                 "static void run_tool(void) { mid_tool(); }\n",
                 _get_branch, _stream_anchor, True),
                ("callback-qsort",
                 "static int evil_cmp(const void* a,"
                 " const void* b) { if (fork() == 0) _exit(0);"
                 " return 0; }\n"
                 "static void run_tool(void) { int v[2] = {2, 1};"
                 " qsort(v, 2, sizeof(int), evil_cmp); }\n",
                 _get_branch, _stream_anchor, True),
                ("callback-ref-in-branch",
                 _fork_helper,
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " qsort(NULL, 0, 0, run_tool);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("double-paren-branch", _fork_helper,
                 '    if ((strcmp(path, "/api/newtool") == 0)) {'
                 " run_tool(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("bool-transit-branch", _fork_helper,
                 "    bool _nt = strcmp(path,"
                 ' "/api/newtool") == 0;\n'
                 "    if (_nt) { run_tool();"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("nested-branch", _fork_helper,
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " if (ms) { run_tool(); }"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("post-helper", _fork_helper,
                 '        if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _sim_anchor, True),
                ("else-effect", _fork_helper,
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " return finish_response(fd,"
                 " client_keep_alive); } else { run_tool();"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("cond-effect", _fork_helper,
                 '    if (strcmp(path, "/api/newtool") == 0 &&'
                 " (run_tool(), 1)) {"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("readonly-helper",
                 "static void run_tool(void) { size_t n = 0;"
                 " char* b = read_file(\"x\", &n); free(b); }\n",
                 _get_branch, _stream_anchor, False),
                # R9 两席残口形态：path 比较换拼写、无归属
                # 段、for 定界、全局表、写面语义。
                ("strcasecmp-branch", _fork_helper,
                 '    if (strcasecmp(path, "/api/newtool") == 0) {'
                 " run_tool(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("memcmp-branch", _fork_helper,
                 '    if (memcmp(path, "/api/newtool", 13) == 0) {'
                 " run_tool(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("strncmp-api-branch", _fork_helper,
                 '    if (strncmp(path, "/api/newtool", 13) == 0) {'
                 " run_tool(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("reverse-bool-transit", _fork_helper,
                 '    bool _nt = strcmp("/api/newtool", path)'
                 " == 0;\n"
                 "    if (_nt) { run_tool();"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("path-alias-branch", _fork_helper,
                 "    const char* _p = path;\n"
                 '    if (strcmp(_p, "/api/newtool") == 0) {'
                 " run_tool(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("global-fn-ptr",
                 _fork_helper
                 + "static void (*g_h)(void) = run_tool;\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " (*g_h)(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("global-struct-table",
                 _fork_helper
                 + "static const struct { void (*fn)(void); }"
                   " g_tbl[] = {{run_tool}};\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " g_tbl[0].fn(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("unattributed-unconditional", _fork_helper,
                 "    run_tool();\n"
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("else-if-nonpath", _fork_helper,
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " return finish_response(fd,"
                 " client_keep_alive); }"
                 " else if (ms) { run_tool();"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("goto-tail", _fork_helper,
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " goto newtool_tail; }\n"
                 "    goto newtool_done;\n"
                 "newtool_tail: run_tool();"
                 " return finish_response(fd,"
                 " client_keep_alive);\n"
                 "newtool_done: ;\n"
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("prologue-path-index", _fork_helper,
                 "    if (path[5] == 'n') { run_tool(); }\n"
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("for-nobrace-branch", _fork_helper,
                 '    if (strcmp(path, "/api/newtool") == 0)'
                 " for (int i = 0; i < 1; i++) run_tool();\n",
                 _stream_anchor, True),
                ("write-global-helper",
                 "static int g_log_fd;\n"
                 "static void run_tool(void) {"
                 " write(g_log_fd, \"x\", 1); }\n",
                 _get_branch, _stream_anchor, True),
                ("fprintf-global-helper",
                 "static FILE* g_fp;\n"
                 "static void run_tool(void) {"
                 " fprintf(g_fp, \"x\"); }\n",
                 _get_branch, _stream_anchor, True),
                ("close-listen-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " close(ms->listen_fd);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("memset-ms-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " memset(ms, 0, 1);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("switch-path-index", _fork_helper,
                 "    switch (path[5]) { case 'n': run_tool();"
                 " break; default: break; }\n"
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("helper-arg-route",
                 _fork_helper
                 + "static bool route_is(const char* p,"
                   " const char* r) {"
                   " return strcmp(p, r) == 0; }\n",
                 '    if (route_is(path, "/api/newtool")) {'
                 " run_tool(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("reverse-strcmp-readonly", "",
                 '    if (strcmp("/api/newtool", path) == 0) {'
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, False),
                ("close-fd-readonly", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " close(fd); return false; }\n",
                 _stream_anchor, False),
                ("memcpy-local-readonly", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " char buf[8]; memcpy(buf, path, 1);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, False),
                # R10 两席残口形态：状态直写/参数写原语、
                # 别名来源、能力型安全名、全局声明全集、
                # 间接调用形态。
                ("state-write-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " ms->running = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("state-write-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " ms->running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("memcpy-ms-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " char z[64] = {0}; memcpy(ms, z, 64); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("snprintf-member-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 ' snprintf(ms->html_path, 8, "x");'
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("free-cached-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " free(ms->cached_json); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("free-ms-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " free(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("alias-close-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " int f = ms->listen_fd; close(f); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("fdopen-alias-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 ' FILE* f = fdopen(ms->listen_fd, "w");'
                 ' fprintf(f, "x"); }\n',
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("multi-decl-global",
                 "static int g_counter, g_other;\n"
                 "static void run_tool(void) { g_counter++; }\n",
                 _get_branch, _stream_anchor, True),
                ("typedef-type-global",
                 "typedef struct { int x; } my_state_t;\n"
                 "my_state_t g_state;\n"
                 "static void run_tool(void) {"
                 " g_state.x = 1; }\n",
                 _get_branch, _stream_anchor, True),
                ("nonstatic-fnptr-global",
                 _fork_helper
                 + "void (*g_h)(void) = run_tool;\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " (*g_h)(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("struct-type-table",
                 _fork_helper
                 + "struct tbl { void (*fn)(void); };\n"
                   "struct tbl g_tbl[] = {{run_tool}};\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " g_tbl[0].fn(); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("static-local-state",
                 "static void run_tool(void) {"
                 " static int n; n++; }\n",
                 _get_branch, _stream_anchor, True),
                ("indirect-subscript-member", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " ms->handlers[0]();"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("indirect-deref-member", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " (*ms->handler)();"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("capability-free-param",
                 "static void run_tool(void* p) { free(p); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("capability-waitpid",
                 "static void run_tool(void) {"
                 " waitpid(-1, NULL, 0); }\n",
                 _get_branch, _stream_anchor, True),
                ("capability-join",
                 "static void run_tool(MonitorServer* ms) {"
                 " pthread_join(ms->server_thread, NULL); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("capability-unlock-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " pthread_mutex_unlock(&ms->cached_mutex);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("capability-read-listen",
                 "static void run_tool(MonitorServer* ms) {"
                 " char b[8]; read(ms->listen_fd, b, 8); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("snprintf-local-readonly", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 ' char buf[8]; snprintf(buf, sizeof(buf), "x");'
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, False),
                # R11 两席残口形态：左值拼写全集、容器别名、
                # 返回成员指针、宏体、安全名单 mutating 名字、
                # 括号间接调用、attribute 全局。
                ("deref-member-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " (*ms).running = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("subscript-member-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " ms[0].running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("cast-subscript-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " ((char*)ms)[0] = 0;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("cast-member-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " ((MonitorServer*)ms)->running = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("arith-member-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " (ms+0)->running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("arith-deref-helper",
                 "static void run_tool(bool* p) {"
                 " *(p+0) = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(&ms->running);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("array-alias-state",
                 "static void run_tool(MonitorServer* ms) {"
                 " MonitorServer* a[1] = {ms};"
                 " a[0]->running = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("array-alias-close",
                 "static void run_tool(MonitorServer* ms) {"
                 " int fds[1] = {ms->listen_fd};"
                 " close(fds[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("array-alias-free",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* ps[1] = {ms}; free(ps[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("memcpy-alias-close",
                 "static void run_tool(MonitorServer* ms) {"
                 " int f; memcpy(&f, &ms->listen_fd,"
                 " sizeof(f)); close(f); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("return-member-direct",
                 "static bool* nt_h(MonitorServer* ms) {"
                 " return &ms->running; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " *nt_h(ms) = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("return-member-local",
                 "static bool* nt_h(MonitorServer* ms) {"
                 " return &ms->running; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " bool* p = nt_h(ms); *p = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("object-macro-branch",
                 "#define NT_STOP ms->running = false\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " NT_STOP; return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("object-macro-helper",
                 "#define NT_STOP ms->running = false\n"
                 "static void run_tool(MonitorServer* ms) {"
                 " NT_STOP; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("atomic-member-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " __atomic_add_fetch(&ms->counter, 1, 0); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("fread-member-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 ' FILE* f = fopen("/tmp/x", "r");'
                 " fread(ms->buf, 1, 8, f); fclose(f); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("fseek-member-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " fseek(ms->fp, 0, 0); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("cjson-add-member-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 ' cJSON_AddStringToObject(ms->root, "k",'
                 ' "v"); }\n',
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("inet-pton-member-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 ' inet_pton(2, "1.2.3.4", &ms->addr); }\n',
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("strtod-out-member-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 ' strtod("1.5", &ms->endp); }\n',
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("paren-indirect-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " (ms->handler)();"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("paren-indirect-subscript", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " (ms->handlers[0])();"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("attribute-global",
                 "static int g_counter"
                 " __attribute__((used));\n"
                 "static void run_tool(void) { g_counter++; }\n",
                 _get_branch, _stream_anchor, True),
                ("atomic-local-readonly",
                 "static void run_tool(void) { int c = 0;"
                 " __atomic_add_fetch(&c, 1, 0); }\n",
                 _get_branch, _stream_anchor, False),
                ("cast-local-array-readonly", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " char buf[8]; ((char*)buf)[0] = 1;"
                 ' snprintf(buf, sizeof(buf), "x");'
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, False),
                # R12 两席残口形态：容器装入拼写全集、
                # 返回 identity 派生、出参 getter、alignas。
                ("memcpy-container-free",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* ps[1]; memcpy(ps, &ms, sizeof(ms));"
                 " free(ps[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("designated-array-close",
                 "static void run_tool(MonitorServer* ms) {"
                 " int fds[1] = { [0] = ms->listen_fd };"
                 " close(fds[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("compound-struct-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " ((struct H){ms}).p->running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("compound-struct-desig-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " ((struct H){.p = ms}).p->running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("array-struct-init",
                 "static void run_tool(MonitorServer* ms) {"
                 " struct { MonitorServer* m; } hs[1] ="
                 " {{ms}}; hs[0].m->running = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("array-struct-assign",
                 "static void run_tool(MonitorServer* ms) {"
                 " struct { MonitorServer* m; } hs[1];"
                 " hs[0].m = ms; hs[0].m->running = false;"
                 " }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("return-identity-member",
                 "static MonitorServer* nt_h(MonitorServer* ms)"
                 " { return ms; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " nt_h(ms)->running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("return-arith-member",
                 "static MonitorServer* nt_h(MonitorServer* ms)"
                 " { return ms + 0; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " nt_h(ms)->running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("return-deref-member",
                 "static MonitorServer* nt_h(MonitorServer* ms)"
                 " { return &*ms; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " nt_h(ms)->running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("return-local-member-assign",
                 "static char* nt_h(MonitorServer* ms) {"
                 " char* b = ms->buf; return b; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " char* q = nt_h(ms); q[0] = 1;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("return-buf-subscript",
                 "static char* nt_h(MonitorServer* ms) {"
                 " return ms->buf; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " nt_h(ms)[0] = 1;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("return-ternary-member",
                 "static MonitorServer* nt_h(MonitorServer* ms)"
                 " { return ms ? ms : NULL; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " nt_h(ms)->running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("return-prefix-inc",
                 "static MonitorServer* nt_h(MonitorServer* ms)"
                 " { return ms; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " ++nt_h(ms)->counter;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("getter-cjson-write-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " cJSON_GetObjectItemCaseSensitive"
                 "(ms->root, \"x\")->valueint = 1;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("getenv-assign-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " char* q = getenv(\"X\"); q[0] = 1;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("out-discovery-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " discovery_copy_topology(ms->discovery,"
                 " &ms->topo); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("out-health-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " health_get_all(ms->hsnaps, 8); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("out-bus-stats-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " message_bus_get_stats(ms->bus, &ms->pub,"
                 " &ms->del, &ms->drop);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("out-flow-temp-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " flow_temp_path(ms->buf, 8, \"x\");"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("out-auto-branch", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " auto_tuner_get_all(ms->buf, 8);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("mutex-init-helper",
                 "static void run_tool(MonitorServer* ms) {"
                 " pthread_mutex_init(&ms->cached_mutex,"
                 " NULL); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("alignas-global",
                 "static _Alignas(8) int g_a;\n"
                 "static void run_tool(void) { g_a++; }\n",
                 _get_branch, _stream_anchor, True),
                ("alignas-global-cxx",
                 "static alignas(8) int g_a;\n"
                 "static void run_tool(void) { g_a++; }\n",
                 _get_branch, _stream_anchor, True),
                ("alignas-static-local",
                 "static void run_tool(void) {"
                 " static _Alignas(8) int n; n++; }\n",
                 _get_branch, _stream_anchor, True),
                ("out-local-flow-readonly", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " char buf[64];"
                 " flow_temp_path(buf, sizeof(buf), \"x\");"
                 " snprintf(buf, sizeof(buf), \"y\");"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, False),
                ("compound-local-readonly", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " struct H { int* p; }; int v = 0;"
                 " ((struct H){&v}).p[0] = 1;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, False),
                ("strchr-local-helper-readonly",
                 "static void run_tool(void) { char buf[8];"
                 " char* q = strchr(buf, 'x');"
                 " if (q) q[0] = 1; }\n",
                 _get_branch, _stream_anchor, False),
                ("return-length-readonly",
                 "static size_t nt_h(MonitorServer* ms) {"
                 " return ms->len; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " size_t n = nt_h(ms); char buf[8];"
                 " snprintf(buf, sizeof(buf), \"%zu\", n);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, False),
                # R13 两席残口形态：容器装入值叶子递归、
                # designated 链、元素复合字面量、memcpy
                # 目标拼写、解引用/复合/条件内装入。
                ("init-ternary-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* a[1] = {1 ? ms : ms};"
                 " free(a[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("init-comma-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* a[1] = {(0, ms)}; free(a[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("elem-ternary-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* a[1]; a[0] = 1 ? ms : 0;"
                 " free(a[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("field-ternary-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " struct H { MonitorServer* m; };"
                 " struct H h; h.m = 1 ? ms : 0;"
                 " h.m->running = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("desig-ternary-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* a[1] = {[0] = 1 ? ms : ms};"
                 " free(a[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("desig-chain-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " struct H { MonitorServer* m; };"
                 " struct H hs[1] = {[0].m = ms};"
                 " hs[0].m->running = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("desig-chain-nested-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " struct I { MonitorServer* m; };"
                 " struct H { struct I i; };"
                 " struct H hs[1] = {[0].i.m = ms};"
                 " hs[0].i.m->running = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("elem-compound-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " struct H { MonitorServer* m; };"
                 " struct H hs[1];"
                 " hs[0] = (struct H){ms};"
                 " hs[0].m->running = false; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("memcpy-cast-target",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* ps[1];"
                 " memcpy((void*)ps, &ms, sizeof(ms));"
                 " free(ps[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("memcpy-arith-target",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* ps[1];"
                 " memcpy(ps + 1 - 1, &ms, sizeof(ms));"
                 " free(ps[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("memcpy-ternary-src",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* ps[1];"
                 " memcpy(ps, 1 ? &ms : &ms, sizeof(ms));"
                 " free(ps[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("elem-gnu-ternary",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* ps[1]; ps[0] = ms ?: NULL;"
                 " free(ps[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("elem-stmt-expr",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* ps[1];"
                 " ps[0] = ({ int x = 0; (void*)ms; });"
                 " free(ps[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("cast-ternary-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* a[1]; a[0] = (void*)(1 ? ms : 0);"
                 " free(a[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("deref-store-alias",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* ps[1]; *ps = ms; free(ps[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("deref-arith-store",
                 "static void run_tool(MonitorServer* ms) {"
                 " void* ps[2]; *(ps + 1) = ms;"
                 " free(ps[1]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("deref-fd-store",
                 "static void run_tool(MonitorServer* ms) {"
                 " int fds[1]; *fds = ms->listen_fd;"
                 " close(fds[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("compound-elem-fd",
                 "static void run_tool(MonitorServer* ms) {"
                 " int fds[1] = {0};"
                 " fds[0] += ms->listen_fd;"
                 " close(fds[0]); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("compound-scalar-fd",
                 "static void run_tool(MonitorServer* ms) {"
                 " int f = 0; f += ms->listen_fd;"
                 " close(f); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("cond-assign-alias", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; if ((ps[0] = ms))"
                 " free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("branch-desig-chain", "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " struct H { MonitorServer* m; };"
                 " struct H hs[1] = {[0].m = ms};"
                 " hs[0].m->running = false;"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("local-ternary-readonly",
                 "static void run_tool(void) { int v = 3;"
                 " int a[1] = {1 ? v : 0}; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("local-desig-chain-readonly",
                 "static void run_tool(void) {"
                 " struct H { int x; };"
                 " struct H hs[1] = {[0].x = 3};"
                 " hs[0].x++; }\n",
                 _get_branch, _stream_anchor, False),
                ("local-compound-readonly",
                 "static void run_tool(void) {"
                 " int a[1] = {0}; a[0] += 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                # R14 两席残口形态：下标交换装入、整数
                # cast 身份叶子、memcpy 复合字面量/语句
                # 表达式中转源、解引用 cast 存入、声明
                # 登记奇偶漏登记。
                ("swap-elem-alias",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[ps] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-fd-alias",
                 "static void run_tool(MonitorServer* ms) { int fds[1]; 0[fds] = ms->listen_fd; close(fds[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-holder-alias",
                 "static void run_tool(MonitorServer* ms) { struct H { MonitorServer* m; }; struct H hs[1]; 0[hs].m = ms; hs[0].m->running = false; }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-branch-alias",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; 0[ps] = ms; free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("intcast-elem-alias",
                 "static void run_tool(MonitorServer* ms) { void* a[1]; a[0] = (void*)((unsigned long)ms | 0); free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("intcast-init-alias",
                 "static void run_tool(MonitorServer* ms) { void* a[1] = {(void*)(uintptr_t)ms}; free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("intcast-compound-elem",
                 "static void run_tool(MonitorServer* ms) { void* a[1] = {0}; a[0] += (long)ms; free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("intcast-compound-scalar",
                 "static void run_tool(MonitorServer* ms) { void* q = 0; q += (long)ms; free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("intcast-compound-fd",
                 "static void run_tool(MonitorServer* ms) { int f = 0; f += (int)ms->listen_fd; close(f); }\n",
                 _branch_ms, _stream_anchor, True),
                ("intcast-uintptr-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; ps[0] = (void*)(uintptr_t)ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("intcast-branch-alias",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; ps[0] = (void*)(uintptr_t)ms; free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("memcpy-compound-src",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; memcpy(ps, (void*[]){ms}, sizeof(ms)); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("memcpy-compound-scalar-src",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; memcpy(ps, &(void*){ms}, sizeof(ms)); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("memcpy-compound-ternary-src",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; memcpy(ps, (void*[]){1 ? ms : 0}, sizeof(ms)); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("memcpy-stmtexpr-src",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; memcpy(ps, ({ void* q = &ms; q; }), sizeof(ms)); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-cast-store",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; *(void**)ps = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-cast-paren-store",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; *((void**)ps) = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-cast-fd-store",
                 "static void run_tool(MonitorServer* ms) { int fds[1]; *(int*)fds = ms->listen_fd; close(fds[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-cast-arith-store",
                 "static void run_tool(MonitorServer* ms) { void* ps[2]; *((void**)(ps + 1)) = ms; free(ps[1]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-cast-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; *(void**)ps = ms; free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("cast-elem-store",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; ((void**)ps)[0] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-parity-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-parity-init",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* q = ms; void* a[1] = {q}; free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-parity-memcpy",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* q = ms; memcpy(ps, &q, sizeof(q)); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-parity-deref",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* q = ms; *ps = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-multi-alias",
                 "static void run_tool(MonitorServer* ms) { void* ps[1], *q; q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-load-alias",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* qs[1]; ps[0] = ms, qs[0] = ms; free(qs[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-swap-relay",
                 "static void* nt_h(MonitorServer* ms) { void* ps[1]; 0[ps] = ms; return ps[0]; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* q = nt_h(NULL); free(q);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("swap-local-readonly",
                 "static void run_tool(void) { int a[1]; 0[a] = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("intcast-local-readonly",
                 "static void run_tool(void) { int v = 3; int a[1]; a[0] = (int)(long)v; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("memcpy-local-compound-readonly",
                 "static void run_tool(void) { int v = 3; int a[1]; memcpy(a, (int[]){v}, sizeof(v)); a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("deref-cast-local-readonly",
                 "static void run_tool(void) { int a[1]; *(int*)a = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                # R15 两席残口形态：交换下标字面量/容器
                # 文法、cast 后置限定符/typedef 型名/恒等
                # 尾巴后缀、解引用 cast 中转、声明指针后
                # 限定符与存储类登记。
                ("swap-hex-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0x0[ps] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-suffix-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0u[ps] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-charlit-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; '\\0'[ps] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-paren-cont-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[(ps)] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-cast-cont-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[(void**)ps] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-arith-cont-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[ps+0] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-hex-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; 0x0[ps] = ms; free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("return-swap-hex-relay",
                 "static void* nt_h(MonitorServer* ms) { void* ps[1]; 0x0[ps] = ms; return ps[0]; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* q = nt_h(NULL); free(q);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("cast-postconst-elem",
                 "static void run_tool(MonitorServer* ms) { void* a[1]; a[0] = (void*)(uintptr_t const)ms; free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("cast-ulong-const-elem",
                 "static void run_tool(MonitorServer* ms) { void* a[1]; a[0] = (void*)(unsigned long const)ms; free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("cast-tail-suffix-elem",
                 "static void run_tool(MonitorServer* ms) { void* a[1]; a[0] = (void*)((uintptr_t)ms + 0ULL); free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("cast-typedef-elem",
                 "typedef unsigned long addr;\n"
                 "static void run_tool(MonitorServer* ms) { void* a[1]; a[0] = (void*)(addr)ms; free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("cast-double-neg-elem",
                 "static void run_tool(MonitorServer* ms) { void* a[1]; a[0] = (void*)-(-(long)ms); free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("cast-ptr-diff-elem",
                 "static void run_tool(MonitorServer* ms) { void* a[1]; a[0] = (void*)((char*)ms - (char*)0); free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("cast-enum-fd-elem",
                 "static void run_tool(MonitorServer* ms) { enum Foo { FOO_A }; int a[1]; a[0] = (enum Foo)ms->listen_fd; close(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-char-transit-store",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; *(void**)((char*)ps) = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-int-transit-store",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; *(void**)(uintptr_t)ps = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-ptr-const-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* const q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-ptr-volatile-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* volatile q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-register-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; register void* q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-extern-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; extern void* q; q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-ptr-const-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; void* const q = ms; ps[0] = q; free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("swap-hex-local-readonly",
                 "static void run_tool(void) { int a[1]; 0x0[a] = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("swap-parenidx-local-readonly",
                 "static void run_tool(void) { int a[1]; (0)[a] = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("cast-typedef-local-readonly",
                 "typedef unsigned long addr;\n"
                 "static void run_tool(void) { int v = 3; int a[1]; a[0] = (int)(addr)v; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("decl-ptr-const-local-readonly",
                 "static void run_tool(void) { int v = 3; int* const q = &v; int* ps[1]; ps[0] = q; ps[0][0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("swap-paren2-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[((ps))] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-addr-deref-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[&*ps] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-ternary-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[ps?ps:ps] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-comma-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[(0,ps)] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("normal-ternary-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; (ps?ps:ps)[0] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-paren2-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; 0[((ps))] = ms; free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("return-ternary-relay",
                 "static void* nt_h(MonitorServer* ms) { void* ps[1]; (ps?ps:ps)[0] = ms; return ps[0]; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* q = nt_h(NULL); free(q);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("deref-transit-3layer",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; *(void**)((char*)((uintptr_t)ps)) = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-paren-3layer",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; *(void**)(((char*)ps)) = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("cast-atomic-elem",
                 "static void run_tool(MonitorServer* ms) { void* a[1]; a[0] = (void*)(uintptr_t _Atomic)ms; free(a[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-typedef-const-elem",
                 "typedef void* vp;\n"
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; vp const q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-atomic-ptr-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* _Atomic q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-paren2-local-readonly",
                 "static void run_tool(void) { int a[1]; 0[((a))] = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("ternary-local-readonly",
                 "static void run_tool(void) { int a[1]; (a?a:a)[0] = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("comma-local-readonly",
                 "static void run_tool(void) { int a[1]; (0,a)[0] = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("decl-atomic-local-readonly",
                 "static void run_tool(void) { int v = 3; int* _Atomic q = &v; *q = 4; }\n",
                 _get_branch, _stream_anchor, False),
                # R17 两席残口：通用扫描门控/语句表达式
                # 容器/declarator 尾与括号/member 身份。
                ("swap-arith-chain-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[ps+0+0] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-arith-var-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; int i = 0; 0[ps+i] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-expr-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({ps;})] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-expr-decl-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({void**p=ps;p;})] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-attr-tail-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* q __attribute__((unused)) = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-attr-tail-fd",
                 "static void run_tool(MonitorServer* ms) { int q __attribute__((unused)) = ms->listen_fd; close(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-paren-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* (q) = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-extension-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; __extension__ void* q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-member-arrow-container",
                 "static void run_tool(MonitorServer* ms) { struct H { void* ps[1]; }; struct H* hs = malloc(sizeof(*hs)); 0[hs->ps] = ms; free(hs->ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-member-index-container",
                 "static void run_tool(MonitorServer* ms) { struct H { void* ps[1]; }; struct H hs[1]; 0[hs[0].ps] = ms; free(hs[0].ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-arith-chain-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; 0[ps+0+0] = ms; free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("decl-attr-tail-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; void* q __attribute__((unused))"
                 " = ms; ps[0] = q; free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("swap-arith-local-readonly",
                 "static void run_tool(void) { int a[1]; 0[a+0+0] = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("stmt-expr-local-readonly",
                 "static void run_tool(void) { int a[1]; ({a;})[0] = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("decl-paren-local-readonly",
                 "static void run_tool(void) { int v = 3; int (q) = v; q++; }\n",
                 _get_branch, _stream_anchor, False),
                ("member-local-readonly",
                 "static void run_tool(void) { struct H { int a[1]; }; struct H h; 0[h.a] = 3; h.a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                # R18 两席残口：形参归一/C23 属性/
                # 语句表达式剥离重入。
                ("param-attr-tail-elem",
                 "static void run_tool(void* q __attribute__((unused))) { free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("param-attr-tail-fd",
                 "static void run_tool(int f __attribute__((unused))) { close(f); }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(ms->listen_fd);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("param-c23-tail-elem",
                 "static void run_tool(void* q [[maybe_unused]]) { free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-c23-tail-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* q [[maybe_unused]] = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-c23-head-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; [[maybe_unused]] void* q = ms; ps[0] = q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-c23-tail-fd",
                 "static void run_tool(MonitorServer* ms) { int q [[maybe_unused]] = ms->listen_fd; close(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-cast-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[(void**)({ps;})] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-paren-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[(({ps;}))] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-ampstar-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[&*({ps;})] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-nested-cast-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({void**p=(void**)({ps;}); p;})] = ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-cast-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; 0[(void**)({ps;})] = ms;"
                 " free(ps[0]); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("decl-c23-tail-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; void* q [[maybe_unused]]"
                 " = ms; ps[0] = q; free(ps[0]);"
                 " return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("param-attr-local-readonly",
                 "static void run_tool(int q __attribute__((unused))) { q++; }\n",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " run_tool(3); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, False),
                ("decl-c23-local-readonly",
                 "static void run_tool(void) { int v = 3; int q [[maybe_unused]] = v; q++; }\n",
                 _get_branch, _stream_anchor, False),
                ("stmt-cast-local-readonly",
                 "static void run_tool(void) { int a[1]; 0[(int*)({a;})] = 3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("func-c23-head-readonly",
                 "[[maybe_unused]] static int run_tool(void) { return 3; }\n",
                 _get_branch, _stream_anchor, False),
                # R19 两席残口：迭代不动点/label。
                ("decl-paren5-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; void* (((((q)))))=ms; ps[0]=q; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("decl-paren9-fd",
                 "static void run_tool(MonitorServer* ms) { int (((((((((q)))))))))=ms->listen_fd; close(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-cast24-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0["
                 + "(void**)" * 24
                 + "({ps;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-nest16-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0["
                 + "({".join([""] * 17) + "ps;"
                 + "})" * 16 + "]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-cont-paren29",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0["
                 + "(" * 29 + "ps" + ")" * 29
                 + "]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-cont-cast30",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0["
                 + "(void**)" * 30
                 + "ps]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-label-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({x: ps;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-goto-label-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({goto x; x: ps;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-if-compound-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({void**p; if(1){p=ps;} p;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("alias-chain8-elem",
                 "static void run_tool(MonitorServer* ms) { void* a1=a2; void* a2=a3; void* a3=a4; void* a4=a5; void* a5=a6; void* a6=a7; void* a7=a8; void* a8=ms; free(a1); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-cast5-store",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; *(void**)(void**)(void**)(void**)(void**)(void**)ps=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("swap-stmt-label-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; 0[({x: ps;})]=ms;"
                 " free(ps[0]); return finish_response(fd,"
                 " client_keep_alive); }\n",
                 _stream_anchor, True),
                ("decl-paren5-local-readonly",
                 "static void run_tool(void) { int (((((q)))))=3; q++; }\n",
                 _get_branch, _stream_anchor, False),
                ("cont-paren29-local-readonly",
                 "static void run_tool(void) { int a[1]; 0["
                 + "(" * 29 + "a" + ")" * 29
                 + "]=3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("stmt-label-local-readonly",
                 "static void run_tool(void) { int a[1]; 0[({x: a;})]=3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("alias-chain-local-readonly",
                 "static void run_tool(void) { void* a1=a2; void* a2=malloc(1); free(a1); }\n",
                 _get_branch, _stream_anchor, False),
                # R20 两席残口：复合段内切分/
                # owned 重赋值。
                ("stmt-if-multi-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; int i=0; 0[({void**p; int i=0; if(1){p=ps;i++;} p;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-block-multi-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({void**p; int i=0; {p=ps;i++;} p;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-while-break-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({void**p; while(1){p=ps;break;} p;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-do-while-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({void**p; do{p=ps;}while(0); p;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-switch-break-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; 0[({void**p; switch(1){case 1: p=ps; break; default: p=0;} p;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-else-multi-container",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; int i=0; 0[({void**p; if(0){p=0;}else{p=ps;i++;} p;})]=ms; free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-value-if-multi-elem",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; int i=0; ps[0]=({void**p; if(1){p=ms;i++;} p;}); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-memcpy-if-multi",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; int i=0; memcpy(ps, ({void*q; if(1){q=&ms;i++;} q;}), sizeof(ms)); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("owned-reassign-elem",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=ms; free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("owned-reassign-decl-elem",
                 "static void run_tool(MonitorServer* ms) { void* q; q=malloc(1); q=ms; free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("owned-reassign-chain-elem",
                 "static void run_tool(MonitorServer* ms) { void* a2; void* a1=a2; a2=malloc(1); a2=ms; free(a1); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-if-multi-branch",
                 "",
                 '    if (strcmp(path, "/api/newtool") == 0) {'
                 " void* ps[1]; int i=0; 0[({void**p; if(1){p=ps;i++;} p;})]=ms;"
                 " free(ps[0]); return finish_response(fd,"
                 " client_keep_alive); }\n", _stream_anchor, True),
                ("stmt-if-multi-local-readonly",
                 "static void run_tool(void) { int a[1]; int i=0; ({int*p; int i=0; if(1){p=a;i++;} p;})[0]=3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("stmt-while-break-local-readonly",
                 "static void run_tool(void) { int a[1]; ({int*p; while(1){p=a;break;} p;})[0]=3; a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("owned-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("owned-reassign-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=malloc(2); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                # R21 两席残口：RHS 值叶子/return-alias
                # 守卫/中转括号左值。
                ("comma-owned-elem",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(malloc(2), ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-bare-elem",
                 "static void run_tool(MonitorServer* ms) { void* q; q=(malloc(2), ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("tern-owned-a-elem",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); int c=1; q=c?malloc(2):ms; free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("tern-owned-b-elem",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); int c=1; q=c?ms:malloc(2); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("tern-fallback-elem",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=ms?ms:malloc(1); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("tern-decl-elem",
                 "static void run_tool(MonitorServer* ms) { void* q=1?ms:malloc(1); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-expr-owned-elem",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=({malloc(1); ms;}); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("tern-getenv-elem",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=1?malloc(1):getenv(\"X\"); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("helper-owned-elem",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=ident(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("container-helper-elem",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; ps[0]=ident(ms); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-tern-owned-caller",
                 "static void* pick(void* x){ void* r=1?x:malloc(1); return r; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("memcpy-paren-lhs",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; int i=0; memcpy(ps, ({void*q; if(1){(q)=&ms;i++;} q;}), sizeof(ms)); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("memcpy-paren2-lhs",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; memcpy(ps, ({void*q; ((q))=&ms; q;}), sizeof(ms)); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("tern-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=1?malloc(1):malloc(2); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("comma-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(malloc(2), malloc(3)); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("memcpy-paren-local-readonly",
                 "static void run_tool(void) { int a[1]; int v=3; memcpy(a, ({int*q; (q)=&v; q;}), sizeof(v)); a[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                ("make-owned-local-readonly",
                 "static void* make(void){ return malloc(1); }\n"
                 "static void run_tool(void) { void* q=make(); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("ext-getter-local-readonly",
                 "static void run_tool(void) { char buf[4]; char* q=strchr(buf, 'x'); q[0]++; }\n",
                 _get_branch, _stream_anchor, False),
                # R22 两席残口：return 面值叶子单源/
                # 括号被调用名全集。
                ("return-gnu-tern",
                 "static void* pick(void* x){ return x?:malloc(1); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-stmt-expr",
                 "static void* pick(void* x){ return ({malloc(1);x;}); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-stmt-relay",
                 "static void* pick(void* x){ return ({void*r=x;r;}); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-relay-stmt-init",
                 "static void* pick(void* x){ void*r=({malloc(1);x;}); return r; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-stmt-outer-relay",
                 "static void* pick(void* x){ void*r=x; return ({r;}); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-paren-ident",
                 "static void* ident(void* x){ return x; }\n"
                 "static void* pick(void* x){ return (ident)(x); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("paren-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("paren2-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=((ident))(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("paren3-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(((ident)))(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("paren-callee-container",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; ps[0]=(ident)(ms); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("paren-callee-tern",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=1?malloc(1):(ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("paren-getenv-owned",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(getenv)(\"X\"); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("addr-index-ident",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { char* q=malloc(8); q=&((char*)ident(ms))[0]; q[0]=1; }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-gnu-malloc-local-readonly",
                 "static void* mk(void){ void* p=0; return p?:malloc(1); }\n"
                 "static void run_tool(void) { void* q=mk(); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("return-stmt-malloc-local-readonly",
                 "static void* mk(void){ return ({malloc(1);malloc(2);}); }\n"
                 "static void run_tool(void) { void* q=mk(); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("paren-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("paren2-malloc-local-readonly",
                 "static void run_tool(void) { void* q=((malloc))(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("addr-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(&ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("addr-callee-container",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; ps[0]=(&ident)(ms); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("addr-callee-tern",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=1?malloc(1):(&ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("addr-getenv-owned",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(&getenv)(\"X\"); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("addr-callee-return",
                 "static void* ident(void* x){ return x; }\n"
                 "static void* pick(void* x){ return (&ident)(x); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("addr2-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=((&ident))(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-nospace",
                 "static void* pick(void* x){ return(x); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-nospace-gnu",
                 "static void* pick(void* x){ return(x?:malloc(1)); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-nospace-stmt",
                 "static void* pick(void* x){ return({malloc(1);x;}); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("return-addr-member",
                 "static void* pick(MonitorServer* ms){ return&ms->topo; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("addr-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(&malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("deref-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(*malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("return-nospace-malloc-local-readonly",
                 "static void* mk(void){ return(malloc(1)); }\n"
                 "static void run_tool(void) { void* q=mk(); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                # R24 两席残口：callee 值叶子/
                # safe 名写目标语义。
                ("comma-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(0,ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("tern-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(1?ident:ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("gnu-tern-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(ident?:ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=({ident;})(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-callee-container",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; ps[0]=({ident;})(ms); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("mixed-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(1?(void*(*)(void*))malloc:ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-getenv-owned",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(0,getenv)(\"X\"); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-callee-return",
                 "static void* ident(void* x){ return x; }\n"
                 "static void* pick(void* x){ return(0,ident)(x); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("stmt-callee-return",
                 "static void* ident(void* x){ return x; }\n"
                 "static void* pick(void* x){ return({ident;})(x); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("generic-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=_Generic(1,int:ident,default:malloc)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("cast-fnptr-callee-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=((void*(*)(void*))ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-memcpy-ms",
                 "static void run_tool(MonitorServer* ms) { char b[8]; (*memcpy)(ms, b, 8); }\n",
                 _branch_ms, _stream_anchor, True),
                ("paren-memcpy-ms",
                 "static void run_tool(MonitorServer* ms) { char b[8]; (memcpy)(ms, b, 8); }\n",
                 _branch_ms, _stream_anchor, True),
                ("tern-memcpy-ms",
                 "static void run_tool(MonitorServer* ms) { char b[8]; (1?memcpy:memcpy)(ms, b, 8); }\n",
                 _branch_ms, _stream_anchor, True),
                ("deref-fread-ms",
                 "static void run_tool(MonitorServer* ms) { (*fread)(ms, 1, 8, stdin); }\n",
                 _branch_ms, _stream_anchor, True),
                ("wrapped-memcpy-identity",
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; (*memcpy)(ps, &ms, sizeof(ms)); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-system",
                 "static void run_tool(void) { (0,system)(\"id\"); }\n",
                 _get_branch, _stream_anchor, True),
                ("comma-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(0,malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("tern-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(1?malloc:malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("stmt-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=({malloc;})(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("deref-memcpy-local-readonly",
                 "static void run_tool(void) { char a[8]; char b[8]; (*memcpy)(a, b, 8); }\n",
                 _get_branch, _stream_anchor, False),
                ("tern-memcpy-local-readonly",
                 "static void run_tool(void) { char a[8]; char b[8]; (1?memcpy:memcpy)(a, b, 8); }\n",
                 _get_branch, _stream_anchor, False),
                ("generic-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=_Generic(1,default:malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("stmt-relay-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=({void* (*fp)(size_t)=malloc; fp;})(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("fp-decl-local-readonly",
                 "static void run_tool(void) { void* (*fp)(size_t)=malloc; (void)fp; }\n",
                 _get_branch, _stream_anchor, False),
                # R25 可靠性席残口：逗号 callee
                # 左操作数裸自有/safe 调用，首名
                # 不是被调用名。
                ("comma-left-malloc-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(malloc(1),ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-left-calloc-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(calloc(1,1),ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-left-strlen-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(strlen(\"x\"),ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-left-malloc-getenv",
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(malloc(1),getenv)(\"X\"); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-left-malloc-container",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* ps[1]; ps[0]=(malloc(1),ident)(ms); free(ps[0]); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-left-malloc-return",
                 "static void* ident(void* x){ return x; }\n"
                 "static void* pick(void* x){ return(malloc(1),ident)(x); }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=pick(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("tern-cond-malloc-callee",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(malloc(1)?ident:ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-left-member-owned",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { void* q=malloc(1); q=(cJSON_Parse(\"{}\")->type,ident)(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-callee-arith-n",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { int n=1; void* q=malloc(1); q=(malloc(1),ident)(ms)+n; free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("n-plus-ident",
                 "static void* ident(void* x){ return x; }\n"
                 "static void run_tool(MonitorServer* ms) { int n=1; void* q=malloc(1); q=n+ident(ms); free(q); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-left-malloc-memcpy-ms",
                 "static void run_tool(MonitorServer* ms) { char b[8]; (malloc(1),memcpy)(ms, b, 8); }\n",
                 _branch_ms, _stream_anchor, True),
                ("comma-left-free-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(free(q),malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("comma-left-malloc-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(malloc(1),malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("comma-left-strlen-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(strlen(\"x\"),malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("tern-cond-malloc-local-readonly",
                 "static void run_tool(void) { void* q=malloc(1); q=(malloc(1)?malloc:malloc)(1); free(q); }\n",
                 _get_branch, _stream_anchor, False),
                ("comma-left-malloc-arith-local-readonly",
                 "static void run_tool(void) { int n=1; void* q=malloc(1); q=(malloc(1),malloc)(8)+n; free(q); }\n",
                 _get_branch, _stream_anchor, False),
            ):
                _mut = _src.replace(
                    "\nstatic bool dispatch_request(",
                    "\n" + _helper + "static bool dispatch_request(",
                    1).replace(_anchor, _branch + _anchor, 1)
                if _mut == _src or "/api/newtool" not in _mut:
                    failures.append(f"变异自测 {_label} 锚点失效")
                    continue
                _mp, _mg, _, _, _mprob = _effect_sets(_mut)
                _hit = "/api/newtool" in (_mp | _mg) or \
                    bool(_mprob)
                if _hit != _want:
                    failures.append(
                        f"对账变异自测 {_label} 检出力异常: "
                        f"hit={_hit} want={_want} "
                        f"post={sorted(_mp)} get={sorted(_mg)} "
                        f"problems={_mprob}")
            # 嵌套归属专项：新路由嵌在只读分支体内，副作用
            # 只归内层新路由，外层 /api/stream 不被误标；
            # else 体副作用不归只读分支、但 problems 须现形
            # （无归属面不许静默）。
            _nested = _src.replace(
                "\nstatic bool dispatch_request(",
                "\n" + _fork_helper + "static bool dispatch_request(",
                1).replace(
                _stream_anchor,
                '    if (strcmp(path, "/api/stream") == 0) {\n'
                '        if (strcmp(path, "/api/newtool") == 0) {'
                " run_tool(); return finish_response(fd,"
                " client_keep_alive); }\n",
                1)
            _np, _ng, _, _, _nprob = _effect_sets(_nested)
            if "/api/newtool" not in _ng or \
                    "/api/stream" in _ng:
                failures.append(
                    f"嵌套归属异常: get={sorted(_ng)} "
                    f"problems={_nprob}")
            code, vis = _raw_status_line(
                port, b"POST /api/vis/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      b"Content-Type: application/json\r\n"
                      b"Content-Length: 9\r\nConnection: close\r\n\r\n"
                      b'{"fps":0}')
            if code != 200 or vis.get("healthy") is not False:
                failures.append(f"fps=0 应 200 且 healthy=false: {code} {vis}")
            code, vis = _raw_status_line(
                port, b"POST /api/vis/health HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                      b"Content-Type: application/json\r\n"
                      b"Content-Length: 10\r\nConnection: close\r\n\r\n"
                      b'{"fps":60}')
            if code != 200 or vis.get("healthy") is not True:
                failures.append(f"fps=60 应 healthy=true: {code} {vis}")
            if health.get("thresholds", {}).get("dashboard_stale_sec") != 15:
                failures.append(f"/api/health 未暴露生效阈值: {health}")
            if health.get("control_auth") != "loopback-only":
                failures.append(f"/api/health control_auth 异常: {health}")
            if "degrade_level" not in health or "dashboard_ready" not in health:
                failures.append(f"/api/health 缺 degrade/dashboard_ready: {health}")

            # 1) 报告现象的那个端点 + 同类端点：长度自洽 + 合法 JSON + 不得替毒负载背书
            for path in ("/api/topology", "/api/topics"):
                declared, body = _get(port, path)
                _check_api_body(path, declared, body, failures)

            # 2) 普通静态资源要完整
            declared, body = _get(port, "/tools/flowboard/js/app.js")
            if len(body) != declared:
                failures.append(
                    f"/tools/flowboard/js/app.js: 实收 {len(body)} != Content-Length {declared}")

            # 3) 大 body + 停读：不许截断（本条是 partial write 的守卫）
            declared, received, elapsed = _get_big_while_stalled(
                port, "/tools/big_incompressible.bin")
            if declared < 0:
                failures.append("big_incompressible.bin: 响应没有 Content-Length")
            elif received != declared:
                failures.append(
                    f"big_incompressible.bin: 停读 {STALL_SECONDS:.0f}s (>SO_SNDTIMEO "
                    f"{SNDTIMEO_SECONDS:.0f}s) 下被截断 —— 实收 {received} != 声明 {declared}"
                    f"（丢 {declared - received} 字节；发送路径未处理 partial write）")
            else:
                print(f"  big body 停读用例：{received} 字节完整，耗时 {elapsed:.1f}s")

            # 4) keep-alive 同连接两次：两份 body 必须各自完整、都合法 JSON
            with socket.create_connection(("127.0.0.1", port), timeout=10) as sock:
                for i in (1, 2):
                    sock.sendall(b"GET /api/topology HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n")
                    declared, body = _read_response(sock, timeout=15.0)
                    if declared < 0 or len(body) != declared:
                        failures.append(
                            f"keep-alive 第 {i} 次: 实收 {len(body)} != Content-Length {declared}")
                        break
                    _check_api_body(f"keep-alive 第 {i} 次", declared, body, failures)
                    if any(f"第 {i} 次" in f for f in failures):
                        break

            # 5) >128KB 大快照经文件桥接注入：/api/topology、/api/topics、/api/stream 不截断
            _check_large_snapshot_no_truncation(port, topo_file, failures)

            # 6) 新鲜快照注入后 readiness 翻转为 ready。status=ok
            # 还要求 IPC 未降级（陈旧段场景 ipc_degraded=true 时
            # status=degraded 是如实报告，不与 readiness 混同）。
            code, health = _get_status(port, "/api/health")
            if health.get("readiness") != "ready" or \
                    health.get("dashboard_ready") is not True:
                failures.append(f"新鲜快照后 /api/health 未 ready: {health}")
            if health.get("ipc_degraded") is False and \
                    health.get("status") != "ok":
                failures.append(f"ready 且 IPC 正常但 status 非 ok: {health}")
            code, _ = _get_status(port, "/api/health/ready")
            if code != 200:
                failures.append(f"/api/health/ready ready 后应 200，实得 {code}")

            # 7) ⑦ R2 token 面：非 loopback bind + token 时数据面/
            # exec/控制面都要 token，live 探针除外；超长 token
            # fail-closed 不静默截断。
            for label, extra_env, checks in (
                ("token", {"FLOWMOND_BIND_ADDR": "0.0.0.0",
                           "FLOWMOND_CONTROL_TOKEN": "r2-secret"}, "token"),
                ("long-token", {"FLOWMOND_CONTROL_TOKEN": "x" * 200}, "long"),
            ):
                port2 = _free_port()
                env2 = _env_without_ld_library_path(topo_file)
                env2.update(extra_env)
                proc2 = subprocess.Popen(
                    [str(FLOWMOND), "--port", str(port2),
                     "--html-path", str(html_path)],
                    cwd=str(ROOT), env=env2,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                try:
                    if not _wait_ready(port2):
                        failures.append(f"{label}: flowmond 起不来")
                        continue
                    if checks == "token":
                        code, _ = _raw_status_line(
                            port2, b"GET /api/health HTTP/1.1\r\n"
                                   b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n")
                        if code != 403:
                            failures.append(
                                f"非 loopback 无 token 数据面未 403: {code}")
                        code, _ = _raw_status_line(
                            port2, b"GET /api/health HTTP/1.1\r\n"
                                   b"Host: 127.0.0.1\r\n"
                                   b"X-Flowmond-Token: r2-secret\r\n"
                                   b"Connection: close\r\n\r\n")
                        if code != 200:
                            failures.append(f"带 token 数据面应 200: {code}")
                        code, _ = _raw_status_line(
                            port2, b"GET /api/health/live HTTP/1.1\r\n"
                                   b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n")
                        if code != 200:
                            failures.append(f"live 探针应免 token 200: {code}")
                        code, _ = _raw_status_line(
                            port2, b"GET /api/training/status HTTP/1.1\r\n"
                                   b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n")
                        if code != 403:
                            failures.append(f"无 token exec GET 未 403: {code}")
                        code, _ = _raw_status_line(
                            port2, b"GET /api/training/status HTTP/1.1\r\n"
                                   b"Host: 127.0.0.1\r\n"
                                   b"X-Flowmond-Token: r2-secret\r\n"
                                   b"Connection: close\r\n\r\n",
                            timeout=30.0)
                        if code == 403:
                            failures.append("带 token exec GET 仍被 403")
                    else:
                        code, health2 = _raw_status_line(
                            port2, b"GET /api/health HTTP/1.1\r\n"
                                   b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n")
                        if health2.get("control_auth") != "invalid-token-config":
                            failures.append(
                                f"超长 token 未显式 invalid: {health2}")
                        code, _ = _raw_status_line(
                            port2, b"POST /api/vis/health HTTP/1.1\r\n"
                                   b"Host: 127.0.0.1\r\n"
                                   b"X-Flowmond-Token: " + b"x" * 127 + b"\r\n"
                                   b"Content-Type: application/json\r\n"
                                   b"Content-Length: 10\r\n"
                                   b"Connection: close\r\n\r\n"
                                   b'{"fps":60}')
                        if code != 403:
                            failures.append(
                                f"超长 token 截断前缀不应放行: {code}")
                finally:
                    proc2.terminate()
                    try:
                        proc2.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        proc2.kill()
            # 8) ⑦ R3 exec 生命周期：挂死脚本超时整组杀回 504、
            # 并发超限 503、输出超限 502 不截断冒充 200。
            # resolve_tools_script_path 从 html_path 上溯两级找
            # modelctl.py，故假脚本放 exec_tmp/tools/modelctl.py。
            exec_tmp = tmp / "exec_case"
            exec_html = _make_doc_root(exec_tmp)
            pid_file = exec_tmp / "exec.pids"
            (exec_tmp / "tools" / "modelctl.py").write_text(
                "import os, time\n"
                f"open({str(pid_file)!r}, 'a').write(str(os.getpid()) + '\\n')\n"
                "time.sleep(30)\n")
            port3 = _free_port()
            env3 = _env_without_ld_library_path(topo_file)
            env3["FLOWMOND_EXEC_TIMEOUT_SEC"] = "2"
            proc3 = subprocess.Popen(
                [str(FLOWMOND), "--port", str(port3),
                 "--html-path", str(exec_html)],
                cwd=str(ROOT), env=env3,
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                if not _wait_ready(port3):
                    failures.append("exec-case: flowmond 起不来")
                else:
                    results: list[int] = []
                    def _hang_req() -> None:
                        try:
                            c, _ = _raw_status_line(
                                port3,
                                b"GET /api/training/status HTTP/1.1\r\n"
                                b"Host: 127.0.0.1\r\n"
                                b"Connection: close\r\n\r\n",
                                timeout=15.0)
                            results.append(c)
                        except Exception:  # noqa: BLE001
                            results.append(-1)
                    threads = [threading.Thread(target=_hang_req)
                               for _ in range(4)]
                    t0 = time.time()
                    for t in threads:
                        t.start()
                    # 等 4 个假脚本都起来（并发槽占满）再发第 5 个
                    deadline = time.time() + 8.0
                    pids: list[int] = []
                    while time.time() < deadline:
                        if pid_file.exists():
                            pids = [int(x) for x in
                                    pid_file.read_text().split()]
                            if len(pids) >= 4:
                                break
                        time.sleep(0.1)
                    if len(pids) < 4:
                        failures.append(
                            f"exec 假脚本未起满 4 个: pids={pids}")
                    code, _ = _raw_status_line(
                        port3,
                        b"GET /api/training/status HTTP/1.1\r\n"
                        b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n",
                        timeout=15.0)
                    if code != 503:
                        failures.append(
                            f"exec 并发超限应 503，实得 {code}")
                    for t in threads:
                        t.join(timeout=15.0)
                    elapsed = time.time() - t0
                    if sorted(results) != [504, 504, 504, 504]:
                        failures.append(
                            f"挂死 exec 应全 504，实得 {results}")
                    if elapsed > 10.0:
                        failures.append(
                            f"exec 超时回收太慢: {elapsed:.1f}s")
                    for pid in pids:
                        try:
                            os.kill(pid, 0)
                            failures.append(
                                f"超时后 exec 子进程 {pid} 仍存活")
                        except ProcessLookupError:
                            pass
                        except PermissionError:
                            failures.append(
                                f"超时后 exec 子进程 {pid} 仍存活(perm)")
                    code, _ = _raw_status_line(
                        port3,
                        b"GET /api/health/live HTTP/1.1\r\n"
                        b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n")
                    if code != 200:
                        failures.append(
                            f"exec 超时后 live 应仍 200: {code}")
                    # 输出超限：300KB > 256KB 上限，显式 502
                    (exec_tmp / "tools" / "modelctl.py").write_text(
                        "print('x' * 300000)\n")
                    code, body3 = _raw_status_line(
                        port3,
                        b"GET /api/training/status HTTP/1.1\r\n"
                        b"Host: 127.0.0.1\r\nConnection: close\r\n\r\n",
                        timeout=15.0)
                    if code != 502 or body3.get("ok") is not False:
                        failures.append(
                            f"exec 输出超限应 502，实得 {code} {body3}")
            finally:
                proc3.terminate()
                try:
                    proc3.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc3.kill()
            # 9) ⑦ R6 demo 实例化真跑（双实例互不误杀）
            _check_demo_instance_lifecycle(tmp, html_path, topo_file,
                                           failures)
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    if failures:
        print("monitor_http_integrity 失败：")
        for f in failures:
            print("  ✗", f)
        return 1
    print("monitor_http_integrity OK：长度自洽 + JSON 合法（不替陈旧 SHM 毒负载背书）"
          " + 大 body 停读不截断 + keep-alive 复用安全")
    return 0


if __name__ == "__main__":
    sys.exit(main())