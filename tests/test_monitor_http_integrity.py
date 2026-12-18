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
                         "defined", "else", "switch"}

            def _strip_c(text, keep_strings):
                out = []
                i = 0
                while i < len(text):
                    if text.startswith("/*", i):
                        j = text.find("*/", i + 2)
                        j = len(text) if j < 0 else j + 2
                        out.append("".join(
                            "\n" if c == "\n" else " "
                            for c in text[i:j]))
                        i = j
                    elif text.startswith("//", i):
                        j = text.find("\n", i)
                        j = len(text) if j < 0 else j
                        out.append(" " * (j - i))
                        i = j
                    elif text[i] in "\"'":
                        q = text[i]
                        j = i + 1
                        while j < len(text):
                            if text[j] == "\\":
                                j += 2
                                continue
                            if text[j] == q:
                                j += 1
                                break
                            j += 1
                        seg = text[i:j]
                        out.append(seg if keep_strings else "".join(
                            "\n" if c == "\n" else " " for c in seg))
                        i = j
                    else:
                        out.append(text[i])
                        i += 1
                return "".join(out)

            def _match_delim(code, i, open_c, close_c):
                # code 已剥字符串/注释，括号不会藏在字面量里。
                depth = 0
                while i < len(code):
                    if code[i] == open_c:
                        depth += 1
                    elif code[i] == close_c:
                        depth -= 1
                        if depth == 0:
                            return i
                    i += 1
                return len(code) - 1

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

            def _is_primitive(name, seg_str, seg_code, pos):
                if name in _PRIMITIVES:
                    return True
                if _re.fullmatch(r"exec[lv]p?e?", name) or \
                        name.startswith("posix_spawn"):
                    return True
                if name in ("fopen", "freopen"):
                    # 只认字面只读 mode；变量/拼接/"r+" 全污染。
                    args = _call_args(seg_str, seg_code, pos)
                    mode_i = 1 if name == "fopen" else 2
                    return not (args and len(args) > mode_i and
                                _re.fullmatch(r'"r[bt]?"',
                                              args[mode_i]))
                if name in ("open", "openat"):
                    # 只认字面 O_RDONLY(|只读修饰)；变量 flags、
                    # O_CREAT 等写标志、表达式全污染。
                    args = _call_args(seg_str, seg_code, pos)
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
                        or name in ("fopen", "freopen",
                                    "open", "openat"))

            def _effect_sets(text):
                code = _strip_c(text, False)
                code_str = _strip_c(text, True)
                problems = []
                funcs = {}
                for m in _re.finditer(
                        r"(?m)^(?:static\s+)?(?:inline\s+)?"
                        r"[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*"
                        r"\((?:[^;{}]*)\)\s*\{", code):
                    if any(a <= m.start() < b
                           for a, b in funcs.values()):
                        continue  # 函数体内匹配不是新函数定义
                    close_i = _match_delim(code, m.end() - 1,
                                           "{", "}")
                    funcs[m.group(1)] = (m.start(), close_i + 1)
                if "dispatch_request" not in funcs:
                    return set(), set(), set(), set(), \
                        ["dispatch_request 未找到"]
                # 调用边 + 回调引用边 + 原语/未登记污染。
                edges, tainted = {}, set()
                for fname, (a, b) in funcs.items():
                    body, body_str = code[a:b], code_str[a:b]
                    es = set()
                    for cm in _re.finditer(r"\b([A-Za-z_]\w*)\s*\(",
                                           body):
                        cname = cm.group(1)
                        if cname == fname:
                            continue
                        if cname in funcs:
                            es.add(cname)
                        elif _is_primitive(cname, body_str, body,
                                           cm.start()):
                            tainted.add(fname)
                        elif not _is_safe_external(cname):
                            tainted.add(fname)
                    # 回调边：引用本文件函数名即建边（传参、
                    # 取址、存表），不要求是调用形态。
                    for rm in _re.finditer(r"\b([A-Za-z_]\w*)\b",
                                           body):
                        rname = rm.group(1)
                        if rname in funcs and rname != fname:
                            es.add(rname)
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
                    if j < len(dbody) and dbody[j] == "{":
                        body_end = _match_delim(
                            dbody, j, "{", "}") + 1
                    else:
                        semi = dbody.find(";", j)
                        body_end = semi + 1 if semi >= 0 \
                            else len(dbody)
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
                        if e < len(dbody) and dbody[e] == "{":
                            else_span = (e, _match_delim(
                                dbody, e, "{", "}") + 1)
                        else:
                            semi = dbody.find(";", e)
                            else_span = (e, semi + 1
                                         if semi >= 0
                                         else len(dbody))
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
                for lm in _re.finditer(
                        r'strcmp\(path,\s*"([^"]+)"\)', dbody_str):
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
                for lm in _re.finditer(r"strcmp\(path,", dbody):
                    if not _re.match(r'strcmp\(path,\s*"',
                                     dbody_str[lm.start():]):
                        problems.append("dispatch 非字面 path 比较")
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
                    def _seg_effect(s, e):
                        seg, seg_str = dbody[s:e], dbody_str[s:e]
                        for cm in _re.finditer(
                                r"\b([A-Za-z_]\w*)\s*\(", seg):
                            cname = cm.group(1)
                            if cname in tainted or _is_primitive(
                                    cname, seg_str, seg,
                                    cm.start()) or (
                                    cname not in funcs
                                    and not _is_safe_external(
                                        cname)):
                                return True
                        # 回调边：引用污染函数名即副作用。
                        return any(rm.group(1) in tainted
                                   for rm in _re.finditer(
                                       r"\b([A-Za-z_]\w*)\b", seg))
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
                # bool 中转赋值 RHS 副作用归其路径。
                for bm in _re.finditer(
                        r"\b(?:bool\s+)?([A-Za-z_]\w*)\s*=\s*([^;]*);",
                        dbody_str):
                    ps = set(_re.findall(
                        r'strcmp\(path,\s*"([^"]+)"\)',
                        bm.group(2)))
                    if not ps:
                        continue
                    seg, seg_str = (dbody[bm.start():bm.end()],
                                    dbody_str[bm.start():bm.end()])
                    hit = any(
                        cm.group(1) in tainted or _is_primitive(
                            cm.group(1), seg_str, seg, cm.start())
                        or (cm.group(1) not in funcs
                            and not _is_safe_external(cm.group(1)))
                        for cm in _re.finditer(
                            r"\b([A-Za-z_]\w*)\s*\(", seg)
                        if cm.group(1) != "strcmp")
                    if hit:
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
            _lit_all = set(_re.findall(
                r'strcmp\(path,\s*"(/api/[^"]+)"\)',
                _src[_src.index("static bool dispatch_request"):]))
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