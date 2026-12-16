#!/usr/bin/env python3
"""
Persistent, GPU-accelerated PaddleOCR (PP-OCRv5) worker for DocVault.

Features:
- Loads PaddleOCR directly from local PaddleOCR-main once and keeps models warm
  in VRAM/RAM across all pages and PDFs.
- Unicode-safe image loading (handles Greek / non-ASCII Windows paths).
- Adaptive scan enhancement for faded/shadowed receipts & low-contrast scans.
- Automatic 90/180/270-degree orientation rescue & contrast-rescue fallback when
  a page yields low OCR confidence (zero overhead on clean upright pages).
- Batch GPU inference (`ocr_batch`) for multi-page scanned PDFs.
- Reading-order & invoice-column reconstruction from polygon coordinates.

Protocol (newline-delimited UTF-8 JSON over stdin/stdout):
  Startup output:
    {"type": "ready", "device": "...", "det": "...", "rec": "..."}
    or
    {"type": "error", "error": "..."}

  Requests:
    {"cmd": "ocr", "image_path": "C:\\path\\to\\page.bmp"}
    {"cmd": "ocr_batch", "image_paths": ["...", "..."]}
    {"cmd": "ping"}
    {"cmd": "quit"}

  Responses:
    ocr:       {"ok": true, "text": "...", "score": 0.96, "rotated": 0, "enhanced": false}
    ocr_batch: {"ok": true, "results": [{"text": "...", "score": 0.96, "rotated": 0, "enhanced": false}, ...]}
"""

import argparse
import json
import os
import sys
import traceback


def setup_clean_protocol_stdout():
    """
    Duplicate OS fd 1 for clean JSON protocol output, then redirect OS fd 1
    and sys.stdout to stderr so C/C++/Python library logs from PaddlePaddle,
    OneDNN, or PaddleX never corrupt JSON frames.
    """
    sys.stdout.flush()
    sys.stderr.flush()
    proto_fd = os.dup(1)
    os.dup2(2, 1)
    sys.stdout = sys.stderr
    return os.fdopen(proto_fd, "w", encoding="utf-8", buffering=1)


def send_json(out_stream, payload):
    out_stream.write(json.dumps(payload, ensure_ascii=False) + "\n")
    out_stream.flush()


def normalize_lang(raw_lang: str) -> str:
    s = (raw_lang or "el").strip().lower()
    if not s:
        return "el"
    if s in ("ell+eng", "eng+ell", "ell", "gre", "greek", "el+en", "en+el"):
        return "el"
    if s in ("eng", "english"):
        return "en"
    if "+" in s:
        parts = [p.strip() for p in s.split("+") if p.strip()]
        if any(p in ("el", "ell", "gre", "greek") for p in parts):
            return "el"
        return parts[0]
    return s


def poly_bounds(poly):
    xs = [float(pt[0]) for pt in poly]
    ys = [float(pt[1]) for pt in poly]
    return min(xs), min(ys), max(xs), max(ys)


def extract_text_and_metrics(res):
    """
    Convert PaddleOCR 3.x result object into clean line-structured text sorted
    top-to-bottom and left-to-right (preserving columns/tables on invoices),
    plus quality metrics (avg_score, alnum_count).
    """
    if res is None:
        return "", 0.0, 0

    try:
        rec_texts = res["rec_texts"]
    except Exception:
        rec_texts = getattr(res, "rec_texts", None) or []

    if not rec_texts:
        return "", 0.0, 0

    try:
        rec_scores = res["rec_scores"]
    except Exception:
        rec_scores = []

    polys = None
    for key in ("rec_polys", "dt_polys", "rec_boxes"):
        try:
            candidate = res[key]
            if candidate is not None and len(candidate) == len(rec_texts):
                polys = candidate
                break
        except Exception:
            continue

    items = []
    scores_kept = []
    for idx, raw_text in enumerate(rec_texts):
        text = str(raw_text).strip()
        if not text:
            continue
        score = 1.0
        if rec_scores is not None and idx < len(rec_scores):
            try:
                score = float(rec_scores[idx])
                if score < 0.22:
                    continue
            except Exception:
                score = 1.0
        scores_kept.append(score)

        if polys is not None and idx < len(polys):
            poly = polys[idx]
            try:
                if len(poly) == 4 and not hasattr(poly[0], "__len__"):
                    x_min, y_min, x_max, y_max = map(float, poly)
                else:
                    x_min, y_min, x_max, y_max = poly_bounds(poly)
                h = max(1.0, y_max - y_min)
                yc = 0.5 * (y_min + y_max)
                items.append((yc, x_min, x_max, h, text))
                continue
            except Exception:
                pass

        items.append((float(idx * 20), 0.0, 0.0, 12.0, text))

    if not items:
        return "", 0.0, 0

    items.sort(key=lambda it: (it[0], it[1]))

    lines = []
    for item in items:
        yc, x_min, x_max, h, text = item
        placed = False
        for line in reversed(lines[-4:]):
            line_yc = line["yc"]
            line_h = line["h"]
            tol = max(h, line_h) * 0.55
            if abs(yc - line_yc) <= tol:
                line["items"].append(item)
                n = len(line["items"])
                line["yc"] = ((line_yc * (n - 1)) + yc) / n
                line["h"] = ((line_h * (n - 1)) + h) / n
                placed = True
                break
        if not placed:
            lines.append({"yc": yc, "h": h, "items": [item]})

    lines.sort(key=lambda ln: ln["yc"])

    output_lines = []
    for line in lines:
        row = sorted(line["items"], key=lambda it: it[1])
        parts = []
        prev_x_max = None
        for _, x_min, x_max, h, text in row:
            if prev_x_max is not None:
                gap = x_min - prev_x_max
                if gap > h * 1.4:
                    parts.append("  ")
                else:
                    parts.append(" ")
            parts.append(text)
            prev_x_max = x_max
        output_lines.append("".join(parts))

    full_text = "\n".join(output_lines)
    avg_score = (sum(scores_kept) / len(scores_kept)) if scores_kept else 0.0
    alnum = sum(1 for ch in full_text if ch.isalnum())
    return full_text, avg_score, alnum


def load_image_unicode(img_path: str):
    """Load an image from any Unicode Windows path into an OpenCV BGR ndarray."""
    import cv2
    import numpy as np

    buf = np.fromfile(img_path, dtype=np.uint8)
    if buf.size == 0:
        return None
    return cv2.imdecode(buf, cv2.IMREAD_COLOR)


def needs_scan_enhancement(img_bgr) -> bool:
    """Fast (<1ms) check whether a scanned page is faded, dark, or low-contrast."""
    import cv2
    import numpy as np

    h, w = img_bgr.shape[:2]
    scale = min(1.0, 320.0 / max(h, w, 1))
    small = cv2.resize(img_bgr, (max(1, int(w * scale)), max(1, int(h * scale))), interpolation=cv2.INTER_AREA)
    gray = cv2.cvtColor(small, cv2.COLOR_BGR2GRAY)
    p5, p50, p95 = np.percentile(gray, [5, 50, 95])
    # Clean white-paper scan: dark ink (p5 < 110) on bright background (p95 >= 230) with good spread
    if p95 >= 230 and p5 <= 115 and (p95 - p5) >= 135:
        return False
    # Faded thermal receipt, gray/yellow shadow, or dark background
    return True


def enhance_scan_image(img_bgr):
    """
    Fast scan enhancement for faded/shadowed invoices & receipts:
    1) Removes uneven illumination / gray paper background via morphological normalization.
    2) Applies gentle CLAHE contrast boost + mild unsharp mask to crisp thin text & accents.
    """
    import cv2
    import numpy as np

    gray = cv2.cvtColor(img_bgr, cv2.COLOR_BGR2GRAY)
    # Estimate smooth background illumination at 1/4 resolution for speed (<8ms)
    h, w = gray.shape
    ds_w, ds_h = max(16, w // 4), max(16, h // 4)
    small = cv2.resize(gray, (ds_w, ds_h), interpolation=cv2.INTER_AREA)
    kernel = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (15, 15))
    bg_small = cv2.morphologyEx(small, cv2.MORPH_CLOSE, kernel)
    bg_small = cv2.GaussianBlur(bg_small, (9, 9), 0)
    bg = cv2.resize(bg_small, (w, h), interpolation=cv2.INTER_LINEAR)

    # Normalize illumination so paper background becomes clean white while text stays dark
    norm = cv2.divide(gray, np.maximum(bg, 1), scale=255)
    clahe = cv2.createCLAHE(clipLimit=1.8, tileGridSize=(8, 8))
    boosted = clahe.apply(norm)

    # Subtle unsharp mask for sharp Greek diacritics & digits
    blur = cv2.GaussianBlur(boosted, (0, 0), 1.0)
    sharp = cv2.addWeighted(boosted, 1.35, blur, -0.35, 0)
    return cv2.cvtColor(sharp, cv2.COLOR_GRAY2BGR)


def rotate_image_90(img_bgr, deg: int):
    import cv2

    if deg == 90:
        return cv2.rotate(img_bgr, cv2.ROTATE_90_CLOCKWISE)
    if deg == 180:
        return cv2.rotate(img_bgr, cv2.ROTATE_180)
    if deg == 270:
        return cv2.rotate(img_bgr, cv2.ROTATE_90_COUNTERCLOCKWISE)
    return img_bgr


def quality_rank(score: float, alnum: int) -> float:
    return score * min(alnum, 250)


def rescue_low_quality_page(engine, orig_img, best_text, best_score, best_alnum, already_enhanced, auto_rotate_enabled):
    """
    Only runs when the initial pass produced low confidence or very little text.
    Tries scan enhancement (if not already enhanced) and 90/180/270-degree rotation
    rescue so sideways/upside-down or faded receipts are read accurately!
    """
    best_rot = 0
    best_enh = already_enhanced
    best_rank = quality_rank(best_score, best_alnum)

    # 1) Contrast/background enhancement rescue on upright image
    work_img = orig_img
    if not already_enhanced and (best_score < 0.72 or best_alnum < 20):
        enh_img = enhance_scan_image(orig_img)
        res_list = engine.predict(enh_img)
        if res_list:
            t, s, a = extract_text_and_metrics(res_list[0])
            r = quality_rank(s, a)
            if r > best_rank * 1.05:
                best_text, best_score, best_alnum, best_rank = t, s, a, r
                best_enh = True
                work_img = enh_img

    # 2) Smart orientation rescue if text is still sparse or low-confidence
    if not auto_rotate_enabled and (best_alnum < 16 or best_score < 0.62):
        for deg in (90, 180, 270):
            rot_img = rotate_image_90(work_img, deg)
            res_list = engine.predict(rot_img)
            if res_list:
                t, s, a = extract_text_and_metrics(res_list[0])
                r = quality_rank(s, a)
                if r > best_rank * 1.15 and a >= 10:
                    best_text, best_score, best_alnum, best_rank = t, s, a, r
                    best_rot = deg
                    # Stop early if we found a clearly legible orientation
                    if s >= 0.80 and a >= 35:
                        break

    return best_text, best_score, best_rot, best_enh


def process_images_batch(engine, image_paths, auto_rotate_enabled):
    """
    Loads images (with adaptive enhancement only when needed), runs batched GPU/CPU
    inference in one call, and applies smart quality/orientation rescue only to
    individual pages that scored poorly.
    """
    loaded = []
    valid_indices = []
    infer_inputs = []
    results_out = [None] * len(image_paths)

    for idx, p in enumerate(image_paths):
        if not p or not os.path.isfile(p):
            results_out[idx] = {"text": "", "score": 0.0, "rotated": 0, "enhanced": False, "error": f"Image not found: {p}"}
            continue
        img = load_image_unicode(p)
        if img is None:
            results_out[idx] = {"text": "", "score": 0.0, "rotated": 0, "enhanced": False, "error": f"Failed to decode image: {p}"}
            continue

        enh = False
        inp = img
        if needs_scan_enhancement(img):
            inp = enhance_scan_image(img)
            enh = True

        loaded.append((idx, img, enh))
        valid_indices.append(idx)
        infer_inputs.append(inp)

    if not infer_inputs:
        return results_out

    # Batched prediction (single call for multi-page PDFs -> high GPU throughput!)
    batch_preds = engine.predict(infer_inputs if len(infer_inputs) > 1 else infer_inputs[0])

    for (orig_idx, orig_img, enh), pred in zip(loaded, batch_preds):
        text, score, alnum = extract_text_and_metrics(pred)
        rot = 0
        # Trigger smart rescue only if this page struggled
        if alnum < 16 or score < 0.72:
            text, score, rot, enh = rescue_low_quality_page(
                engine, orig_img, text, score, alnum, enh, auto_rotate_enabled
            )
        results_out[orig_idx] = {
            "text": text,
            "score": round(float(score), 3),
            "rotated": rot,
            "enhanced": enh,
        }

    return results_out


def extract_boxes_and_metrics(res, img_w: int, img_h: int):
    """Return normalized [x1, y1, x2, y2] bounding boxes (0..1) + text + score."""
    if res is None or img_w <= 0 or img_h <= 0:
        return [], 0.0, 0

    try:
        rec_texts = res["rec_texts"]
    except Exception:
        rec_texts = getattr(res, "rec_texts", None) or []
    if not rec_texts:
        return [], 0.0, 0

    try:
        rec_scores = res["rec_scores"]
    except Exception:
        rec_scores = []

    polys = None
    for key in ("rec_polys", "dt_polys", "rec_boxes"):
        try:
            candidate = res[key]
            if candidate is not None and len(candidate) == len(rec_texts):
                polys = candidate
                break
        except Exception:
            continue

    boxes = []
    scores = []
    alnum = 0
    for idx, raw_text in enumerate(rec_texts):
        text = str(raw_text).strip()
        if not text:
            continue
        score = 1.0
        if rec_scores is not None and idx < len(rec_scores):
            try:
                score = float(rec_scores[idx])
                if score < 0.22:
                    continue
            except Exception:
                score = 1.0
        scores.append(score)
        alnum += sum(1 for ch in text if ch.isalnum())

        x1, y1, x2, y2 = 0.05, min(0.95, idx * 0.03), 0.95, min(0.98, idx * 0.03 + 0.025)
        if polys is not None and idx < len(polys):
            poly = polys[idx]
            try:
                if len(poly) == 4 and not hasattr(poly[0], "__len__"):
                    px1, py1, px2, py2 = map(float, poly)
                else:
                    px1, py1, px2, py2 = poly_bounds(poly)
                x1 = max(0.0, min(1.0, px1 / img_w))
                y1 = max(0.0, min(1.0, py1 / img_h))
                x2 = max(0.0, min(1.0, px2 / img_w))
                y2 = max(0.0, min(1.0, py2 / img_h))
            except Exception:
                pass
        boxes.append({
            "text": text,
            "x1": round(x1, 5),
            "y1": round(y1, 5),
            "x2": round(x2, 5),
            "y2": round(y2, 5),
            "score": round(score, 3),
        })

    avg_score = (sum(scores) / len(scores)) if scores else 0.0
    return boxes, avg_score, alnum


def process_image_boxes(engine, img_path: str, detect_rotation: bool):
    """Run OCR and return normalized boxes + detected clockwise rotation (0/90/180/270)."""
    if not img_path or not os.path.isfile(img_path):
        return None, f"Image not found: {img_path}"
    img = load_image_unicode(img_path)
    if img is None:
        return None, f"Failed to decode image: {img_path}"

    work = enhance_scan_image(img) if needs_scan_enhancement(img) else img
    h, w = work.shape[:2]
    res_list = engine.predict(work)
    best_boxes, best_score, best_alnum = extract_boxes_and_metrics(res_list[0] if res_list else None, w, h)
    best_rot = 0
    best_rank = quality_rank(best_score, best_alnum)

    if detect_rotation and (best_alnum < 24 or best_score < 0.72):
        for deg in (90, 180, 270):
            rot_img = rotate_image_90(work, deg)
            rh, rw = rot_img.shape[:2]
            rlist = engine.predict(rot_img)
            b, s, a = extract_boxes_and_metrics(rlist[0] if rlist else None, rw, rh)
            r = quality_rank(s, a)
            if r > best_rank * 1.15 and a >= 8:
                best_boxes, best_score, best_alnum, best_rank = b, s, a, r
                best_rot = deg
                if s >= 0.82 and a >= 35:
                    break

    return {
        "boxes": best_boxes,
        "rotated": best_rot,
        "score": round(float(best_score), 3),
    }, None


def resolve_device(requested_device: str) -> str:
    dev = (requested_device or "auto").strip().lower()
    if dev in ("cpu", "gpu", "gpu:0", "gpu:1"):
        return dev
    try:
        import paddle

        if paddle.device.is_compiled_with_cuda():
            try:
                if paddle.device.cuda.device_count() > 0:
                    return "gpu:0"
            except Exception:
                pass
    except Exception:
        pass
    return "cpu"


def create_paddle_ocr_engine(args):
    os.environ.setdefault("PADDLE_PDX_DISABLE_MODEL_SOURCE_CHECK", "True")

    if args.paddleocr_dir and os.path.isdir(args.paddleocr_dir):
        if args.paddleocr_dir not in sys.path:
            sys.path.insert(0, args.paddleocr_dir)

    try:
        import paddle  # noqa: F401
        from paddleocr import PaddleOCR
    except Exception as exc:
        py_ver = f"{sys.version_info.major}.{sys.version_info.minor}"
        raise RuntimeError(
            f"PaddleOCR Python dependencies are missing in {sys.executable} (Python {py_ver}): {exc}. "
            "Run scripts\\setup_paddleocr.ps1 to install PaddlePaddle + PaddleX (Python 3.12 recommended), "
            "or switch OCR Engine back to Tesseract in Settings."
        ) from exc

    lang = normalize_lang(args.lang)
    device = resolve_device(args.device)
    cpu_threads = args.cpu_threads
    if cpu_threads <= 0:
        cores = os.cpu_count() or 4
        cpu_threads = max(2, min(10, cores // 2))

    auto_rotate = bool(args.auto_rotate)
    fast_mode = bool(args.fast)

    init_kwargs = {
        "use_doc_orientation_classify": auto_rotate,
        "use_doc_unwarping": False,
        "use_textline_orientation": auto_rotate,
        "device": device,
        "cpu_threads": cpu_threads,
        "enable_mkldnn": (device == "cpu"),
        "text_recognition_batch_size": 32 if device.startswith("gpu") else 16,
    }

    det_name = None
    rec_name = None

    if fast_mode:
        try:
            dummy = object.__new__(PaddleOCR)
            resolved_det, resolved_rec = dummy._get_ocr_model_names(lang, "PP-OCRv5")
            if resolved_det and resolved_rec:
                det_name = "PP-OCRv5_mobile_det"
                rec_name = resolved_rec
                init_kwargs["text_detection_model_name"] = det_name
                init_kwargs["text_recognition_model_name"] = rec_name
            else:
                init_kwargs["lang"] = lang
        except Exception:
            init_kwargs["lang"] = lang
    else:
        init_kwargs["lang"] = lang

    engine = PaddleOCR(**init_kwargs)
    det_used = engine._params.get("text_detection_model_name") or det_name or "default_det"
    rec_used = engine._params.get("text_recognition_model_name") or rec_name or "default_rec"
    return engine, device, det_used, rec_used


def main():
    proto_out = setup_clean_protocol_stdout()

    parser = argparse.ArgumentParser(description="DocVault persistent PaddleOCR worker")
    parser.add_argument("--paddleocr-dir", default="", help="Path to PaddleOCR-main directory")
    parser.add_argument("--lang", default="el", help="PaddleOCR language (default: el for Greek+English)")
    parser.add_argument("--fast", type=int, default=1, help="1 = PP-OCRv5_mobile_det (fast), 0 = server det")
    parser.add_argument("--device", default="auto", help="auto | cpu | gpu:0")
    parser.add_argument("--cpu-threads", type=int, default=0, help="CPU threads (0 = auto)")
    parser.add_argument("--auto-rotate", type=int, default=0, help="1 = enable orientation classification")
    args = parser.parse_args()

    try:
        engine, device, det_used, rec_used = create_paddle_ocr_engine(args)
    except Exception as exc:
        traceback.print_exc(file=sys.stderr)
        send_json(proto_out, {"type": "error", "error": str(exc)})
        return 1

    send_json(
        proto_out,
        {
            "type": "ready",
            "device": device,
            "det": det_used,
            "rec": rec_used,
        },
    )

    stdin_stream = open(sys.stdin.fileno(), "r", encoding="utf-8", errors="replace", closefd=False)
    auto_rotate_enabled = bool(args.auto_rotate)

    try:
        for raw_line in stdin_stream:
            line = raw_line.strip()
            if not line:
                continue
            try:
                req = json.loads(line)
            except Exception as exc:
                send_json(proto_out, {"ok": False, "error": f"Invalid JSON request: {exc}"})
                continue

            cmd = req.get("cmd", "")
            if cmd == "quit":
                send_json(proto_out, {"ok": True})
                break
            if cmd == "ping":
                send_json(proto_out, {"ok": True, "pong": True})
                continue

            if cmd == "ocr":
                img_path = req.get("image_path", "")
                try:
                    batch_res = process_images_batch(engine, [img_path], auto_rotate_enabled)
                    item = batch_res[0]
                    if "error" in item:
                        send_json(proto_out, {"ok": False, "error": item["error"]})
                    else:
                        send_json(
                            proto_out,
                            {
                                "ok": True,
                                "text": item["text"],
                                "score": item["score"],
                                "rotated": item["rotated"],
                                "enhanced": item["enhanced"],
                            },
                        )
                except Exception as exc:
                    traceback.print_exc(file=sys.stderr)
                    send_json(proto_out, {"ok": False, "error": f"PaddleOCR inference error: {exc}"})
                continue

            if cmd == "ocr_batch":
                paths = req.get("image_paths", [])
                if not isinstance(paths, list) or not paths:
                    send_json(proto_out, {"ok": False, "error": "image_paths must be a non-empty list"})
                    continue
                try:
                    batch_res = process_images_batch(engine, paths, auto_rotate_enabled)
                    send_json(proto_out, {"ok": True, "results": batch_res})
                except Exception as exc:
                    traceback.print_exc(file=sys.stderr)
                    send_json(proto_out, {"ok": False, "error": f"PaddleOCR batch inference error: {exc}"})
                continue

            if cmd == "ocr_boxes":
                img_path = req.get("image_path", "")
                detect_rot = bool(req.get("detect_rotation", True))
                try:
                    data, err = process_image_boxes(engine, img_path, detect_rot)
                    if err:
                        send_json(proto_out, {"ok": False, "error": err})
                    else:
                        send_json(proto_out, {"ok": True, **data})
                except Exception as exc:
                    traceback.print_exc(file=sys.stderr)
                    send_json(proto_out, {"ok": False, "error": f"PaddleOCR boxes error: {exc}"})
                continue

            send_json(proto_out, {"ok": False, "error": f"Unknown command: {cmd}"})
    finally:
        try:
            engine.close()
        except Exception:
            pass

    return 0


if __name__ == "__main__":
    sys.exit(main())
