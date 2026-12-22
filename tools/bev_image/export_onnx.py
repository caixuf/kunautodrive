"""export_onnx.py — 从 .pt 导出 ONNX 并做 ORT 延迟/一致性对账。"""
import json
import sys
import time
from pathlib import Path

import numpy as np
import torch

sys.path.insert(0, str(Path(__file__).parent))
from sim_camera import make_sample  # noqa: E402
from train_eval import BevImageNet  # noqa: E402


def main(out_dir: str = "out2") -> None:
    out = Path(out_dir)
    model = BevImageNet()
    model.load_state_dict(torch.load(out / "bev_image_v1.pt", map_location="cpu"))
    model.eval()
    sample = make_sample(900_000)
    x = torch.from_numpy(
        np.transpose(sample["image"].astype(np.float32) / 255.0, (2, 0, 1))[None])
    torch.onnx.export(model, x, out / "bev_image_v1.onnx",
                      input_names=["image"], output_names=["bev_logits"],
                      dynamic_axes={"image": {0: "batch"},
                                    "bev_logits": {0: "batch"}},
                      opset_version=17, dynamo=False)
    import onnxruntime as ort
    sess = ort.InferenceSession(str(out / "bev_image_v1.onnx"),
                                providers=["CPUExecutionProvider"])
    feed = {"image": x.numpy()}
    ort_out = sess.run(None, feed)[0]
    with torch.no_grad():
        torch_out = model(x).numpy()
    for _ in range(5):
        sess.run(None, feed)
    ts = []
    for _ in range(100):
        t = time.perf_counter()
        sess.run(None, feed)
        ts.append((time.perf_counter() - t) * 1e3)
    info = dict(bytes=(out / "bev_image_v1.onnx").stat().st_size,
                ort_cpu_p50_ms=float(np.median(ts)),
                ort_cpu_p95_ms=float(np.percentile(ts, 95)),
                providers=ort.get_available_providers(),
                parity_max_abs_diff=float(np.abs(ort_out - torch_out).max()))
    report_path = out / "report.json"
    report = json.loads(report_path.read_text())
    report["onnx"] = info
    report_path.write_text(json.dumps(report, indent=2))
    print(json.dumps(info, indent=2))


if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "out2")
