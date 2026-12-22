#!/usr/bin/env python3
"""bench_bev_gpu.py — BEV CenterPoint-Lite GPU/CPU 推理延迟基准 + 量化对比。

同一份 models/bev_centernet_v1.bin 权重，同一输入分布，测：
  - torch CPU fp32（WSL/Windows 均可）
  - torch GPU fp32 / fp16（Windows ROCm gfx1031 / CUDA 均走 torch.cuda 接口）
  - GPU fp16 + 权重 int8 量化-反量化（weight-only，量误差与延迟）
  - ONNX Runtime（若已装）：CPU EP / Dml EP / MIGraphX EP，含动态 int8 量化模型
输出 JSON 到 stdout。无 GPU 时 GPU 项标 unavailable，不冒充。
"""
import argparse, json, struct, sys, time
import numpy as np

def load_bin(path):
    raw = open(path, "rb").read()
    off = 0
    def u32():
        nonlocal off
        v = struct.unpack_from("<I", raw, off)[0]; off += 4; return v
    magic = u32()
    assert magic == 0x4E4E4342, f"bad magic {magic:#x}"
    version, n_layers = u32(), u32()
    in_c, in_h, in_w = u32(), u32(), u32()
    out_c, out_h, out_w = u32(), u32(), u32()
    layers = []
    for _ in range(n_layers):
        ic, oc, k, pad, stride, act = u32(), u32(), u32(), u32(), u32(), u32()
        nw = oc * ic * k * k
        w = np.frombuffer(raw, dtype="<f4", count=nw, offset=off).copy(); off += nw * 4
        b = np.frombuffer(raw, dtype="<f4", count=oc, offset=off).copy(); off += oc * 4
        layers.append(dict(ic=ic, oc=oc, k=k, pad=pad, stride=stride, act=act,
                           w=w.reshape(oc, ic, k, k), b=b))
    assert off == len(raw), f"trailing bytes off={off} len={len(raw)}"
    return dict(version=version, in_c=in_c, in_h=in_h, in_w=in_w,
                out_c=out_c, layers=layers)

def build_torch(spec):
    import torch, torch.nn as nn
    class Net(nn.Module):
        def __init__(self):
            super().__init__()
            self.convs = nn.ModuleList()
            self.acts = []
            for L in spec["layers"]:
                c = nn.Conv2d(L["ic"], L["oc"], L["k"], padding=L["pad"], stride=L["stride"])
                c.weight.data = torch.from_numpy(L["w"].copy())
                c.bias.data = torch.from_numpy(L["b"].copy())
                self.convs.append(c); self.acts.append(L["act"])
        def forward(self, x):
            for c, act in zip(self.convs, self.acts):
                x = c(x)
                if act == 1:
                    x = torch.relu(x)
                elif act == 2:
                    x = torch.cat([torch.sigmoid(x[:, 0:4]), x[:, 4:]], dim=1)
            return x
    return Net().eval()

def quantize_int8_weight_only(spec):
    """逐输出通道对称 int8 量化-反量化，返回新 spec 与权重相对误差。"""
    import copy
    q = copy.deepcopy(spec); errs = []
    for L in q["layers"]:
        w = L["w"]; oc = w.shape[0]
        scale = np.maximum(np.abs(w).reshape(oc, -1).max(axis=1), 1e-12) / 127.0
        qw = np.round(w / scale.reshape(oc, 1, 1, 1)).clip(-127, 127)
        dw = (qw * scale.reshape(oc, 1, 1, 1)).astype(np.float32)
        errs.append(float(np.abs(dw - w).max()))
        L["w"] = dw
    return q, max(errs)

def bench(fn, iters, sync=None):
    for _ in range(10):
        fn()
    if sync: sync()
    ts = []
    for _ in range(iters):
        t0 = time.perf_counter(); fn()
        if sync: sync()
        ts.append((time.perf_counter() - t0) * 1000)
    ts.sort()
    return dict(p50_ms=round(ts[len(ts)//2], 3),
                p95_ms=round(ts[int(len(ts)*0.95)], 3),
                mean_ms=round(sum(ts)/len(ts), 3), iters=iters)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", default="models/bev_centernet_v1.bin")
    ap.add_argument("--onnx", default="models/bev_centernet_v1.onnx")
    ap.add_argument("--iters", type=int, default=200)
    args = ap.parse_args()
    import torch
    spec = load_bin(args.bin)
    out = dict(model=dict(in_c=spec["in_c"], in_h=spec["in_h"], in_w=spec["in_w"],
                          out_c=spec["out_c"], layers=len(spec["layers"])),
               torch=torch.__version__, results={})
    rng = np.random.default_rng(42)
    for batch in (1, 8):
        x_np = rng.standard_normal(
            (batch, spec["in_c"], spec["in_h"], spec["in_w"])).astype(np.float32)
        ref = None
        # CPU fp32
        net = build_torch(spec)
        x = torch.from_numpy(x_np)
        with torch.no_grad():
            ref = net(x).numpy()
            out["results"][f"cpu_fp32_b{batch}"] = bench(lambda: net(x), args.iters)
        if torch.cuda.is_available():
            dev = torch.cuda.get_device_name(0)
            out["gpu"] = dev
            sync = torch.cuda.synchronize
            xg = x.cuda()
            for name, dtype, sp in (("gpu_fp32", torch.float32, spec),
                                    ("gpu_fp16", torch.float16, spec)):
                gnet = build_torch(sp).cuda().to(dtype)
                xgd = xg.to(dtype)
                with torch.no_grad():
                    y = gnet(xgd).float().cpu().numpy()
                    r = bench(lambda: gnet(xgd), args.iters, sync)
                r["max_abs_diff_vs_cpu_fp32"] = float(np.abs(y - ref).max())
                out["results"][f"{name}_b{batch}"] = r
            qspec, werr = quantize_int8_weight_only(spec)
            gnet = build_torch(qspec).cuda().half()
            xgd = xg.half()
            with torch.no_grad():
                y = gnet(xgd).float().cpu().numpy()
                r = bench(lambda: gnet(xgd), args.iters, sync)
            r["max_abs_diff_vs_cpu_fp32"] = float(np.abs(y - ref).max())
            r["weight_max_abs_err"] = werr
            r["note"] = "weight-only int8 dequant to fp16 compute"
            out["results"][f"gpu_fp16_int8w_b{batch}"] = r
        else:
            out["gpu"] = None
    # ONNX Runtime（可选）
    try:
        import onnxruntime as ort
        out["onnxruntime"] = dict(version=ort.__version__,
                                  providers=ort.get_available_providers())
        x_np = rng.standard_normal((1, spec["in_c"], spec["in_h"], spec["in_w"])).astype(np.float32)
        for ep in ort.get_available_providers():
            try:
                sess = ort.InferenceSession(args.onnx, providers=[ep])
                name = sess.get_inputs()[0].name
                y = sess.run(None, {name: x_np})[0]
                r = bench(lambda: sess.run(None, {name: x_np}), args.iters)
                r["out_shape"] = list(y.shape)
                out["results"][f"onnx_{ep}"] = r
            except Exception as e:
                out["results"][f"onnx_{ep}"] = dict(error=str(e)[:200])
        # 动态 int8 量化（权重 int8，CPU EP 执行；DML 不支持动态量化算子时明说）
        try:
            import os, tempfile
            from onnxruntime.quantization import quantize_dynamic, QuantType
            qpath = os.path.join(tempfile.gettempdir(), "bev_centernet_v1_int8.onnx")
            quantize_dynamic(args.onnx, qpath, weight_type=QuantType.QInt8)
            sess = ort.InferenceSession(qpath, providers=["CPUExecutionProvider"])
            name = sess.get_inputs()[0].name
            y = sess.run(None, {name: x_np})[0]
            base = ort.InferenceSession(args.onnx, providers=["CPUExecutionProvider"])
            y0 = base.run(None, {base.get_inputs()[0].name: x_np})[0]
            r = bench(lambda: sess.run(None, {name: x_np}), args.iters)
            r["size_bytes"] = os.path.getsize(qpath)
            r["fp32_size_bytes"] = os.path.getsize(args.onnx)
            r["max_abs_diff_vs_onnx_fp32"] = float(np.abs(y - y0).max())
            out["results"]["onnx_int8_dynamic_cpu"] = r
        except Exception as e:
            out["results"]["onnx_int8_dynamic_cpu"] = dict(error=str(e)[:300])
    except ImportError:
        out["onnxruntime"] = None
    print(json.dumps(out, indent=1, ensure_ascii=False))

if __name__ == "__main__":
    main()
