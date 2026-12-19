#!/usr/bin/env python3
"""flowboard_shell_dom_smoke.py — F0-C1 壳层 DOM 行为冒烟（R1 固化进门禁）

静态服务本仓根目录（loopback 临时端口，用完关闭），无头 Chromium 验证：
  1. 900×700 开抽屉 → 焦点落关闭钮、main inert、Tab 不出界、
     Esc 关闭 → 焦点回菜单钮；
  2. 1920 折叠 rail → 图标栏可见、偏好 localStorage 持久化、刷新仍 rail；
  3. 镜像 pill 与侧栏 pill 同文案/类名（miniVisible 口径：rail/drawer 可见）。

playwright 不可用时打印 UNVERIFIED 并退出 2（R2：SKIP 不假绿）；
确需本地跳过须显式 FLOWBOARD_SMOKE_ALLOW_SKIP=1，此时仍打印 UNVERIFIED。
跑法：python3 tests/flowboard_shell_dom_smoke.py
"""
import functools
import http.server
import os
import pathlib
import socket
import sys
import threading

ROOT = pathlib.Path(__file__).resolve().parent.parent
PASS = FAIL = 0


def check(name, cond, detail=""):
    global PASS, FAIL
    if cond:
        PASS += 1
        print(f"  PASS  {name}")
    else:
        FAIL += 1
        print(f"  FAIL  {name} {detail}")


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def main():
    try:
        from playwright.sync_api import sync_playwright
    except ImportError:
        print("UNVERIFIED flowboard_shell_dom_smoke: playwright 未安装，DOM 冒烟未验")
        return 0 if os.environ.get("FLOWBOARD_SMOKE_ALLOW_SKIP") == "1" else 2

    port = free_port()
    class Quiet(http.server.SimpleHTTPRequestHandler):
        def log_message(self, *a):
            pass
    handler = functools.partial(Quiet, directory=str(ROOT))
    httpd = http.server.ThreadingHTTPServer(("127.0.0.1", port), handler)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{port}/tools/flowboard/index.html"
    try:
        with sync_playwright() as pw:
            # playwright 包版本与浏览器缓存可能错位：优先默认，缺失时找已有 headless shell
            try:
                browser = pw.chromium.launch(args=["--use-gl=swiftshader"])
            except Exception:
                import glob
                cands = sorted(glob.glob(str(pathlib.Path.home()
                    / ".cache/ms-playwright/chromium_headless_shell-*/chrome-headless-shell-linux64/chrome-headless-shell")))
                if not cands:
                    print("UNVERIFIED flowboard_shell_dom_smoke: 无可用 chromium，DOM 冒烟未验")
                    return 0 if os.environ.get("FLOWBOARD_SMOKE_ALLOW_SKIP") == "1" else 2
                browser = pw.chromium.launch(executable_path=cands[-1],
                                             args=["--use-gl=swiftshader"])
            page = browser.new_page(viewport={"width": 900, "height": 700})
            page.set_default_timeout(20000)
            errors = []
            page.on("pageerror", lambda e: errors.append(str(e)))
            page.goto(url, wait_until="domcontentloaded")
            page.wait_for_timeout(2500)

            mode = page.evaluate("document.documentElement.dataset.sidebar")
            check("900 抽屉态", mode == "drawer", mode)
            page.evaluate("document.getElementById('sidebar-toggle').click()")
            page.wait_for_timeout(450)
            state = page.evaluate("""() => ({
              open: document.body.classList.contains('drawer-open'),
              focus: document.activeElement && document.activeElement.id,
              mainInert: document.getElementById('main').inert,
            })""")
            check("开抽屉焦点落关闭钮", state["open"] and state["focus"] == "sidebar-close", str(state))
            check("抽屉打开 main inert（焦点陷阱）", state["mainInert"] is True, str(state))
            # Tab 多次不出侧栏
            escaped = False
            for _ in range(30):
                page.keyboard.press("Tab")
                inside = page.evaluate(
                    "document.getElementById('sidebar').contains(document.activeElement)")
                if not inside:
                    escaped = True
                    break
            check("Tab 30 次不出抽屉", not escaped)
            # Shift+Tab 反向同样不出界（R2）
            escaped_rev = False
            for _ in range(30):
                page.keyboard.press("Shift+Tab")
                inside = page.evaluate(
                    "document.getElementById('sidebar').contains(document.activeElement)")
                if not inside:
                    escaped_rev = True
                    break
            check("Shift+Tab 30 次不出抽屉（反向陷阱）", not escaped_rev)
            pref = page.evaluate("localStorage.getItem('flowboard_sidebar_collapsed')")
            check("抽屉 toggle 不写折叠偏好", pref is None, str(pref))
            page.keyboard.press("Escape")
            page.wait_for_timeout(350)
            state = page.evaluate("""() => ({
              open: document.body.classList.contains('drawer-open'),
              focus: document.activeElement && document.activeElement.id,
              mainInert: document.getElementById('main').inert,
            })""")
            check("Esc 关抽屉焦点回菜单钮",
                  not state["open"] and state["focus"] == "sidebar-toggle"
                  and state["mainInert"] is False, str(state))

            # 镜像 pill 口径：drawer 下可见且与侧栏 pill 同文案
            pill = page.evaluate("""() => {
              const a = document.getElementById('conn-dot');
              const b = document.getElementById('conn-dot-mini');
              return {sameText: a.textContent === b.textContent,
                      miniVisible: getComputedStyle(b).display !== 'none',
                      aCls: a.className, bCls: b.className};
            }""")
            check("镜像 pill 同文案且 drawer 可见",
                  pill["sameText"] and pill["miniVisible"], str(pill))

            # rail 持久化
            page.set_viewport_size({"width": 1920, "height": 1080})
            page.wait_for_timeout(600)
            page.evaluate("document.getElementById('sidebar-toggle').click()")
            page.wait_for_timeout(500)
            rail = page.evaluate("""() => ({
              mode: document.documentElement.dataset.sidebar,
              pref: localStorage.getItem('flowboard_sidebar_collapsed'),
              railNavVisible: getComputedStyle(document.getElementById('rail-nav')).display !== 'none',
              railButtons: document.querySelectorAll('#rail-nav .rail-btn').length,
              dotCls: document.getElementById('rail-dot').className,
            })""")
            check("1920 折叠 rail 图标栏可见",
                  rail["mode"] == "rail" and rail["railNavVisible"]
                  and rail["railButtons"] >= 6, str(rail))
            check("rail 偏好持久化", rail["pref"] == "1", str(rail))
            page.reload(wait_until="domcontentloaded")
            page.wait_for_timeout(2000)
            mode2 = page.evaluate("document.documentElement.dataset.sidebar")
            check("刷新后仍 rail（FOUC 预置+持久化）", mode2 == "rail", mode2)
            check("pageerror 为 0", not errors, "; ".join(errors[:3]))
            browser.close()
    finally:
        httpd.shutdown()
    print(f"\n--- 结果: {PASS} pass, {FAIL} fail ---")
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
