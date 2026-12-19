#!/usr/bin/env python3
"""F3/F4 真 DOM 集成探针（无头 Chromium，真执行 app.js）。

静态服仓库根 + Playwright route 拦截全部 /api/*（mock 绕过验证，
非真数据验收；副作用 POST 只打拦截器，不触真后端）。
覆盖：refresh 判定链（部分形状禁启）、init_from ghost 拒绝、
执行 {error} 不报成功、POST 断网结果未知禁重复+刷新恢复、
acceptConfirm 防双发、焦点陷阱/Esc/回焦、关框停轮询。
跑法：python3 tests/flowboard_ops_perf_probe.py
"""
import functools, glob, http.server, json, os, pathlib, sys, threading

ROOT = pathlib.Path(__file__).resolve().parents[1]
state = {
    "train_status": {"models": []},          # 部分形状：应判查询失败
    "train_status_code": 200,
    "ops_status": {"ok": True, "jobs": {
        "bag_replay": {"running": False, "log_tail": []},
        "learning_loop": {"running": False, "log_tail": []}}},
    "train_start": ("json", {"error": "boom"}),
    "counts": {},
}
fails = []
def check(name, cond):
    print(("PASS " if cond else "FAIL ") + name, flush=True)
    if not cond: fails.append(name)

def main():
    class Quiet(http.server.SimpleHTTPRequestHandler):
        def log_message(self, *a): pass
    handler = functools.partial(Quiet, directory=str(ROOT))
    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    port = srv.server_address[1]
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    from playwright.sync_api import sync_playwright
    with sync_playwright() as pw:
        exe = os.environ.get("FLOWBOARD_CHROMIUM") or next(iter(sorted(
            glob.glob(str(pathlib.Path.home() /
                ".cache/ms-playwright/chromium_headless_shell-*/chrome-headless-shell-linux64/chrome-headless-shell")),
            reverse=True)), None)
        browser = pw.chromium.launch(args=["--no-sandbox"],
                                     **({"executable_path": exe} if exe else {}))
        page = browser.new_page(viewport={"width": 1400, "height": 900})
        page.set_default_timeout(60000)
        page.on("pageerror", lambda e: print("PAGEERROR", e, flush=True))

        def route(r):
            url = r.request.url
            key = url.split("/api/")[-1].split("?")[0]
            state["counts"][key] = state["counts"].get(key, 0) + 1
            if key == "training/status":
                r.fulfill(status=state["train_status_code"], content_type="application/json",
                          body=json.dumps(state["train_status"]))
            elif key == "ops/status":
                r.fulfill(status=200, content_type="application/json",
                          body=json.dumps(state["ops_status"]))
            elif key == "training/start":
                kind, payload = state["train_start"]
                if kind == "abort":
                    r.abort("connectionreset")
                else:
                    r.fulfill(status=200, content_type="application/json",
                              body=json.dumps(payload))
            elif key == "stream":
                r.abort("connectionrefused")
            elif key == "topology":
                r.fulfill(status=200, content_type="application/json",
                          body=json.dumps({"nodes": [], "metrics": {}}))
            else:
                r.fulfill(status=200, content_type="application/json", body="{}")
        page.route("**/api/**", route)
        page.goto(f"http://127.0.0.1:{port}/tools/flowboard/index.html",
                  wait_until="domcontentloaded", timeout=90000)
        for _ in range(60):
            if page.evaluate("!!(window.flowboard && flowboard.openTrainingModal)"):
                break
            page.wait_for_timeout(2000)
        else:
            raise RuntimeError("flowboard 未就绪（120s）")
        page.wait_for_timeout(800)

        # 1) 部分形状 {models:[]} -> 查询失败禁启，瓷砖收敛
        page.evaluate("flowboard.switchWorkspace('operate')")
        page.evaluate("flowboard.openTrainingModal()")
        page.wait_for_timeout(600)
        check("partial-shape start disabled",
              page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        check("partial-shape modal state failed",
              "查询失败" in page.inner_text("#train-modal-state"))
        check("tile converged short",
              page.inner_text("#ops-tile-training").strip() == "— 见任务状态")

        # 2) 合法空闲 -> 可启；init ghost 拒绝不发 POST
        state["train_status"] = {"job": {"running": False, "log_tail": []},
                                 "models": [{"name": "m0", "backend": "torch"}]}
        page.evaluate("flowboard.refreshTrainingStatus()")
        for _ in range(30):
            if not page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(1000)
        check("valid idle start enabled",
              not page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        page.evaluate("""() => { const s=document.getElementById('train-init');
            const o=document.createElement('option'); o.value='ghost'; o.textContent='ghost';
            s.appendChild(o); s.value='ghost';
            document.getElementById('train-name').value='probe_m'; }""")
        page.click("#train-start-btn")
        page.wait_for_timeout(300)
        check("init ghost form error, no confirm",
              page.eval_on_selector("#train-confirm", "e => e.hidden") and
              not page.eval_on_selector("#train-form-error", "e => e.hidden"))
        check("init ghost no POST", state["counts"].get("training/start", 0) == 0)

        # 3) 执行 {error} 不报成功
        page.evaluate("document.getElementById('train-init').value=''")
        page.click("#train-start-btn")
        page.wait_for_timeout(300)
        check("confirm gate opens", not page.eval_on_selector("#train-confirm", "e => e.hidden"))
        check("confirm default focus cancel",
              page.evaluate("document.activeElement.id") == "train-confirm-cancel")
        page.click("#train-confirm-ok")
        page.wait_for_timeout(700)
        toast = page.inner_text("#toast")
        check("exec {error} no success toast", "已启动" not in toast and "失败" in toast)
        check("exec {error} POST once", state["counts"].get("training/start", 0) == 1)
        check("acceptConfirm refocus start btn",
              page.evaluate("document.activeElement.id") == "train-start-btn")

        # 4) POST 断网 -> 结果未知禁重复；状态也失败时保持禁用，恢复后刷新解禁
        state["train_start"] = ("abort", None)
        state["train_status_code"] = 500
        state["train_status"] = {"ok": False, "error": "down"}
        page.click("#train-start-btn"); page.wait_for_timeout(300)
        page.click("#train-confirm-ok"); page.wait_for_timeout(900)
        check("unknown outcome toast", "结果未知" in page.inner_text("#toast"))
        check("unknown outcome start disabled",
              page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        state["train_status_code"] = 200
        state["train_status"] = {"job": {"running": False, "log_tail": []},
                                 "models": [{"name": "m0", "backend": "torch"}]}
        page.evaluate("flowboard.refreshTrainingStatus()")
        for _ in range(30):
            if not page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(1000)
        check("refresh confirms and re-enables",
              not page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        page.keyboard.press("Escape"); page.wait_for_timeout(300)
        check("esc closes training modal",
              not page.eval_on_selector("#training-modal", "e => e.classList.contains('show')"))

        # 5) 焦点陷阱 + summary 可达 + 关框停轮询（ops）
        page.evaluate("flowboard.openOpsModal()")
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(1000)
        page.mouse.click(30, 30)  # 遮罩外? 左上角遮罩点击应关闭——改点框内空白
        page.wait_for_timeout(300)
        if not page.eval_on_selector("#ops-modal", "e => e.classList.contains('show')"):
            page.evaluate("flowboard.openOpsModal()"); page.wait_for_timeout(500)
        page.evaluate("document.querySelector('#ops-modal .modal-body').click()")
        page.keyboard.press("Tab"); page.wait_for_timeout(200)
        check("focus trap pulls back inside",
              page.evaluate("document.getElementById('ops-modal').contains(document.activeElement)"))
        # acceptConfirm 防双发：页面内 fetch mock 延迟（明示绕过）
        page.evaluate("""() => { window.__opsPosts = 0; const orig = window.fetch;
            window.fetch = (u, o) => { if (String(u).includes('/api/ops/run')) {
              window.__opsPosts++;
              return new Promise(res => setTimeout(() => res(new Response(
                JSON.stringify({ok:true,message:'ok'}), {status:200,
                headers:{'Content-Type':'application/json'}})), 700)); }
              return orig(u, o); };
            document.getElementById('ops-bag-path').value = '/tmp/demo.bag'; }""")
        page.click("#ops-bag-start-btn"); page.wait_for_timeout(300)
        page.evaluate("flowboard.acceptConfirm('ops'); flowboard.acceptConfirm('ops'); flowboard.acceptConfirm('ops')")
        page.wait_for_timeout(1200)
        check("acceptConfirm triple-click one POST",
              page.evaluate("window.__opsPosts") == 1)
        page.keyboard.press("Escape"); page.wait_for_timeout(300)
        check("esc closes ops modal",
              not page.eval_on_selector("#ops-modal", "e => e.classList.contains('show')"))
        page.evaluate("flowboard.switchWorkspace('observe')")
        page.wait_for_timeout(500)
        c1 = state["counts"].get("ops/status", 0)
        t1 = state["counts"].get("training/status", 0)
        page.wait_for_timeout(4600)
        check("close stops ops polling", state["counts"].get("ops/status", 0) == c1)
        check("close stops training polling", state["counts"].get("training/status", 0) == t1)
        browser.close()
    srv.shutdown()
    print(f"probe done: {len(fails)} fail")
    return 1 if fails else 0

if __name__ == "__main__":
    sys.exit(main())
