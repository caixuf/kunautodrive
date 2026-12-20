#!/usr/bin/env python3
"""F3/F4 真 DOM 集成探针（无头 Chromium，真执行 app.js）。

静态服仓库根 + Playwright route 拦截全部 /api/*（mock 绕过验证，
非真数据验收；副作用 POST 只打拦截器，不触真后端）。
覆盖：refresh 判定链（部分形状禁启）、init_from ghost 拒绝、
R5 POST 200 含糊形状（{}/null/[]/"ok"/{"ok":123}）训练/ops
各例标未知禁重提+刷新解禁、确认执行前 running/idle 复检、
sysmon 整体消失断点+本段平均、C1 断连存活灰/离线红、
执行 {error}/{message:failed} 不报成功、POST 断网/502 结果未知
禁重复（promote/stop/bag_info/handler 层）+刷新恢复、旧 GET
快照不解除未知、POST body 无 status_unknown、F4 静默断流断点
与 sysmon 异常明示、acceptConfirm 防双发、焦点陷阱/Esc/回焦、
R7 跨任务旧 error 互毒判未知、rejected 刷新防旧快照、
bag_info info.error 不报成功且 info 渲染。R8 bag_info 双字段
并存都校验都渲染、HTTP 非 2xx 带 info.error 回带、空对象
明示为空、人话摘要+展开全文长字段截断、互毒文案注明
另一任务旧错误。关框停轮询。pageerror 计 fail。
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
    "train_promote": ("json", {"ok": True}),
    "ops_run": ("json", {"ok": True, "message": "ok"}),
    "ops_status_code": 200,
    "counts": {},
    "bodies": [],
    "hold_train_status": 0,
    "train_down_on_post": False, "ops_down_on_post": False,
    "held": [],
}
fails = []
def check(name, cond):
    print(("PASS " if cond else "FAIL ") + name, flush=True)
    if not cond: fails.append(name)

def click(page, sel):
    """真点击，但不被 Playwright actionability 的 stable 检查拖死。

    CI 软件渲染下 3D 场景持续占主线程，rAF 饥饿时 page.click 会在
    "visible, enabled and stable" 等满 60s 超时（本地同探针全过，
    CI 两次分别死在 #ops-bag-start-btn / #ops-confirm-ok）。
    先以 interval 轮询（不依赖 rAF）断言元素存在、未 disabled、
    有可见盒子——禁用/隐藏仍会 fail，不掩盖状态 bug；再真点击，
    仅 actionability 超时才降级 DOM click 并打印 DIAG 留痕。
    """
    page.wait_for_function(
        """sel => { const e = document.querySelector(sel);
            if (!e || e.disabled) return false;
            const r = e.getBoundingClientRect();
            const cs = getComputedStyle(e);
            return r.width > 0 && r.height > 0 &&
                cs.visibility !== 'hidden' && cs.display !== 'none'; }""",
        arg=sel, timeout=30000, polling=100)
    try:
        page.click(sel, timeout=6000)
    except Exception as ex:
        print(f"DIAG click actionability fallback {sel}: "
              f"{type(ex).__name__}", flush=True)
        page.eval_on_selector(
            sel, "e => { e.scrollIntoView({block: 'center'}); e.click(); }")

def latest_toast(page):
    """合并波：toast 收敛 diag toast-stack（多条并存+去重计数），
    读观察器记录的最新一条触发文案（等价旧 #toast 单槽最后写入）。"""
    return page.evaluate(
        "() => { if (window.__toasts && window.__toasts.length)"
        " return window.__toasts[window.__toasts.length - 1];"
        " const m = document.querySelectorAll('#toast-stack .diag-toast-msg');"
        " return m.length ? m[0].textContent : ''; }")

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
        pageerrors = []
        def on_pageerror(e):
            pageerrors.append(str(e))
            print("PAGEERROR", e, flush=True)
        page.on("pageerror", on_pageerror)

        def route(r):
            url = r.request.url
            key = url.split("/api/")[-1].split("?")[0]
            state["counts"][key] = state["counts"].get(key, 0) + 1
            if r.request.method == "POST":
                try: state["bodies"].append((key, r.request.post_data or ""))
                except Exception: pass
            if key == "training/status":
                if state["hold_train_status"] > 0:
                    state["hold_train_status"] -= 1
                    ev = threading.Event()
                    state["held"].append(ev)
                    ev.wait(timeout=30)
                r.fulfill(status=state["train_status_code"], content_type="application/json",
                          body=json.dumps(state["train_status"]))
            elif key == "ops/status":
                r.fulfill(status=state["ops_status_code"], content_type="application/json",
                          body=json.dumps(state["ops_status"] if state["ops_status_code"] == 200
                                          else {"ok": False, "error": "down"}))
            elif key == "training/start":
                if state["train_down_on_post"]: state["train_status_code"] = 500
                kind, payload = state["train_start"]
                if kind == "abort":
                    r.abort("connectionreset")
                elif kind == "raw":
                    r.fulfill(status=200, content_type="application/json", body=payload)
                else:
                    r.fulfill(status=200, content_type="application/json",
                              body=json.dumps(payload))
            elif key in ("training/promote", "ops/run"):
                if key == "ops/run" and state.get("ops_status_on_run"):
                    state["ops_status"] = state.pop("ops_status_on_run")
                if key == "ops/run" and state["ops_down_on_post"]:
                    state["ops_status_code"] = 500
                if key == "training/promote" and state["train_down_on_post"]:
                    state["train_status_code"] = 500
                kind, payload = state["train_promote" if key == "training/promote" else "ops_run"]
                if kind == "abort":
                    r.abort("connectionreset")
                elif kind == "gateway":
                    r.fulfill(status=502, content_type="text/html", body="<html>Bad Gateway</html>")
                elif kind == "http":
                    code, payload = payload
                    r.fulfill(status=code, content_type="application/json",
                              body=json.dumps(payload))
                elif kind == "raw":
                    r.fulfill(status=200, content_type="application/json", body=payload)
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
            page.wait_for_timeout(1000)
        else:
            raise RuntimeError("flowboard 未就绪（120s）")
        page.wait_for_timeout(800)
        # 合并波：toast 收敛 diag toast-stack，观察最新一条 .diag-toast-msg
        page.evaluate("""() => { window.__toasts = []; window.__toastSeen = {};
            const scan = (init) => {
              const cur = {};
              document.querySelectorAll('#toast-stack .diag-toast').forEach(el => {
                const msg = el.querySelector('.diag-toast-msg');
                const cnt = el.querySelector('.diag-count');
                if (!msg) return;
                const t = msg.textContent;
                const c = cnt ? cnt.textContent : '';
                cur[t] = c;
                if (!init && t && window.__toastSeen[t] !== c) window.__toasts.push(t);
              });
              window.__toastSeen = cur;
            };
            scan(true);
            new MutationObserver(() => scan(false))
              .observe(document.getElementById('toast-stack'),
                {childList: true, characterData: true, subtree: true}); }""")

        # 1) 部分形状 {models:[]} -> 查询失败禁启，瓷砖收敛
        page.evaluate("flowboard.switchWorkspace('operate')")
        page.evaluate("flowboard.openTrainingModal()")
        page.wait_for_timeout(600)
        check("partial-shape start disabled",
              page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        check("partial-shape modal state failed",
              "查询失败" in page.inner_text("#train-modal-state"))
        check("R6 C2 failure title task-model unknown caliber",
              "任务模型：未知" in page.inner_text("#train-modal-state"))
        check("R6 sidebar train disabled+desaturated when status unknown",
              page.eval_on_selector("#sidebar-train-btn", "e => e.disabled") and
              "saturate(0.15)" in page.eval_on_selector(
                  "#sidebar-train-btn", "e => getComputedStyle(e).filter"))
        check("tile converged short",
              page.inner_text("#ops-tile-training").strip() == "— 见任务状态")

        # 2) 合法空闲 -> 可启；init ghost 拒绝不发 POST
        state["train_status"] = {"job": {"running": False, "log_tail": []},
                                 "models": [{"name": "m0", "backend": "torch"}]}
        page.evaluate("flowboard.refreshTrainingStatus()")
        for _ in range(30):
            if not page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("valid idle start enabled",
              not page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        check("R6 sidebar train enabled when known idle",
              not page.eval_on_selector("#sidebar-train-btn", "e => e.disabled"))
        page.evaluate("""() => { const s=document.getElementById('train-init');
            const o=document.createElement('option'); o.value='ghost'; o.textContent='ghost';
            s.appendChild(o); s.value='ghost';
            document.getElementById('train-name').value='probe_m'; }""")
        click(page, "#train-start-btn")
        page.wait_for_timeout(300)
        check("init ghost form error, no confirm",
              page.eval_on_selector("#train-confirm", "e => e.hidden") and
              not page.eval_on_selector("#train-form-error", "e => e.hidden"))
        check("init ghost no POST", state["counts"].get("training/start", 0) == 0)

        # 3) 执行 {error} 不报成功
        page.evaluate("document.getElementById('train-init').value=''")
        click(page, "#train-start-btn")
        page.wait_for_timeout(300)
        check("confirm gate opens", not page.eval_on_selector("#train-confirm", "e => e.hidden"))
        check("confirm default focus cancel",
              page.evaluate("document.activeElement.id") == "train-confirm-cancel")
        click(page, "#train-confirm-ok")
        page.wait_for_timeout(700)
        toast = latest_toast(page)
        check("exec {error} no success toast", "已启动" not in toast and "失败" in toast)
        check("exec {error} POST once", state["counts"].get("training/start", 0) == 1)
        check("acceptConfirm refocus start btn",
              page.evaluate("document.activeElement.id") == "train-start-btn")

        # 4) POST 断网 -> 结果未知禁重复；状态也失败时保持禁用，恢复后刷新解禁
        state["train_start"] = ("abort", None)
        click(page, "#train-start-btn"); page.wait_for_timeout(300)
        state["train_down_on_post"] = True
        click(page, "#train-confirm-ok")
        for _ in range(30):
            if any("结果未知" in t for t in page.evaluate("window.__toasts")): break
            page.wait_for_timeout(300)
        check("unknown outcome toast",
              any("结果未知" in t for t in page.evaluate("window.__toasts")))
        check("unknown outcome start disabled",
              page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        state["train_down_on_post"] = False
        state["train_status_code"] = 200
        state["train_status"] = {"job": {"running": False, "log_tail": []},
                                 "models": [{"name": "m0", "backend": "torch"}]}
        page.evaluate("flowboard.refreshTrainingStatus()")
        for _ in range(30):
            if not page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("refresh confirms and re-enables",
              not page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        page.keyboard.press("Escape"); page.wait_for_timeout(300)
        check("esc closes training modal",
              not page.eval_on_selector("#training-modal", "e => e.classList.contains('show')"))

        # 4b) R4 执行绕过负例：{message:failed} 不报成功且标未知待刷新
        page.evaluate("flowboard.openTrainingModal()"); page.wait_for_timeout(600)
        state["train_start"] = ("json", {"message": "failed to start"})
        click(page, "#train-start-btn"); page.wait_for_timeout(300)
        click(page, "#train-confirm-ok"); page.wait_for_timeout(900)
        check("exec {message:failed} no success toast",
              "已启动" not in latest_toast(page))
        for _ in range(30):
            if not page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("ambiguous exec refresh re-enables",
              not page.eval_on_selector("#train-start-btn", "e => e.disabled"))

        # 4c) R4 promote 未知/状态未知全覆盖（按钮+handler）
        state["train_status"] = {"job": {"running": False, "log_tail": []},
            "models": [{"name": "m0", "backend": "torch", "promotable": True}]}
        page.evaluate("flowboard.refreshTrainingStatus()"); page.wait_for_timeout(800)
        check("promote btn enabled when known",
              page.eval_on_selector(".promote-btn", "e => !e.disabled"))
        state["train_promote"] = ("abort", None)
        page.eval_on_selector(".promote-btn", "e => e.click()"); page.wait_for_timeout(300)
        check("promote confirm opens", not page.eval_on_selector("#train-confirm", "e => e.hidden"))
        state["train_down_on_post"] = True
        click(page, "#train-confirm-ok")
        for _ in range(30):
            if any("模型上线结果未知" in t for t in page.evaluate("window.__toasts")): break
            page.wait_for_timeout(300)
        check("promote unknown disables promote+start",
              page.eval_on_selector(".promote-btn", "e => e.disabled") and
              page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        page.evaluate("flowboard.promoteTrainingModel('m0')"); page.wait_for_timeout(300)
        check("promote handler guard no confirm when unknown",
              page.eval_on_selector("#train-confirm", "e => e.hidden"))
        state["train_down_on_post"] = False
        state["train_status_code"] = 200
        state["train_status"] = {"job": {"running": False, "log_tail": []},
            "models": [{"name": "m0", "backend": "torch", "promotable": True}]}
        page.evaluate("flowboard.refreshTrainingStatus()")
        for _ in range(30):
            if not page.eval_on_selector(".promote-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("promote refresh re-enables",
              not page.eval_on_selector(".promote-btn", "e => e.disabled"))
        state["train_status_code"] = 500
        state["train_status"] = {"ok": False, "error": "down"}
        page.evaluate("flowboard.refreshTrainingStatus()")
        for _ in range(30):
            if page.eval_on_selector(".promote-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("status unknown disables promote",
              page.eval_on_selector(".promote-btn", "e => e.disabled"))
        n_promote = state["counts"].get("training/promote", 0)
        page.evaluate("flowboard.promoteTrainingModel('m0')"); page.wait_for_timeout(300)
        check("status unknown promote handler no POST",
              state["counts"].get("training/promote", 0) == n_promote and
              page.eval_on_selector("#train-confirm", "e => e.hidden"))
        state["train_status_code"] = 200
        state["train_status"] = {"job": {"running": False, "log_tail": []},
            "models": [{"name": "m0", "backend": "torch", "promotable": True}]}
        page.evaluate("flowboard.refreshTrainingStatus()"); page.wait_for_timeout(800)
        page.keyboard.press("Escape"); page.wait_for_timeout(300)

        # 4d) R4 旧 GET 快照不解除未知：页面内 fetch mock 控制
        # status promise（明示绕过；route 阻塞会卡 Playwright 事件循环）
        page.evaluate("flowboard.openTrainingModal()"); page.wait_for_timeout(600)
        page.evaluate("""() => { window.__origFetch = window.fetch;
            window.__heldStatus = [];
            window.fetch = (u, o) => {
              const url = String(u);
              if (url.includes('/api/training/status')) {
                return new Promise(res => window.__heldStatus.push(res));
              }
              if (url.includes('/api/training/start')) {
                return Promise.reject(new TypeError('Failed to fetch'));
              }
              return window.__origFetch(u, o);
            };
            void flowboard.refreshTrainingStatus(); }""")
        page.wait_for_timeout(500)
        check("old status GET held", page.evaluate("window.__heldStatus.length") >= 1)
        click(page, "#train-start-btn"); page.wait_for_timeout(300)
        click(page, "#train-confirm-ok"); page.wait_for_timeout(900)
        check("unknown forces new status GET (not dedup old)",
              page.evaluate("window.__heldStatus.length") >= 2)
        check("unknown start disabled while held",
              page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        page.evaluate("""() => { const r = window.__heldStatus.shift();
            r(new Response(JSON.stringify({job:{running:false,log_tail:[]},
              models:[{name:'m0',backend:'torch',promotable:true}]}),
              {status:200, headers:{'Content-Type':'application/json'}})); }""")
        page.wait_for_timeout(900)
        check("old snapshot does not clear unknown",
              page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        page.evaluate("""() => { window.__heldStatus.splice(0).forEach(r =>
            r(new Response(JSON.stringify({job:{running:false,log_tail:[]},
              models:[{name:'m0',backend:'torch',promotable:true}]}),
              {status:200, headers:{'Content-Type':'application/json'}})));
            window.fetch = window.__origFetch; }""")
        for _ in range(30):
            if not page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("fresh confirm clears unknown",
              not page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        page.keyboard.press("Escape"); page.wait_for_timeout(300)

        # 4e) R4 ops 未知全覆盖：502 网关标未知，stop/bag_info/handler 全禁
        page.evaluate("flowboard.openOpsModal()")
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        page.evaluate("document.getElementById('ops-bag-path').value='/tmp/demo.bag'")
        state["ops_run"] = ("gateway", None)
        click(page, "#ops-bag-start-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        state["ops_down_on_post"] = True
        nt0 = len(page.evaluate("window.__toasts"))
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            ts = page.evaluate("window.__toasts")
            if len(ts) > nt0 and any("结果未知" in t for t in ts[nt0:]) and \
               all(page.eval_on_selector(sel, "e => e.disabled") for sel in
                   ["#ops-bag-start-btn", "#ops-bag-stop-btn", "#ops-bag-info-btn",
                    "#ops-eval-start-btn", "#ops-loop-start-btn", "#ops-loop-stop-btn"]):
                break
            page.wait_for_timeout(300)
        print("DIAG ops502 counts", state["counts"].get("ops/run"),
              "toast", latest_toast(page),
              "disabled", [page.eval_on_selector(sel, "e => e.disabled") for sel in
                  ["#ops-bag-start-btn", "#ops-bag-stop-btn", "#ops-bag-info-btn",
                   "#ops-eval-start-btn", "#ops-loop-start-btn", "#ops-loop-stop-btn"]],
              "confirmHidden", page.eval_on_selector("#ops-confirm", "e => e.hidden"),
              "output", page.inner_text("#ops-output")[:120], flush=True)
        check("ops 502 unknown disables start/stop/bag_info/eval/loop",
              all(page.eval_on_selector(sel, "e => e.disabled") for sel in
                  ["#ops-bag-start-btn", "#ops-bag-stop-btn", "#ops-bag-info-btn",
                   "#ops-eval-start-btn", "#ops-loop-start-btn", "#ops-loop-stop-btn"]))
        n_ops = state["counts"].get("ops/run", 0)
        page.evaluate("""() => { flowboard.startBagReplay(); flowboard.stopBagReplay();
            flowboard.runBagInfo(); flowboard.startLearningEval();
            flowboard.startLearningFull(); flowboard.stopLearningLoop(); }""")
        page.wait_for_timeout(400)
        check("ops handler guards no confirm no POST when unknown",
              page.eval_on_selector("#ops-confirm", "e => e.hidden") and
              state["counts"].get("ops/run", 0) == n_ops)
        state["ops_down_on_post"] = False
        state["ops_status_code"] = 200
        page.evaluate("flowboard.refreshOpsStatus()")
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("ops refresh re-enables bag_info/start",
              not page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled") and
              not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"))
        # bag_info 含糊响应 {output:ERROR} 不报成功
        state["ops_run"] = ("json", {"output": "ERROR"})
        click(page, "#ops-bag-info-btn"); page.wait_for_timeout(300)
        click(page, "#ops-confirm-ok"); page.wait_for_timeout(900)
        check("bag_info {output:ERROR} no success toast",
              "已返回" not in latest_toast(page))
        page.evaluate("flowboard.refreshOpsStatus()"); page.wait_for_timeout(800)
        page.keyboard.press("Escape"); page.wait_for_timeout(300)


        # 4e2) R5 POST 200 含糊形状：ops 各例标未知禁重提+刷新解禁
        shapes = ["{}", "null", "[]", '"ok"', '{"ok":123}']
        page.evaluate("flowboard.openOpsModal()")
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        page.evaluate("document.getElementById('ops-bag-path').value='/tmp/demo.bag'")
        check("R5 ops scroll hint in footer not scroll flow",
              page.evaluate("!!document.querySelector('#ops-modal .modal-footer .scroll-hint') && !document.querySelector('#ops-modal .modal-body .scroll-hint')"))
        for body in shapes:
            state["ops_run"] = ("raw", body)
            n0 = state["counts"].get("ops/run", 0)
            click(page, "#ops-bag-start-btn")
            for _ in range(30):
                if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
                page.wait_for_timeout(300)
            state["ops_down_on_post"] = True
            nt0 = len(page.evaluate("window.__toasts"))
            click(page, "#ops-confirm-ok")
            for _ in range(100):
                ts = page.evaluate("window.__toasts")
                if len(ts) > nt0 and any("结果未知" in t for t in ts[nt0:]) and \
                   page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled") and \
                   page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled"): break
                page.wait_for_timeout(300)
            check(f"R5 ops shape {body} unknown disables, no success",
                  page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled") and
                  "已受理" not in latest_toast(page))
            page.evaluate("flowboard.startBagReplay(); flowboard.runBagInfo()")
            page.wait_for_timeout(300)
            check(f"R5 ops shape {body} direct handler no 2nd POST",
                  state["counts"].get("ops/run", 0) == n0 + 1 and
                  page.eval_on_selector("#ops-confirm", "e => e.hidden"))
            state["ops_down_on_post"] = False
            state["ops_status_code"] = 200
            page.evaluate("flowboard.refreshOpsStatus()")
            for _ in range(30):
                if not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
                page.wait_for_timeout(300)
            check(f"R5 ops shape {body} refresh re-enables",
                  not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"))
        # R6 ops jobs[x].error：与 ok/running 并存判未知；仅
        # running:false 无 ok 才明确拒绝可重试，不忽略报成功
        state["ops_run"] = ("json", {"ok": True, "jobs": {
            "bag_replay": {"running": True, "error": "boom"},
            "learning_loop": {"running": False}}})
        n0 = state["counts"].get("ops/run", 0)
        click(page, "#ops-bag-start-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        state["ops_down_on_post"] = True
        nt0 = len(page.evaluate("window.__toasts"))
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            ts = page.evaluate("window.__toasts")
            if len(ts) > nt0 and any("结果未知" in t for t in ts[nt0:]) and \
               page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("R6 ops jobs error+ok+running unknown disables, no success",
              page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled") and
              "已受理" not in latest_toast(page))
        page.evaluate("flowboard.startBagReplay()")
        page.wait_for_timeout(300)
        check("R6 ops jobs error direct handler no 2nd POST",
              state["counts"].get("ops/run", 0) == n0 + 1 and
              page.eval_on_selector("#ops-confirm", "e => e.hidden"))
        # toast 不遮 footer 提示：模态框打开时 toast 底边在 footer 之上
        toast_geo = page.evaluate("""() => {
            const t = document.getElementById('toast-stack');
            const d = document.createElement('div'); d.className = 'diag-toast';
            d.textContent = '操作结果未知（可能已执行），正在刷新状态确认；确认前已禁用重复提交';
            t.appendChild(d);
            const tr = t.getBoundingClientRect();
            const fr = document.querySelector('#ops-modal .modal-footer').getBoundingClientRect();
            const body = document.querySelector('#ops-modal .modal-body');
            return { toastBottom: tr.bottom, footerTop: fr.top,
                     snap: getComputedStyle(body).scrollSnapType,
                     mask: getComputedStyle(body).maskImage || '' };
          }""")
        check("R6 toast above modal footer hint, no overlap",
              toast_geo["toastBottom"] <= toast_geo["footerTop"])
        print("DIAG toast_geo", toast_geo, flush=True)
        check("R6 C3 truncation fade, no snap jump",
              toast_geo["snap"] == "none" and
              "linear-gradient" in toast_geo["mask"] and
              ("34px" in toast_geo["mask"] or "transparent" in toast_geo["mask"]))
        state["ops_down_on_post"] = False
        state["ops_status_code"] = 200
        page.evaluate("flowboard.refreshOpsStatus()")
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("R6 ops jobs error refresh re-enables",
              not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"))
        # rejected 口径：running:false + error + 无 ok = 明确拒绝，可重试
        state["ops_run"] = ("json", {"jobs": {
            "bag_replay": {"running": False, "error": "boom"},
            "learning_loop": {"running": False}}})
        click(page, "#ops-bag-start-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        click(page, "#ops-confirm-ok"); page.wait_for_timeout(900)
        check("R6 ops jobs error rejected not unknown, retry allowed",
              "操作失败" in latest_toast(page) and
              not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"))
        page.evaluate("flowboard.startBagReplay()"); page.wait_for_timeout(300)
        check("R6 ops rejected confirm reopens for retry",
              not page.eval_on_selector("#ops-confirm", "e => e.hidden"))
        page.keyboard.press("Escape"); page.wait_for_timeout(300)
        # R7 跨任务旧 error 互毒：bag 在跑 + learning 旧 error，
        # 与 learning 在跑 + bag 旧 error，均判未知禁重提不报成功
        for btn, handler, payload, tag in (
            ("#ops-bag-start-btn", "flowboard.startBagReplay()",
             {"jobs": {"bag_replay": {"running": True},
                       "learning_loop": {"running": False, "error": "old"}}},
             "bag-running+learning-old-error"),
            ("#ops-loop-start-btn", "flowboard.startLearningFull()",
             {"jobs": {"bag_replay": {"running": False, "error": "old"},
                       "learning_loop": {"running": True}}},
             "learning-running+bag-old-error")):
            state["ops_run"] = ("json", payload)
            n0 = state["counts"].get("ops/run", 0)
            click(page, btn)
            for _ in range(30):
                if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
                page.wait_for_timeout(300)
            state["ops_down_on_post"] = True
            nt0 = len(page.evaluate("window.__toasts"))
            click(page, "#ops-confirm-ok")
            for _ in range(100):
                ts = page.evaluate("window.__toasts")
                if len(ts) > nt0 and any("结果未知" in t for t in ts[nt0:]) and \
                   page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled") and \
                   page.eval_on_selector("#ops-loop-start-btn", "e => e.disabled"): break
                page.wait_for_timeout(300)
            check(f"R7/R8 cross-poison {tag} unknown disables, no success, other-task old-error wording",
                  page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled") and
                  "已受理" not in latest_toast(page) and
                  "另一任务的旧错误" in page.inner_text("#ops-output") and
                  "上一轮" in page.inner_text("#ops-output"))
            page.evaluate(handler); page.wait_for_timeout(300)
            check(f"R7 cross-poison {tag} direct handler no 2nd POST",
                  state["counts"].get("ops/run", 0) == n0 + 1 and
                  page.eval_on_selector("#ops-confirm", "e => e.hidden"))
            state["ops_down_on_post"] = False
            state["ops_status_code"] = 200
            page.evaluate("flowboard.refreshOpsStatus()")
            for _ in range(30):
                if not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
                page.wait_for_timeout(300)
            check(f"R7 cross-poison {tag} refresh re-enables",
                  not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"))
        # R7 rejected 也刷新状态防旧快照：POST 时后端状态已变
        # （learning 转 running 带新日志），拒绝后界面须呈现新快照
        state["ops_run"] = ("json", {"jobs": {
            "bag_replay": {"running": False, "error": "boom"},
            "learning_loop": {"running": False}}})
        state["ops_status_on_run"] = {"ok": True, "jobs": {
            "bag_replay": {"running": False, "log_tail": []},
            "learning_loop": {"running": True,
                              "log_tail": ["fresh-after-rejected"]}}}
        ns0 = state["counts"].get("ops/status", 0)
        click(page, "#ops-bag-start-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        nt0 = len(page.evaluate("window.__toasts"))
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            ts = page.evaluate("window.__toasts")
            if len(ts) > nt0 and any("操作失败" in t for t in ts[nt0:]) and \
               "fresh-after-rejected" in page.inner_text("#ops-learning-log"): break
            page.wait_for_timeout(300)
        check("R7 rejected refreshes status, fresh snapshot shown",
              "fresh-after-rejected" in page.inner_text("#ops-learning-log") and
              state["counts"].get("ops/status", 0) > ns0)
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("R7 rejected not unknown, bag retry allowed",
              not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"))
        state["ops_status"] = {"ok": True, "jobs": {
            "bag_replay": {"running": False, "log_tail": []},
            "learning_loop": {"running": False, "log_tail": []}}}
        page.evaluate("flowboard.refreshOpsStatus()"); page.wait_for_timeout(800)
        # R7 bag_info {info:{error}}：不报成功，info 内容渲染呈现，
        # rejected 可重试且刷新状态
        state["ops_run"] = ("json", {"info": {
            "error": "bag broken", "path": "/tmp/demo.bag", "topics": 3}})
        ns0 = state["counts"].get("ops/status", 0)
        click(page, "#ops-bag-info-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        nt0 = len(page.evaluate("window.__toasts"))
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            if "bag broken" in page.inner_text("#ops-output"): break
            page.wait_for_timeout(300)
        ts = page.evaluate("window.__toasts")
        check("R7 bag_info info.error no success, info rendered",
              "bag broken" in page.inner_text("#ops-output") and
              "话题数 3" in page.inner_text("#ops-output") and
              "路径 /tmp/demo.bag" in page.inner_text("#ops-output") and
              not any("已返回" in t for t in ts[nt0:]) and
              "操作失败" in latest_toast(page))
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled") and \
               state["counts"].get("ops/status", 0) > ns0: break
            page.wait_for_timeout(300)
        check("R7 bag_info info.error rejected retry+refresh",
              not page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled") and
              state["counts"].get("ops/status", 0) > ns0)
        # R7 bag_info info 成功内容同样渲染呈现
        state["ops_run"] = ("json", {"info": {
            "path": "/tmp/demo.bag", "topics": 7, "duration_sec": 12}})
        click(page, "#ops-bag-info-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            if "话题数 7" in page.inner_text("#ops-output"): break
            page.wait_for_timeout(300)
        check("R7/R8 bag_info info success summary rendered",
              "话题数 7" in page.inner_text("#ops-output") and
              "时长 12 秒" in page.inner_text("#ops-output") and
              page.evaluate("!!document.querySelector('#ops-output details summary')"))
        # R7 bag_info ok:true+info.error 矛盾判未知，info 仍呈现
        state["ops_run"] = ("json", {"ok": True, "info": {
            "error": "bag broken", "topics": 3}})
        click(page, "#ops-bag-info-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        state["ops_down_on_post"] = True
        nt0 = len(page.evaluate("window.__toasts"))
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            ts = page.evaluate("window.__toasts")
            if len(ts) > nt0 and any("结果未知" in t for t in ts[nt0:]) and \
               page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("R7 bag_info ok+info.error unknown disables, info rendered",
              page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled") and
              "bag broken" in page.inner_text("#ops-output") and
              not any("已返回" in t for t in page.evaluate("window.__toasts")[nt0:]))
        state["ops_down_on_post"] = False
        state["ops_status_code"] = 200
        page.evaluate("flowboard.refreshOpsStatus()")
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("R7 bag_info unknown refresh re-enables",
              not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"))
        # R8 bag_info 双字段并存都校验都渲染：任一带 error 不报
        # 成功，另一份合法内容也不吞（两向各一例，rejected 可重试）
        for payload, expect, tag in (
            ({"info": {"path": "/tmp/demo.bag", "topics": 3},
              "bag": {"error": "bag bad"}},
             ["路径 /tmp/demo.bag", "话题数 3", "错误：bag bad"], "info-valid+bag-error"),
            ({"info": {"error": "info bad"},
              "bag": {"path": "/tmp/demo.bag", "topics": 5}},
             ["错误：info bad", "路径 /tmp/demo.bag", "话题数 5"], "info-error+bag-valid")):
            state["ops_run"] = ("json", payload)
            click(page, "#ops-bag-info-btn")
            for _ in range(30):
                if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
                page.wait_for_timeout(300)
            nt0 = len(page.evaluate("window.__toasts"))
            click(page, "#ops-confirm-ok")
            for _ in range(100):
                if all(e in page.inner_text("#ops-output") for e in expect): break
                page.wait_for_timeout(300)
            check(f"R8 dual-field {tag} rejected, both rendered, no success",
                  all(e in page.inner_text("#ops-output") for e in expect) and
                  not any("已返回" in t for t in page.evaluate("window.__toasts")[nt0:]))
            for _ in range(30):
                if not page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled"): break
                page.wait_for_timeout(300)
            check(f"R8 dual-field {tag} retry allowed",
                  not page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled"))
        # R8 双字段都合法：两份摘要都呈现
        state["ops_run"] = ("json", {
            "info": {"path": "/tmp/a.bag", "topics": 3},
            "bag": {"path": "/tmp/b.bag", "topics": 5, "duration_sec": 65}})
        click(page, "#ops-bag-info-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            if "话题数 5" in page.inner_text("#ops-output"): break
            page.wait_for_timeout(300)
        check("R8 dual-field both valid, both summaries rendered",
              "info 字段" in page.inner_text("#ops-output") and
              "bag 字段" in page.inner_text("#ops-output") and
              "话题数 3" in page.inner_text("#ops-output") and
              "时长 1 分 5 秒" in page.inner_text("#ops-output"))
        # R8 info 合法 + bag 非对象：shape 未知禁重提，两份都呈现
        state["ops_run"] = ("json", {
            "info": {"path": "/tmp/demo.bag", "topics": 3}, "bag": "oops"})
        n0 = state["counts"].get("ops/run", 0)
        click(page, "#ops-bag-info-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        state["ops_down_on_post"] = True
        nt0 = len(page.evaluate("window.__toasts"))
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            if page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled") and \
               "内容异常" in page.inner_text("#ops-output"): break
            page.wait_for_timeout(300)
        check("R8 info-valid+bag-nonobject shape unknown, both rendered",
              page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled") and
              "路径 /tmp/demo.bag" in page.inner_text("#ops-output") and
              "不是对象" in page.inner_text("#ops-output") and
              not any("已返回" in t for t in page.evaluate("window.__toasts")[nt0:]))
        page.evaluate("flowboard.runBagInfo()"); page.wait_for_timeout(300)
        check("R8 dual-field unknown direct handler no 2nd POST",
              state["counts"].get("ops/run", 0) == n0 + 1)
        state["ops_down_on_post"] = False
        state["ops_status_code"] = 200
        page.evaluate("flowboard.refreshOpsStatus()")
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        # R8 HTTP 非 2xx 带 info.error：回带渲染，不吞后端原因
        state["ops_run"] = ("http", (500, {"info": {
            "error": "disk gone", "path": "/tmp/demo.bag", "topics": 3}}))
        click(page, "#ops-bag-info-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        state["ops_down_on_post"] = True
        nt0 = len(page.evaluate("window.__toasts"))
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            if "disk gone" in page.inner_text("#ops-output") and \
               page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("R8 HTTP500 info.error carried back and rendered, unknown",
              "disk gone" in page.inner_text("#ops-output") and
              "HTTP 500" in page.inner_text("#ops-output") and
              "路径 /tmp/demo.bag" in page.inner_text("#ops-output") and
              page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled") and
              not any("已返回" in t for t in page.evaluate("window.__toasts")[nt0:]))
        state["ops_down_on_post"] = False
        state["ops_status_code"] = 200
        page.evaluate("flowboard.refreshOpsStatus()")
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("R8 HTTP500 unknown refresh re-enables",
              not page.eval_on_selector("#ops-bag-info-btn", "e => e.disabled"))
        # R8 info 空对象明示为空
        state["ops_run"] = ("json", {"info": {}})
        click(page, "#ops-bag-info-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            if "为空" in page.inner_text("#ops-output"): break
            page.wait_for_timeout(300)
        check("R8 info empty object explicitly empty",
              "为空" in page.inner_text("#ops-output") and
              "空对象" in page.inner_text("#ops-output"))
        # R8 人话摘要 + 可展开全文 + 长字段截断
        state["ops_run"] = ("json", {"info": {
            "path": "/tmp/demo.bag", "duration_sec": 125,
            "topics": ["/camera", "/lidar"], "note": "x" * 500}})
        click(page, "#ops-bag-info-btn")
        for _ in range(30):
            if not page.eval_on_selector("#ops-confirm", "e => e.hidden"): break
            page.wait_for_timeout(300)
        click(page, "#ops-confirm-ok")
        for _ in range(100):
            if "时长 2 分 5 秒" in page.inner_text("#ops-output"): break
            page.wait_for_timeout(300)
        check("R8 summary human path/duration/topics",
              "路径 /tmp/demo.bag" in page.inner_text("#ops-output") and
              "话题数 2" in page.inner_text("#ops-output") and
              "/camera" in page.inner_text("#ops-output"))
        check("R8 full text expandable details present closed",
              page.evaluate("!!document.querySelector('#ops-output details') && "
                            "!document.querySelector('#ops-output details').open && "
                            "document.querySelector('#ops-output details summary')"
                            ".textContent.includes('展开')"))
        click(page, "#ops-output details summary"); page.wait_for_timeout(300)
        check("R8 full text expands, long field truncated",
              page.evaluate("document.querySelector('#ops-output details').open") and
              "已截断，原长 500 字" in page.inner_text("#ops-output") and
              ("x" * 500) not in page.evaluate(
                  "document.getElementById('ops-output').textContent"))
        # R5 ops 确认执行前复检：确认期间 bag 转 running，accept 不发 POST
        state["ops_run"] = ("json", {"ok": True, "message": "ok"})
        click(page, "#ops-bag-start-btn"); page.wait_for_timeout(300)
        state["ops_status"] = {"ok": True, "jobs": {
            "bag_replay": {"running": True, "log_tail": []},
            "learning_loop": {"running": False, "log_tail": []}}}
        page.evaluate("flowboard.refreshOpsStatus()"); page.wait_for_timeout(800)
        n0 = state["counts"].get("ops/run", 0)
        click(page, "#ops-confirm-ok"); page.wait_for_timeout(600)
        check("R5 ops confirm recheck running no POST",
              state["counts"].get("ops/run", 0) == n0)
        state["ops_status"] = {"ok": True, "jobs": {
            "bag_replay": {"running": False, "log_tail": []},
            "learning_loop": {"running": False, "log_tail": []}}}
        page.evaluate("flowboard.refreshOpsStatus()"); page.wait_for_timeout(600)
        page.keyboard.press("Escape"); page.wait_for_timeout(300)

        # 4e3) R5 POST 200 含糊形状：training 各例标未知禁重提+刷新解禁
        page.evaluate("flowboard.openTrainingModal()")
        for _ in range(30):
            if not page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
        check("R5 train actions in footer not scroll flow",
              page.evaluate("!!document.querySelector('#training-modal .modal-footer #train-start-btn') && !document.querySelector('#training-modal .modal-body #train-start-btn')"))
        check("R5 train title task-model caliber",
              "任务模型：" in page.inner_text("#train-modal-state"))
        for body in shapes:
            state["train_start"] = ("raw", body)
            n0 = state["counts"].get("training/start", 0)
            click(page, "#train-start-btn")
            for _ in range(30):
                if not page.eval_on_selector("#train-confirm", "e => e.hidden"): break
                page.wait_for_timeout(300)
            state["train_down_on_post"] = True
            nt0 = len(page.evaluate("window.__toasts"))
            click(page, "#train-confirm-ok")
            for _ in range(100):
                ts = page.evaluate("window.__toasts")
                if len(ts) > nt0 and any("结果未知" in t for t in ts[nt0:]) and \
                   page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
                page.wait_for_timeout(300)
            print("DIAG trainshape", body, "n0", n0, "count",
                  state["counts"].get("training/start"),
                  "toast", latest_toast(page),
                  "disabled", page.eval_on_selector("#train-start-btn", "e => e.disabled"),
                  "confirmHidden", page.eval_on_selector("#train-confirm", "e => e.hidden"),
                  "hint", page.inner_text("#train-hint")[:80],
                  "errdetail", page.inner_text("#train-err-detail")[:120], flush=True)
            check(f"R5 train shape {body} unknown disables, no success",
                  page.eval_on_selector("#train-start-btn", "e => e.disabled") and
                  "已受理" not in latest_toast(page) and
                  "结果未知" in latest_toast(page))
            page.evaluate("flowboard.startTraining()")
            page.wait_for_timeout(300)
            check(f"R5 train shape {body} direct handler no 2nd POST",
                  state["counts"].get("training/start", 0) == n0 + 1 and
                  page.eval_on_selector("#train-confirm", "e => e.hidden"))
            state["train_down_on_post"] = False
            state["train_status_code"] = 200
            state["train_status"] = {"job": {"running": False, "log_tail": []},
                "models": [{"name": "m0", "backend": "torch", "promotable": True}]}
            page.evaluate("flowboard.refreshTrainingStatus()")
            for _ in range(30):
                if not page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
                page.wait_for_timeout(300)
            check(f"R5 train shape {body} refresh re-enables",
                  not page.eval_on_selector("#train-start-btn", "e => e.disabled"))
        # R6 job.error 矛盾响应：与 ok/running 并存判未知禁重提
        for payload in ({"ok": True, "job": {"running": True, "error": "boom"}},
                        {"job": {"running": True, "error": "boom"}}):
            state["train_start"] = ("json", payload)
            n0 = state["counts"].get("training/start", 0)
            click(page, "#train-start-btn")
            for _ in range(30):
                if not page.eval_on_selector("#train-confirm", "e => e.hidden"): break
                page.wait_for_timeout(300)
            state["train_down_on_post"] = True
            nt0 = len(page.evaluate("window.__toasts"))
            click(page, "#train-confirm-ok")
            for _ in range(100):
                ts = page.evaluate("window.__toasts")
                if len(ts) > nt0 and any("结果未知" in t for t in ts[nt0:]) and \
                   page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
                page.wait_for_timeout(300)
            check(f"R6 train job.error {sorted(payload)} unknown disables, no success",
                  page.eval_on_selector("#train-start-btn", "e => e.disabled") and
                  page.eval_on_selector("#sidebar-train-btn", "e => e.disabled") and
                  "已受理" not in latest_toast(page) and
                  "结果未知" in latest_toast(page))
            page.evaluate("flowboard.startTraining()")
            page.wait_for_timeout(300)
            check(f"R6 train job.error {sorted(payload)} direct handler no 2nd POST",
                  state["counts"].get("training/start", 0) == n0 + 1 and
                  page.eval_on_selector("#train-confirm", "e => e.hidden"))
            state["train_down_on_post"] = False
            state["train_status_code"] = 200
            state["train_status"] = {"job": {"running": False, "log_tail": []},
                "models": [{"name": "m0", "backend": "torch", "promotable": True}]}
            page.evaluate("flowboard.refreshTrainingStatus()")
            for _ in range(30):
                if not page.eval_on_selector("#train-start-btn", "e => e.disabled"): break
                page.wait_for_timeout(300)
            check(f"R6 train job.error {sorted(payload)} refresh re-enables",
                  not page.eval_on_selector("#train-start-btn", "e => e.disabled") and
                  not page.eval_on_selector("#sidebar-train-btn", "e => e.disabled"))
        # R5 training 确认执行前复检：确认期间转 running，accept 不发 POST
        state["train_start"] = ("json", {"ok": True})
        click(page, "#train-start-btn"); page.wait_for_timeout(300)
        state["train_status"] = {"job": {"running": True, "log_tail": []},
            "models": [{"name": "m0", "backend": "torch", "promotable": True}]}
        page.evaluate("flowboard.refreshTrainingStatus()"); page.wait_for_timeout(800)
        n0 = state["counts"].get("training/start", 0)
        click(page, "#train-confirm-ok"); page.wait_for_timeout(600)
        check("R5 train confirm recheck running no POST",
              state["counts"].get("training/start", 0) == n0)
        state["train_status"] = {"job": {"running": False, "log_tail": []},
            "models": [{"name": "m0", "backend": "torch", "promotable": True}]}
        page.evaluate("flowboard.refreshTrainingStatus()"); page.wait_for_timeout(600)
        page.keyboard.press("Escape"); page.wait_for_timeout(300)

        # 4f) POST body 不带 status_unknown
        check("POST bodies strip status_unknown",
              all("status_unknown" not in b for _, b in state["bodies"]) and
              len(state["bodies"]) > 0)

        # 4g) F4 静默断流断点 + sysmon 异常明示（真 DOM）
        page.evaluate("""() => {
            const d = flowboard._topoData();
            d.metrics = d.metrics || {};
            d.metrics.sysmon = { cpu_total_pct: 40, mem_used_pct: 30, load1: 1,
              cpu_count: 8, thread_count: 10, mem_used_kb: 1024, mem_total_kb: 4096,
              mem_available_kb: 2048, procs: [
                {pid: 111, name: 'flowmond', cpu_pct: 10, rss_kb: 10240, thread_count: 2},
                {pid: 222, name: 'flowmond', cpu_pct: 5, rss_kb: 5120, thread_count: 1}],
              threads: [] };
            flowboard.switchWorkspace('perf');
            flowboard._debugSetFreshness('live');
            flowboard._updatePerf();
        }""")
        for _ in range(50):
            if page.eval_on_selector_all(".perf-row", "els => els.length") == 2: break
            page.wait_for_timeout(300)
        check("perf list renders rows", page.eval_on_selector_all(".perf-row", "els => els.length") == 2)
        check("perf same-name no inline tag noise",
              "同名" not in page.inner_text("#perf-list"))
        page.evaluate("flowboard._debugSetFreshness('stale')")  # 静默断流
        page.wait_for_timeout(300)
        sysmon_bad = page.evaluate("""() => { flowboard._debugSetFreshness('live');
            const d = flowboard._topoData(); d.metrics = d.metrics || {};
            d.metrics.sysmon = { cpu_total_pct: 'high', mem_used_pct: 30,
              load1: 1, cpu_count: 8, procs: [
                {pid: 111, name: 'flowmond', cpu_pct: 10, rss_kb: 10240, thread_count: 2}],
              threads: [] };
            flowboard._updatePerf();
            return document.getElementById('perf-sys-strip').textContent +
              document.getElementById('perf-note').textContent; }""")
        hist = page.evaluate("flowboard._perfDebug().sysCpu.map(d => d.v)")
        check("perf silent stale inserts break", None in hist)
        check("sysmon bad field explicit in strip/note", "字段异常" in sysmon_bad)
        # R5 sysmon 整体消失：live 有→无→有，系统+选中各一断点，平均不跨段
        # 单次 evaluate 内原子完成，防后台采样 tick 插队改计数
        gone = page.evaluate("""() => { flowboard._debugSetFreshness('live');
            const d = flowboard._topoData(); d.metrics = d.metrics || {};
            const mk = cpu => ({ cpu_total_pct: cpu, mem_used_pct: 30, load1: 1,
              cpu_count: 8, thread_count: 10, mem_used_kb: 1024, mem_total_kb: 4096,
              mem_available_kb: 2048, procs: [
                {pid: 111, name: 'flowmond', cpu_pct: cpu, rss_kb: 10240, thread_count: 2}],
              threads: [] });
            window.__mkSysmon = mk;
            d.metrics.sysmon = mk(90);
            flowboard._updatePerf(); flowboard._updatePerf(); flowboard._updatePerf();
            const nullsBefore = flowboard._perfDebug().sysCpu.filter(x => x.v === null).length;
            d.metrics.sysmon = null;
            flowboard._perfSampleBackground(); flowboard._updatePerf();
            flowboard._perfSampleBackground(); flowboard._updatePerf();
            const g = flowboard._perfDebug();
            return { nullsBefore, sysCpu: g.sysCpu, sysMem: g.sysMem,
                     cpu: g.cpu, mem: g.mem,
                     top: document.getElementById('perf-top').textContent };
          }""")
        check("R5 sysmon gone sysCpu one break, last null",
              sum(1 for d in gone["sysCpu"] if d["v"] is None) == gone["nullsBefore"] + 1 and
              gone["sysCpu"][-1]["v"] is None and gone["sysMem"][-1]["v"] is None)
        check("R5 sysmon gone selected cpu/mem break null",
              gone["cpu"][-1]["v"] is None and gone["mem"][-1]["v"] is None)
        check("R5 sysmon gone Top5 empty explicit not black",
              "暂无 Top5" in gone["top"])
        back = page.evaluate("""() => { const d = flowboard._topoData();
            d.metrics = d.metrics || {};
            for (let i = 0; i < 5; i++) {
              d.metrics.sysmon = window.__mkSysmon(10);
              flowboard._updatePerf();
            }
            const g = flowboard._perfDebug();
            return { sysCpu: g.sysCpu, sysStats: g.sysStats,
                     detail: document.getElementById('perf-detail').textContent };
          }""")
        seg = []
        for d in back["sysCpu"]:
            if d["v"] is None: seg = []
            else: seg.append(d["v"])
        check("R5 sysmon back new segment values only",
              len(seg) >= 3 and all(v == 10 for v in seg) and
              "本段平均 10.0%" in back["sysStats"])
        check("R5 detail shows 本段平均 caliber",
              "本段平均" in back["detail"])
        top5 = page.evaluate("""() => { const d = flowboard._topoData();
            d.metrics = d.metrics || {};
            d.metrics.sysmon = { cpu_total_pct: 90, mem_used_pct: 30, load1: 1,
              cpu_count: 8, thread_count: 10, mem_used_kb: 1024, mem_total_kb: 4096,
              mem_available_kb: 2048, procs: [
                {pid: 1234615, name: 'monitor_node', cpu_pct: 115.5, rss_kb: 64512, thread_count: 32},
                {pid: 1174308, name: 'flowmond', cpu_pct: 8.9, rss_kb: 24576, thread_count: 13}],
              threads: [] };
            flowboard._debugSetFreshness('live');
            flowboard._updatePerf();
            const nm = document.querySelector('.perf-top-row .nm');
            return { text: nm && nm.textContent,
                     scrollW: nm && nm.scrollWidth, clientW: nm && nm.clientWidth };
          }""")
        check("R6 F4 Top5 first row PID not truncated",
              top5["text"] == "monitor_node 1234615" and
              top5["scrollW"] <= top5["clientW"] + 1)
        page.evaluate("flowboard.switchWorkspace('operate')")
        # R5 C1 断连色阶：存活灰、离线红，面板不等高
        page.evaluate("""() => { const d = flowboard._topoData();
            d.nodes = [{name:'node_a', alive:true, pid:1},
                       {name:'node_b', alive:false, pid:2},
                       {name:'node_c', alive:true, pid:3}];
            d.metrics = d.metrics || {}; d.metrics.topics = [];
            flowboard._debugSetFreshness('disconnected'); }""")
        page.evaluate("flowboard.refreshOpsStatus()")
        page.wait_for_timeout(300)
        chip_colors = page.evaluate("""() => {
            const a = document.querySelector('.ops-node-chip.is-alive');
            const o = document.querySelector('.ops-node-chip.is-off');
            return { alive: a && getComputedStyle(a).color,
                     off: o && getComputedStyle(o).color,
                     align: getComputedStyle(document.querySelector('.ops-cols')).alignItems };
          }""")
        check("R5 C1 disconnected alive grey offline red distinct",
              chip_colors["alive"] == "rgb(154, 164, 174)" and
              chip_colors["off"] == "rgb(255, 123, 114)")
        check("R6 C1 cols stretch align bottoms",
              chip_colors["align"] == "stretch")
        stack_geo = page.evaluate("""() => {
            const q = sel => document.querySelector(sel).getBoundingClientRect();
            const task = q('.ops-col-stack .ops-panel');
            const recent = q('.ops-col-stack .ops-recent');
            const node = document.querySelector('#ops-node-summary').closest('.ops-panel').getBoundingClientRect();
            const topic = document.querySelector('#ops-topic-summary').closest('.ops-panel').getBoundingClientRect();
            return { gap: recent.top - task.bottom,
                     bottoms: [recent.bottom, node.bottom, topic.bottom] };
          }""")
        check("R6 C1 recent贴任务面板 gap=12, three bottoms aligned",
              abs(stack_geo["gap"] - 12) <= 1 and
              max(stack_geo["bottoms"]) - min(stack_geo["bottoms"]) <= 2)
        # 5) 焦点陷阱 + summary 可达 + 关框停轮询（ops）
        page.evaluate("flowboard.openOpsModal()")
        for _ in range(30):
            if not page.eval_on_selector("#ops-bag-start-btn", "e => e.disabled"): break
            page.wait_for_timeout(300)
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
        click(page, "#ops-bag-start-btn"); page.wait_for_timeout(300)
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
        check("no pageerror", len(pageerrors) == 0)
        browser.close()
    srv.shutdown()
    print(f"probe done: {len(fails)} fail")
    return 1 if fails else 0

if __name__ == "__main__":
    sys.exit(main())
