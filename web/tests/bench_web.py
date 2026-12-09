"""Benchmark the in-browser engine across browsers, models, WASM variants and thread counts (Playwright).

  .venv/bin/python web/tests/bench_web.py [--browsers chrome,firefox,webkit] [--models tiny,accurate,best]
      [--variants relaxed,simd128] [--threads 1,4] [--live] [--live-config JSON] [--throttle-mbit 100]
      [--no-native] [--json out.json]

For every combination, in a fresh browser context (empty Cache Storage), through the page (web/serve.py, service
worker on, so the page is cross-origin isolated when the browser honours the service worker's COOP/COEP):
  first load    prepare(): worker start, WASM fetch + compile, model download (from 127.0.0.1, or throttled by the
                server with --throttle-mbit), SHA-256 check of each chunk, load
  cached load   after a reload: the same from Cache Storage
  files         20 LibriSpeech test-clean utterances with 1.5 s gaps (about 3 min), fed through the page's segmenter
                and worker as fast as possible (tsttWeb.transcribeSamples): speed = audio s / decode s of the finals;
                WER vs the references, texts identical to the native engine (build/libtstt, same segments)
  live (--live) 6 utterances fed in real time, 50 ms chunks (tsttWeb.liveSamples): partial latency (a partial's
                arrival minus the moment its last audio sample was pushed), partials per second, final latency
                after the end of speech (final arrival minus the push of the segment's last speech sample; includes
                the segmenter's 700 ms of silence), and how long after the silence rule fired
  memory        wasm heap (memory.buffer.byteLength) and RSS of the browser's processes (sum over the process tree of
                this script, sampled every 200 ms): peak during the run and 3 s after it, above the same page before
                the model was loaded
Firefox and WebKit are Playwright's own builds (playwright install firefox webkit); Chrome is the installed one.
--live-config: live decoding settings for the live run (engine-worker.js DEFAULTS, e.g. '{"interval_ms": 500}').
--no-native: skip the comparison with the native engine (no build/libtstt, e.g. on Windows). RSS comes from `ps`, or
from psutil where there is no `ps` (Windows).
"""
import argparse
import asyncio
import base64
import json
import os
import subprocess
import sys
import threading
import time

import jiwer
import numpy as np
from playwright.async_api import async_playwright

HERE = os.path.dirname(os.path.abspath(__file__))
WEB = os.path.dirname(HERE)
ENGINE = os.path.dirname(WEB)
sys.path.insert(0, os.path.join(ENGINE, "demo"))
sys.path.insert(0, os.path.join(ENGINE, "demo", "tests"))
sys.path.insert(0, HERE)
import tstt  # noqa: E402
from test_stream import build_audio, free_port, norm  # noqa: E402
from test_parity import native_stream  # noqa: E402

MODEL_FILES = {"tiny": "ctc_small.q8.tstt", "accurate": "accurate.q8.tstt", "best": "cohere_nano.q4.tstt"}
SR = 16000


def tree_rss_kb(root):
    """RSS of the browser processes under `root` (the Playwright driver and the dev server are not counted)."""
    if sys.platform == "win32":
        import psutil
        total = 0
        for q in psutil.Process(root).children(recursive=True):
            try:
                if not q.name().lower().startswith(("node", "python")):
                    total += q.memory_info().rss
            except psutil.Error:
                pass
        return total // 1024
    out = subprocess.run(["ps", "-A", "-o", "pid=,ppid=,rss=,comm="], capture_output=True, text=True).stdout.split("\n")
    kids, rss = {}, {}
    for line in out:
        p = line.split(None, 3)
        if len(p) == 4:
            kids.setdefault(int(p[1]), []).append(int(p[0]))
            name = os.path.basename(p[3]).lower()
            rss[int(p[0])] = 0 if name.startswith(("node", "python")) else int(p[2])
    total, stack = 0, list(kids.get(root, []))
    while stack:
        q = stack.pop()
        total += rss.get(q, 0)
        stack += kids.get(q, [])
    return total


class RssSampler:
    def __init__(self):
        self.peak = 0
        self.on = True
        self.t = threading.Thread(target=self.run, daemon=True)
        self.t.start()

    def run(self):
        while self.on:
            self.peak = max(self.peak, tree_rss_kb(os.getpid()))
            time.sleep(0.2)

    def stop(self):
        self.on = False
        self.t.join()
        return self.peak


async def launch(p, name):
    if name == "chrome":
        return await p.chromium.launch(channel="chrome", headless=True)
    if name == "firefox":
        return await p.firefox.launch(headless=True)
    return await p.webkit.launch(headless=True)


async def ev(page, js, arg, timeout=600):
    return await asyncio.wait_for(page.evaluate(js, arg), timeout)


FEED = """async ([b64, hook]) => { const b = Uint8Array.from(atob(b64), c => c.charCodeAt(0));
    return await tsttWeb[hook](new Float32Array(b.buffer)); }"""


LIVE = """async ([b64, config]) => { const b = Uint8Array.from(atob(b64), c => c.charCodeAt(0));
    return await tsttWeb.liveSamples(new Float32Array(b.buffer), { config }); }"""


def live_stats(r):
    pushes, chunk = r["pushes"], r["chunk"]
    pushed_at = lambda sample: pushes[min(len(pushes) - 1, max(0, (sample + chunk - 1) // chunk - 1))]
    partial_lat, final_lat, after_rule, gaps = [], [], [], []
    last_t = {}
    for e in r["events"]:
        if e["kind"] == "partial":
            partial_lat.append(e["t"] - pushed_at(e["end"]))
            if e["seg"] in last_t:
                gaps.append(e["t"] - last_t[e["seg"]])
            last_t[e["seg"]] = e["t"]
        elif e["reason"] == "silence":
            speech_end = e["end"] - int(0.3 * SR)  # the segment keeps 300 ms of trailing silence
            final_lat.append(e["t"] - pushed_at(speech_end))
            after_rule.append(e["t"] - pushed_at(speech_end + int(0.7 * SR)))
    q = lambda xs, f: float(np.percentile(xs, f)) if xs else None
    return {"partials": len(partial_lat), "partial_latency_ms_median": q(partial_lat, 50),
            "partial_latency_ms_p90": q(partial_lat, 90), "partial_interval_ms_median": q(gaps, 50),
            "final_latency_ms_median": q(final_lat, 50), "final_latency_ms_max": max(final_lat) if final_lat else None,
            "final_after_silence_rule_ms_median": q(after_rule, 50),
            "partial_decode_ms_max": max([e["decode_ms"] for e in r["events"] if e["kind"] == "partial"] or [0])}


async def run_combo(p, bname, base, model, variant, threads, files, live, native_texts, refs):
    out = {"browser": bname, "model": model, "variant": variant, "threads_asked": threads}
    browser = await launch(p, bname)
    try:
        ctx = await browser.new_context(bypass_csp=True)
        page = await ctx.new_page()
        errors = []
        page.on("pageerror", lambda e: errors.append(str(e)))
        url = f"{base}?model={model}&variant={variant}&threads={threads}"
        await page.goto(url)
        await asyncio.sleep(2.5)  # service worker install + the one reload for cross-origin isolation
        await page.wait_for_function("!!(window.tsttWeb && tsttWeb.transcribeSamples)")
        out["isolated"] = await page.evaluate("self.crossOriginIsolated === true")
        await asyncio.sleep(1)
        idle_rss = tree_rss_kb(os.getpid())
        rss = RssSampler()
        r1 = await ev(page, FEED, [files["b64"], "transcribeSamples"])
        out["first_load_ms"] = round(r1["load_ms"])
        out["threads"] = r1["info"]["threads"]
        out["build"] = r1["info"]["variant"]
        out["heap_mb"] = round(r1["info"]["memory"]["heap"] / 1e6, 1)
        out["files_speed_x"] = round(r1["final_speed"], 1)
        hyp = [f["text"] for f in r1["finals"]]
        out["wer"] = round(jiwer.wer(norm(" ".join(refs)), norm(" ".join(hyp))), 4)
        if native_texts is not None:
            out["identical_to_native"] = f"{sum(a == b for a, b in zip(hyp, native_texts))}/{len(native_texts)}"
        await page.reload()
        await asyncio.sleep(1)
        await page.wait_for_function("!!(window.tsttWeb && tsttWeb.transcribeSamples)")
        r2 = await ev(page, FEED, [files["b64"], "transcribeSamples"])
        out["cached_load_ms"] = round(r2["load_ms"])
        out["cached"] = r2["info"]["cached"]
        out["files_speed_x_2nd"] = round(r2["final_speed"], 1)
        out["same_finals_2nd"] = [f["text"] for f in r2["finals"]] == hyp
        if live:
            rl = await ev(page, LIVE, [live["b64"], live["config"]])
            out.update(live_stats(rl))
            out["live_heap_mb"] = round((rl["memory"].get("heap") or 0) / 1e6, 1)
            lw = jiwer.wer(norm(" ".join(live["refs"])), norm(" ".join(e["text"] for e in rl["events"] if e["kind"] == "final")))
            out["live_wer"] = round(lw, 4)
        out["peak_rss_mb_above_idle"] = round((rss.stop() - idle_rss) / 1024)
        await asyncio.sleep(3)
        out["rss_mb_above_idle_after"] = round((tree_rss_kb(os.getpid()) - idle_rss) / 1024)
        out["status"] = await page.inner_text("#status")
        if errors:
            out["errors"] = errors
        await ctx.close()
    except Exception as e:  # report and continue with the next combination
        out["error"] = str(e)[:300]
    finally:
        await browser.close()
    return out


async def main(a):
    audio, utts = build_audio(20, 1.5, 11, False, min_s=2.0, max_s=19.0)
    audio = np.clip(audio, -1, 1).astype(np.float32)
    files = {"b64": base64.b64encode(audio.tobytes()).decode(), "sec": len(audio) / SR}
    refs = [u["ref"] for u in utts]
    laudio, lutts = build_audio(6, 1.5, 3, False)
    laudio = np.clip(laudio, -1, 1).astype(np.float32)
    live = {"b64": base64.b64encode(laudio.tobytes()).decode(), "refs": [u["ref"] for u in lutts],
            "config": json.loads(a.live_config) if a.live_config else None} if a.live else None
    natives = {m: None for m in a.models.split(",")}
    for m in [] if a.no_native else a.models.split(","):
        mm = tstt.Model(os.path.join(ENGINE, "models", MODEL_FILES[m]))
        natives[m] = [s["text"] for s in native_stream(mm, audio)]
        mm.close()
    print(f"files: {files['sec']:.1f} s of audio, {len(utts)} utterances; live: {len(laudio) / SR:.1f} s", flush=True)

    port = free_port()
    cmd = [sys.executable, os.path.join(WEB, "serve.py"), "--port", str(port)]
    if a.throttle_mbit:
        cmd += ["--throttle-mbit", str(a.throttle_mbit)]
    srv = subprocess.Popen(cmd, stdout=subprocess.PIPE, text=True)
    srv.stdout.readline()
    base = f"http://127.0.0.1:{port}/"
    results = []
    try:
        async with async_playwright() as p:
            for bname in a.browsers.split(","):
                for model in a.models.split(","):
                    for variant in a.variants.split(","):
                        for th in [int(x) for x in a.threads.split(",")]:
                            r = await run_combo(p, bname, base, model, variant, th, files,
                                                live if (a.live and variant == a.live_variant(bname)) else None,
                                                natives[model], refs)
                            results.append(r)
                            print(json.dumps(r), flush=True)
    finally:
        srv.terminate()
    if a.json:
        with open(a.json, "w") as f:
            json.dump(results, f, indent=1)


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--browsers", default="chrome,firefox,webkit")
    ap.add_argument("--models", default="tiny,accurate")
    ap.add_argument("--variants", default="relaxed,simd128")
    ap.add_argument("--threads", default="1,4")
    ap.add_argument("--live", action="store_true", help="also measure live latency (default variant per browser)")
    ap.add_argument("--live-config", default="")
    ap.add_argument("--no-native", action="store_true")
    ap.add_argument("--throttle-mbit", type=float, default=0)
    ap.add_argument("--json")
    args = ap.parse_args()
    args.live_variant = lambda b: "relaxed"
    asyncio.run(main(args))
