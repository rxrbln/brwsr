#!/usr/bin/env python3
"""Top-100 real-world website loading, crash, JS error & visual-coverage harness for brwsr.

Usage:
  python3 tests/run_top100.py [--compare old/report.json] [brwsr_bin] [out_dir] [workers] [timeout_s] [filter ...]

The exit code is 1 after a crash or timeout, or if a site is worse than in the old report.
"""
import concurrent.futures
import json
import os
import re
import signal
import struct
import subprocess
import sys
import time
import zlib

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_SITES_FILE = os.path.join(SCRIPT_DIR, "top100_sites.txt")

EVAL_SNIPPET = r"""
(() => {
  const txt = (document.body && document.body.innerText) ? document.body.innerText.trim() : '';
  const els = document.querySelectorAll('*').length;
  const imgs = document.querySelectorAll('img').length;
  let loadedImgs = 0;
  document.querySelectorAll('img').forEach(i => { if (i.complete && i.naturalWidth > 0) loadedImgs++; });
  return JSON.stringify({
    title: (document.title || '').slice(0, 80),
    url: (location.href || '').slice(0, 120),
    els,
    imgs,
    loadedImgs,
    textLen: txt.length,
    sample: txt.replace(/\s+/g, ' ').slice(0, 120)
  });
})()
"""


def load_sites(path=DEFAULT_SITES_FILE):
    sites = []
    with open(path, "r", encoding="utf-8") as f:
        for line in f:
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            parts = s.split(None, 1)
            if len(parts) == 2:
                sites.append((parts[0], parts[1]))
    return sites


def analyze_png_diversity(path):
    """Return (non_bg_ratio, unique_quantized_colors) from an RGBA PNG."""
    try:
        with open(path, "rb") as f:
            data = f.read()
        if data[:8] != b"\x89PNG\r\n\x1a\n":
            return 0.0, 0
        pos = 8
        w = h = 0
        idat = bytearray()
        while pos + 8 <= len(data):
            length, ctype = struct.unpack(">I4s", data[pos:pos + 8])
            chunk = data[pos + 8:pos + 8 + length]
            pos += 12 + length
            if ctype == b"IHDR":
                w, h = struct.unpack(">II", chunk[:8])
            elif ctype == b"IDAT":
                idat.extend(chunk)
            elif ctype == b"IEND":
                break
        if w <= 0 or h <= 0:
            return 0.0, 0
        raw = zlib.decompress(bytes(idat))
        stride = w * 4 + 1
        colors = set()
        bg = None
        non_bg = 0
        total = 0
        for y in range(0, h, 8):
            row = y * stride + 1
            for x in range(0, w, 8):
                off = row + x * 4
                if off + 3 >= len(raw):
                    continue
                c = (raw[off] >> 4, raw[off + 1] >> 4, raw[off + 2] >> 4)
                if bg is None:
                    bg = c
                if c != bg:
                    non_bg += 1
                colors.add(c)
                total += 1
        return (non_bg / max(1, total)), len(colors)
    except Exception:
        return -1.0, 0


def run_one(args):
    name, url, brwsr_bin, out_dir, timeout_s = args
    png_path = os.path.join(out_dir, f"{name}.png")
    if os.path.exists(png_path):
        os.remove(png_path)  # an old picture must not count for this run
    t0 = time.perf_counter()
    cmd = [
        brwsr_bin, "--headless", "--size", "1280x800",
        "--dump-png", png_path,
        "--eval", EVAL_SNIPPET,
        url,
    ]
    res = {
        "name": name,
        "url": url,
        "rc": None,
        "signal": None,
        "timeout": False,
        "time_s": 0.0,
        "js_errors": [],
        "js_error_count": 0,
        "stderr_tail": "",
        "dom": {},
        "non_bg": 0.0,
        "colors": 0,
        "png": png_path,
    }
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout_s)
        res["rc"] = p.returncode
        if p.returncode < 0:
            try:
                res["signal"] = signal.Signals(-p.returncode).name
            except Exception:
                res["signal"] = str(-p.returncode)
        out_lines = [ln.strip() for ln in (p.stdout or "").splitlines() if ln.strip()]
        for ln in reversed(out_lines):
            if ln.startswith("{") and ln.endswith("}"):
                try:
                    res["dom"] = json.loads(ln)
                    break
                except Exception:
                    pass
        err_lines = [ln.strip() for ln in (p.stderr or "").splitlines() if ln.strip()]
        js_errs = [ln for ln in err_lines if any(k in ln for k in (
            "Error", "error", "Exception", "TypeError", "ReferenceError",
            "SyntaxError", "RangeError", "failed", "JIT"
        ))]
        res["js_errors"] = js_errs[:12]
        res["js_error_count"] = len(js_errs)
        res["stderr_tail"] = "\n".join(err_lines[-6:])
    except subprocess.TimeoutExpired:
        res["timeout"] = True
        res["rc"] = -999
    res["time_s"] = round(time.perf_counter() - t0, 2)
    if os.path.exists(png_path):
        nb, nc = analyze_png_diversity(png_path)
        res["non_bg"] = round(nb, 3)
        res["colors"] = nc
    return res


def is_blank(r):
    return r["rc"] == 0 and (r["non_bg"] < 0.02 or r["dom"].get("textLen", 0) < 20)


def worse(old, new):
    """What is worse than in an old result: new kinds of errors, or less than half of the content."""
    out = []
    if old["rc"] == 0 and new["rc"] != 0:
        out.append("timeout" if new["timeout"] else f"ends with {new['signal'] or new['rc']}")
    kind = re.compile(r"\b\w*Error: [^\n]{0,80}")
    # A line and column move with each edition of a page
    kinds = lambda r: dict.fromkeys(re.sub(r":\d+:\d+|\s+\|.*", "", k) for ln in r["js_errors"] for k in kind.findall(ln))
    known = kinds(old)
    for k in kinds(new):
        if k not in known:
            out.append("new " + k)
    if new["rc"] == 0:
        for key in ("els", "textLen"):
            a, b = old["dom"].get(key, 0), new["dom"].get(key, 0)
            if a >= 100 and b < a / 2:
                out.append(f"{key} {a} -> {b}")
        if is_blank(new) and not is_blank(old):
            out.append("blank")
    return out


def main():
    old = {}
    if "--compare" in sys.argv:
        i = sys.argv.index("--compare")
        with open(sys.argv[i + 1], encoding="utf-8") as f:
            old = {r["name"]: r for r in json.load(f)}
        del sys.argv[i:i + 2]
    brwsr_bin = sys.argv[1] if len(sys.argv) > 1 else "./build/brwsr"
    out_dir = sys.argv[2] if len(sys.argv) > 2 else "/tmp/brwsr_top100"
    workers = int(sys.argv[3]) if len(sys.argv) > 3 else 6
    timeout_s = int(sys.argv[4]) if len(sys.argv) > 4 else 35
    subset = sys.argv[5:]
    os.makedirs(out_dir, exist_ok=True)
    sites = load_sites()
    if subset:
        sites = [s for s in sites if any(f in s[0] or f in s[1] for f in subset)]
    tasks = [(n, u, brwsr_bin, out_dir, timeout_s) for (n, u) in sites]
    results = []
    t_all = time.perf_counter()
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
        futs = [ex.submit(run_one, t) for t in tasks]
        for i, fut in enumerate(concurrent.futures.as_completed(futs), 1):
            r = fut.result()
            results.append(r)
            if r["timeout"]:
                tag = "TIMEOUT"
            elif r["rc"] != 0:
                tag = "CRASH:" + str(r["signal"] or r["rc"])
            else:
                tag = "BLANK" if is_blank(r) else "OK"
            els = r["dom"].get("els", 0)
            txt = r["dom"].get("textLen", 0)
            print(
                f"[{i:3d}/{len(tasks)}] {tag:11s} {r['time_s']:5.1f}s "
                f"els={els:4d} txt={txt:5d} bg={r['non_bg']:.2f} col={r['colors']:3d} "
                f"err={r['js_error_count']:2d} {r['name']} ({r['url']})",
                flush=True,
            )
    total_s = round(time.perf_counter() - t_all, 1)
    report_path = os.path.join(out_dir, "report.json")
    with open(report_path, "w", encoding="utf-8") as f:
        json.dump(results, f, indent=2)
    crashes = [r for r in results if r["rc"] not in (0, -999)]
    timeouts = [r for r in results if r["timeout"]]
    blank = [r for r in results if is_blank(r)]
    errors = [r for r in results if r["js_error_count"]]
    print(f"\nDone {len(results)} sites in {total_s}s -> {report_path}")
    print(f"Summary: OK={len(results)-len(crashes)-len(timeouts)-len(blank)}, CRASHES={len(crashes)}, TIMEOUTS={len(timeouts)}, LOW_CONTENT/BLANK={len(blank)}, "
          f"JS_ERRORS={sum(r['js_error_count'] for r in errors)} on {len(errors)} sites")
    lost = [(r["name"], w) for r in sorted(results, key=lambda r: r["name"]) if r["name"] in old and (w := worse(old[r["name"]], r))]
    for name, w in lost:
        print(f"WORSE {name}: {'; '.join(w)}")
    return 1 if crashes or timeouts or lost or not results else 0


if __name__ == "__main__":
    sys.exit(main())
