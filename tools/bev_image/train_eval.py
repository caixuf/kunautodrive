"""train_eval.py — 真图像 -> BEV 占用小模型：训练/导出 ONNX/对账评估。

模型：轻量 CNN 编码器 + 全连接 BEV 解码（~0.3M 参数），输入 3x96x160
真渲染图像，输出 1x64x64 BEV 占用 logits。PC CPU 可训可跑；
ONNX 导出后可走 bev_onnx_backend（ORT CPU / MIGraphX-ROCm 同图）。
评估：留出种子 IoU/精确/召回，与几何基线（量测噪声+漏检足迹）对账，
延迟量化（torch CPU + onnxruntime 若可用），出三联截图。
"""
from __future__ import annotations

import argparse
import json
import time
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
from PIL import Image, ImageDraw

from sim_camera import BEV, IMG_H, IMG_W, make_sample


class BevImageNet(nn.Module):
    def __init__(self) -> None:
        super().__init__()
        self.enc = nn.Sequential(
            nn.Conv2d(3, 24, 5, stride=2, padding=2), nn.BatchNorm2d(24), nn.ReLU(),
            nn.Conv2d(24, 48, 3, stride=2, padding=1), nn.BatchNorm2d(48), nn.ReLU(),
            nn.Conv2d(48, 96, 3, stride=2, padding=1), nn.BatchNorm2d(96), nn.ReLU(),
            nn.Conv2d(96, 128, 3, stride=2, padding=1), nn.BatchNorm2d(128), nn.ReLU(),
            nn.AdaptiveAvgPool2d((3, 5)),
        )  # 96x160 -> 3x5
        self.fc = nn.Sequential(nn.Flatten(), nn.Linear(128 * 3 * 5, 256), nn.ReLU(),
                                nn.Linear(256, 64 * 8 * 8), nn.ReLU())
        self.dec = nn.Sequential(
            nn.ConvTranspose2d(64, 48, 4, stride=2, padding=1), nn.ReLU(),   # 16
            nn.ConvTranspose2d(48, 32, 4, stride=2, padding=1), nn.ReLU(),   # 32
            nn.ConvTranspose2d(32, 16, 4, stride=2, padding=1), nn.ReLU(),   # 64
            nn.Conv2d(16, 1, 3, padding=1),
        )

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        return self.dec(self.fc(self.enc(x)).view(-1, 64, 8, 8))


def batch(seeds: range) -> tuple[torch.Tensor, torch.Tensor, list]:
    samples = [make_sample(s) for s in seeds]
    imgs = np.stack([s["image"] for s in samples]).astype(np.float32) / 255.0
    imgs = np.transpose(imgs, (0, 3, 1, 2))
    truth = np.stack([s["truth"] for s in samples])[:, None]
    return torch.from_numpy(imgs), torch.from_numpy(truth), samples


def iou(pred: np.ndarray, truth: np.ndarray) -> tuple[float, float, float]:
    p, t = pred > 0.5, truth > 0.5
    inter, union = (p & t).sum(), (p | t).sum()
    prec = inter / max(p.sum(), 1)
    rec = inter / max(t.sum(), 1)
    return float(inter / max(union, 1)), float(prec), float(rec)


def panel(sample: dict, pred: np.ndarray, path: Path) -> None:
    scale = 3
    W, H = IMG_W * scale, max(IMG_H, BEV) * scale + 18
    canvas = Image.new("RGB", (W * 3, H), (18, 20, 26))
    d = ImageDraw.Draw(canvas)
    img = Image.fromarray(sample["image"]).resize((W, IMG_H * scale), Image.NEAREST)
    canvas.paste(img, (0, 18))
    for i, (grid, title) in enumerate([(pred, "model BEV"), (sample["truth"], "GT BEV")], 1):
        g = (np.clip(grid, 0, 1) * 255).astype(np.uint8)
        rgb = np.stack([g, (g * 0.75).astype(np.uint8), (255 - g)], axis=-1)
        im = Image.fromarray(rgb).resize((BEV * scale, BEV * scale), Image.NEAREST)
        canvas.paste(im, (i * W + (W - BEV * scale) // 2, 18))
        d.text((i * W + 6, 4), title, fill=(235, 235, 235))
    d.text((6, 4), "sim camera image", fill=(235, 235, 235))
    canvas.save(path)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default="out")
    ap.add_argument("--epochs", type=int, default=24)
    ap.add_argument("--train-n", type=int, default=4096)
    args = ap.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    torch.manual_seed(7)
    torch.set_num_threads(4)
    model = BevImageNet()
    n_params = sum(p.numel() for p in model.parameters())
    opt = torch.optim.AdamW(model.parameters(), lr=2e-3, weight_decay=1e-4)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=args.epochs)
    pos_weight = torch.tensor([4.0])
    t0 = time.time()
    for epoch in range(args.epochs):
        order = np.random.default_rng(epoch).permutation(args.train_n)
        tot = 0.0
        for i in range(0, args.train_n, 64):
            seeds = [int(s) + 100_000 for s in order[i:i + 64]]
            x, y, _ = batch(range(seeds[0], seeds[0])) if False else (None, None, None)
            samples = [make_sample(s) for s in seeds]
            imgs = np.transpose(np.stack([s["image"] for s in samples])
                                .astype(np.float32) / 255.0, (0, 3, 1, 2))
            x = torch.from_numpy(imgs)
            y = torch.from_numpy(np.stack([s["truth"] for s in samples])[:, None])
            logits = model(x)
            bce = nn.functional.binary_cross_entropy_with_logits(
                logits, y, pos_weight=pos_weight)
            prob = torch.sigmoid(logits)
            dice = 1 - (2 * (prob * y).sum() + 1) / (prob.sum() + y.sum() + 1)
            loss = bce + dice
            opt.zero_grad(); loss.backward(); opt.step()
            tot += float(loss) * len(seeds)
        sched.step()
        print(f"epoch {epoch} loss {tot / args.train_n:.4f} "
              f"elapsed {time.time() - t0:.0f}s", flush=True)
    train_s = time.time() - t0
    model.eval()
    torch.save(model.state_dict(), out / "bev_image_v1.pt")

    # 留出评估（种子与训练不交叠）
    eval_samples = [make_sample(s) for s in range(900_000, 900_256)]
    imgs = np.transpose(np.stack([s["image"] for s in eval_samples])
                        .astype(np.float32) / 255.0, (0, 3, 1, 2))
    with torch.no_grad():
        preds = torch.sigmoid(model(torch.from_numpy(imgs)))[:, 0].numpy()
    truth = np.stack([s["truth"] for s in eval_samples])
    geo = np.stack([s["geometric"] for s in eval_samples])
    sweep = {str(t): iou((preds > t).astype(np.float32), truth)[0]
             for t in (0.3, 0.4, 0.5, 0.6, 0.7)}
    m_iou = iou(preds, truth)
    g_iou = iou(geo, truth)
    agree = iou(preds, geo)

    # 延迟：单帧 CPU
    one = torch.from_numpy(imgs[:1])
    with torch.no_grad():
        for _ in range(5):
            model(one)
        ts = []
        for _ in range(50):
            t = time.perf_counter(); model(one); ts.append((time.perf_counter() - t) * 1e3)
    latency = dict(torch_cpu_p50_ms=float(np.median(ts)),
                   torch_cpu_p95_ms=float(np.percentile(ts, 95)))

    # ONNX 导出 + ORT 延迟（若可用）
    onnx_info = {}
    try:
        torch.onnx.export(model, one, out / "bev_image_v1.onnx",
                          input_names=["image"], output_names=["bev_logits"],
                          dynamic_axes={"image": {0: "batch"}, "bev_logits": {0: "batch"}},
                          opset_version=17, dynamo=False)
        onnx_info["bytes"] = (out / "bev_image_v1.onnx").stat().st_size
        import onnxruntime as ort
        sess = ort.InferenceSession(str(out / "bev_image_v1.onnx"),
                                    providers=["CPUExecutionProvider"])
        feed = {"image": imgs[:1]}
        for _ in range(5):
            sess.run(None, feed)
        ts = []
        for _ in range(50):
            t = time.perf_counter(); sess.run(None, feed)
            ts.append((time.perf_counter() - t) * 1e3)
        onnx_info["ort_cpu_p50_ms"] = float(np.median(ts))
        onnx_info["ort_cpu_p95_ms"] = float(np.percentile(ts, 95))
        onnx_info["providers"] = ort.get_available_providers()
    except Exception as e:  # 导出失败显式记账，不假装
        onnx_info["error"] = f"{type(e).__name__}: {e}"

    for k in range(4):
        panel(eval_samples[k], preds[k], out / f"panel_{k}.png")
    report = dict(params=n_params, train_s=train_s, epochs=args.epochs,
                  train_n=args.train_n,
                  model_iou=m_iou[0], model_prec=m_iou[1], model_rec=m_iou[2],
                  geometric_iou=g_iou[0], geometric_prec=g_iou[1],
                  geometric_rec=g_iou[2], model_vs_geometric_iou=agree[0],
                  latency=latency, onnx=onnx_info, threshold_sweep=sweep)
    (out / "report.json").write_text(json.dumps(report, indent=2))
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
