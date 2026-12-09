"""Web app tests of the Best model (Cohere Transcribe 2 Nano, 4-bit, models/cohere_nano.q4.tstt) in headless Chrome.

  python web/tests/test_web_best.py [--shots DIR] [--chrome-channel chrome] [--threads 4]

Needs Playwright and Google Chrome, numpy, soundfile, jiwer, node, the WASM builds (make wasm), the model in models/
and LibriSpeech under data/librispeech. No native build is needed, so it also runs on Windows. Checks:
  1. ?model=best with the service worker on (cross-origin isolated, threaded build): the page loads the Cohere build
     of the library (tstt-lib-cohere-*-mt.wasm), downloads the model as chunks (manifest + <= 24 MiB parts, never the
     whole file), and its finals are byte-identical to the one-thread Node run of the same build (wasm_lib_run.mjs,
     TSTT_LANG=en). Then from Cache Storage after a reload: same finals, no chunk fetched again.
  2. UI: picking Best shows its size and the language picker (English by default), the status line names the model
     and the language; on a phone, picking Best warns that it is for desktop browsers.
  3. Switching back to Accurate (or Tiny, whichever model file exists) starts a new engine worker on the default
     library build (tstt-lib-<variant>-mt.wasm, not the Cohere one), and that model transcribes.
"""
import argparse
import asyncio
import base64
import json
import os
import subprocess
import sys
import tempfile
import time
from urllib.parse import urlparse

import numpy as np
from playwright.async_api import async_playwright

HERE = os.path.dirname(os.path.abspath(__file__))
WEB = os.path.dirname(HERE)
ENGINE = os.path.dirname(WEB)
sys.path.insert(0, os.path.join(ENGINE, "demo", "tests"))
from test_stream import build_audio, free_port  # noqa: E402

BEST = os.path.join(ENGINE, "models", "cohere_nano.q4.tstt")
OTHER = [("accurate", os.path.join(ENGINE, "models", "accurate.q8.tstt")),
         ("tiny", os.path.join(ENGINE, "models", "ctc_small.q8.tstt"))]
CHUNK = 24 << 20
fails = []
FEED = """async (b64) => { const b = Uint8Array.from(atob(b64), c => c.charCodeAt(0));
    return await tsttWeb.transcribeSamples(new Float32Array(b.buffer)); }"""


def check(ok, msg):
    print(("ok   " if ok else "FAIL ") + msg, flush=True)
    if not ok:
        fails.append(msg)


def node_stream(variant, f32, model, lang=""):
    r = subprocess.run(["node", "--no-warnings", os.path.join(HERE, "wasm_lib_run.mjs"), variant, model, "stream", f32],
                       capture_output=True, text=True, check=True, env={**os.environ, "TSTT_LANG": lang})
    return json.loads(r.stdout)["segments"]


async def new_page(browser, w=1280, h=800, mobile=False):
    ctx = await browser.new_context(viewport={"width": w, "height": h}, bypass_csp=True, is_mobile=mobile,
                                    has_touch=mobile, device_scale_factor=2 if mobile else 1)
    reqs = []
    ctx.on("request", lambda r: reqs.append(r))
    page = await ctx.new_page()
    page.on("pageerror", lambda e: fails.append(f"page error: {e}"))
    return ctx, page, reqs


async def open_isolated(page, url):
    await page.goto(url)
    await asyncio.sleep(2.5)  # the service worker's one reload (cross-origin isolation)
    await page.wait_for_function("self.crossOriginIsolated === true", timeout=15000)
    await page.wait_for_function("!!(window.tsttWeb && tsttWeb.transcribeSamples)")


async def main(a):
    if not os.path.exists(BEST):
        print("skip: models/cohere_nano.q4.tstt not found")
        return 0
    other = next(((k, p) for k, p in OTHER if os.path.exists(p)), None)
    tmp = tempfile.mkdtemp()
    audio, utts = build_audio(3, 1.5, 7, False)
    audio = np.clip(audio, -1, 1).astype(np.float32)
    f32 = os.path.join(tmp, "a.f32")
    audio.tofile(f32)
    b64 = base64.b64encode(audio.tobytes()).decode()
    want = node_stream("cohere-relaxed", f32, BEST, "en")
    n_parts = (os.path.getsize(BEST) + CHUNK - 1) // CHUNK
    shot = (lambda n: os.path.join(a.shots, n)) if a.shots else (lambda n: None)
    if a.shots:
        os.makedirs(a.shots, exist_ok=True)
    results = {}
    port = free_port()
    srv = subprocess.Popen([sys.executable, os.path.join(WEB, "serve.py"), "--port", str(port)], stdout=subprocess.PIPE,
                           text=True)
    srv.stdout.readline()
    base = f"http://127.0.0.1:{port}/"
    try:
        async with async_playwright() as p:
            browser = await p.chromium.launch(channel=a.chrome_channel, headless=True)
            # ------------------------------------------------------------ 1. Best: Cohere build, chunks, parity, cache
            ctx, page, reqs = await new_page(browser)
            await open_isolated(page, f"{base}?model=best&threads={a.threads}")
            t0 = time.time()
            r = await page.evaluate(FEED, b64)
            info = r["info"]
            check(r["finals"] == want, f"best: {len(want)} finals byte-identical to the one-thread Node run "
                                       f"(page: build {info['variant']}, {info['threads']} threads)")
            check(info["variant"].startswith("cohere-") and info["variant"].endswith("-mt") and info["threads"] > 1,
                  "best: the page runs the threaded Cohere build")
            paths = [urlparse(x.url).path for x in reqs]
            libs = sorted({x.split("/")[-1] for x in paths if x.endswith(".wasm")})
            check(libs and all(x.startswith("tstt-lib-cohere-") for x in libs), f"best: only Cohere library builds fetched ({libs})")
            parts = sorted({x for x in paths if ".tstt.part" in x})
            check(len(parts) == n_parts and not any(x.endswith("cohere_nano.q4.tstt") for x in paths),
                  f"best: chunked download ({len(parts)} of {n_parts} chunks, never the whole file)")
            results["first"] = {"load_ms": round(r["load_ms"]), "speed_x": round(r["final_speed"], 1),
                                "heap_mb": round(info["memory"]["heap"] / 1e6), "build": info["variant"],
                                "threads": info["threads"], "wall_s": round(time.time() - t0, 1)}
            if a.shots:
                await page.screenshot(path=shot("best-transcript-desktop.png"))
            n0 = len(reqs)
            await page.reload()
            await asyncio.sleep(1)
            await page.wait_for_function("!!(window.tsttWeb && tsttWeb.transcribeSamples)")
            r2 = await page.evaluate(FEED, b64)
            again = [x for x in reqs[n0:] if ".tstt.part" in x.url]
            check(r2["info"]["cached"] and not again and r2["finals"] == want,
                  f"best: from Cache Storage after a reload (cached {r2['info']['cached']}, {len(again)} chunks fetched "
                  f"again, same finals {r2['finals'] == want})")
            results["cached"] = {"load_ms": round(r2["load_ms"]), "speed_x": round(r2["final_speed"], 1)}
            status = await page.inner_text("#status")
            check("Best model, English" in status, f"best: the status line names the model and language ({status!r})")
            # ------------------------------------------------------------ 3. switch back to the default build
            if other:
                k, _ = other
                n1 = len(reqs)
                await page.click(f"#models button[data-model={k}]")
                hidden = await page.evaluate("document.getElementById('lang').hidden")
                check(hidden, f"{k}: the language picker is hidden")
                r3 = await page.evaluate(FEED, b64)
                libs = sorted({urlparse(x.url).path.split("/")[-1] for x in reqs[n1:] if x.url.endswith(".wasm")})
                check(r3["info"]["id"] == k and libs and not any("cohere" in x for x in libs) and r3["finals"],
                      f"{k} after Best: a new worker on the default build ({libs}), {len(r3['finals'])} finals, "
                      f"heap {r3['info']['memory']['heap'] / 1e6:.0f} MB")
                results["after_switch"] = {"model": k, "heap_mb": round(r3["info"]["memory"]["heap"] / 1e6)}
            await ctx.close()
            # ------------------------------------------------------------ 2. UI: choice, language, phone warning
            ctx, page, _ = await new_page(browser)
            await page.goto(base + "?model=tiny")
            await page.wait_for_function("!!window.tsttWeb && tsttWeb.state !== 'boot'")
            check(await page.evaluate("document.getElementById('lang').hidden"), "ui: no language picker for Tiny")
            await page.click("#models button[data-model=best]")
            await asyncio.sleep(0.3)
            hint = await page.inner_text("#hint")
            lang = await page.evaluate("[document.getElementById('lang').hidden, document.getElementById('lang').value]")
            check("257 MB" in hint and lang == [False, "en"], f"ui: picking Best shows its size ({hint!r}) and the "
                                                              f"language picker, English by default ({lang})")
            if a.shots:
                await page.screenshot(path=shot("best-choice-desktop.png"))
            await page.select_option("#lang", "auto")
            status = await page.inner_text("#status")
            check("Auto-detect" in status, f"ui: the status line follows the language picker ({status!r})")
            await page.select_option("#lang", "en")
            await ctx.close()
            ctx, page, _ = await new_page(browser, 390, 844, mobile=True)
            await page.goto(base + "?model=tiny")
            await page.wait_for_function("!!window.tsttWeb && tsttWeb.state !== 'boot'")
            await page.click("#models button[data-model=best]")
            await asyncio.sleep(0.3)
            hint = await page.inner_text("#hint")
            check("desktop" in hint, f"ui: on a phone, picking Best warns that it is for desktop browsers ({hint!r})")
            if a.shots:
                await page.screenshot(path=shot("best-choice-phone.png"))
            await ctx.close()
            await browser.close()
    finally:
        srv.terminate()
        srv.wait()
    print(json.dumps(results, indent=1))
    print("FAIL: " + "; ".join(fails) if fails else "PASS")
    return 1 if fails else 0


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--shots", help="save screenshots to this directory")
    ap.add_argument("--chrome-channel", default="chrome")
    ap.add_argument("--threads", type=int, default=4)
    sys.exit(asyncio.run(main(ap.parse_args())))
