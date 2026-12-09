"""Browser engine vs native engine on the same audio (no browser needed: runs in Node).

1. Files: the WASM library (web/wasm/tstt-lib-*.wasm through web/tstt-wasm.js, the code the page's worker runs) on
   LibriSpeech test-clean + test-other utterances.
   Must hold: identical transcripts to the WASM CLI (wasm/tstt-*.wasm, the documented WASM engine), SIMD128 ==
   relaxed SIMD, and the threaded builds (tstt-lib-*-mt.wasm, 4 threads, Node worker_threads) == one thread.
   Measured, not required: agreement with the native CLI build/tstt, and WER of both. Native and WASM are NOT always
   byte-identical: the native build lets clang contract a*b+c into FMA (WASM is built with -ffp-contract=off) and
   uses the platform libm (expf, logf, tanhf, sinf, cosf), whose last bits differ from wasi-libc's; int8 activation
   quantization can turn such a last-bit difference into a different token now and then.
2. Streams: recordings made of LibriSpeech utterances with quiet gaps, without gaps, and with a 5 s segment cap (to
   exercise the max-length cut). The browser path (web/segmenter.js fed in 50 ms chunks + WASM) vs the local-app path
   (demo/segmenter.py + build/libtstt via ctypes, what demo/server.py runs).
   Must hold: identical segment boundaries and end reasons. Texts: compared and reported like (1).

  .venv/bin/python web/tests/test_parity.py [--model models/ctc_small.q8.tstt] [--files 24] [--flags 256] [--lang en]
  (Accurate model: --model models/accurate.q8.tstt; --flags = load flags, e.g. 256 = TSTT_FLAG_FAST_LSTM, applied to
  the WASM runs only, so native agreement then shows the flag's effect. A Cohere model (cohere in the file name, e.g.
  models/cohere_nano.q4.tstt) runs on the Cohere library builds, tstt-lib-cohere-*.wasm, with --lang, default en)
Needs: make, make shared, make wasm (web/wasm/*.wasm), node 22+, LibriSpeech under data/librispeech (see
docs/BENCHMARKS.md). Exit status 0 = every "must hold" check passed.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile

import jiwer
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ENGINE = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ENGINE, "demo"))
sys.path.insert(0, os.path.join(ENGINE, "demo", "tests"))
import tstt  # noqa: E402
from segmenter import Segmenter  # noqa: E402
from test_stream import build_audio, norm  # noqa: E402

RUN = os.path.join(HERE, "wasm_lib_run.mjs")


FLAGS = "0"
LANG = ""


def node(*args):
    r = subprocess.run(["node", "--no-warnings", RUN, *args], capture_output=True, text=True,
                       env={**os.environ, "TSTT_FLAGS": FLAGS, "TSTT_LANG": LANG})
    if r.returncode:
        sys.exit(f"node failed: {r.stderr}")
    return r.stdout, r.stderr


def pick_files(n):
    out = []
    for name, k in (("test-clean", n * 2 // 3), ("test-other", n - n * 2 // 3)):
        rows = [l.split("\t") for l in open(os.path.join(ENGINE, "data/librispeech", name + ".tsv"))]
        step = max(1, len(rows) // k)
        out += [(r[1], r[3].strip().lower()) for r in rows[::step][:k]]
    return out


def native_stream(model, audio, **kw):
    seg, segs = Segmenter(**kw), []
    for i in range(0, len(audio), 800):
        segs += seg.feed(audio[i:i + 800])
    last = seg.flush()
    if last is not None:
        segs.append(last)
    return [{"start": s["start"], "end": s["end"], "reason": s["reason"], "text": model.transcribe(s["audio"])}
            for s in segs]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--model", default=os.path.join(ENGINE, "models", "ctc_small.q8.tstt"))
    ap.add_argument("--files", type=int, default=120)
    ap.add_argument("--flags", default="0")
    ap.add_argument("--threads", type=int, default=4, help="threads for the -mt builds")
    ap.add_argument("--lang", default="", help="Cohere models: language (default en)")
    a = ap.parse_args()
    global FLAGS, LANG
    FLAGS = a.flags
    cohere = "cohere" in os.path.basename(a.model)
    LANG = (a.lang or "en") if cohere else ""
    lang_args = ["--lang", LANG] if LANG else []
    pre = "cohere-" if cohere else ""
    fails = []
    mt = f"{pre}relaxed-mt@{a.threads}"

    picked = pick_files(a.files)
    files, refs = [p for p, _ in picked], [r for _, r in picked]
    r = subprocess.run([os.path.join(ENGINE, "build", "tstt"), "-m", a.model, *lang_args, *files], capture_output=True,
                       text=True)
    native = r.stdout.splitlines()
    assert r.returncode == 0 and len(native) == len(files), r.stderr
    lib = {}
    if a.flags != "0":  # the WASM CLI has no flag option: compare against the one-thread SIMD128 library instead
        wasm_cli = node(pre + "simd128", a.model, "files", *files)[0].splitlines()
    else:
        r = subprocess.run(["node", "--no-warnings", os.path.join(ENGINE, "wasm", "tstt.mjs"), "--simd128", "-m",
                            a.model, *lang_args, *files], capture_output=True, text=True)
        wasm_cli = r.stdout.splitlines()
        assert r.returncode == 0 and len(wasm_cli) == len(files), r.stderr
    for v in (pre + "simd128", pre + "relaxed", mt, f"{pre}simd128-mt@{a.threads}"):
        lib[v] = node(v, a.model, "files", *files)[0].splitlines()
        same = sum(x == y for x, y in zip(wasm_cli, lib[v]))
        print(f"files, web lib {v}: {same}/{len(files)} identical to the WASM CLI")
        if lib[v] != wasm_cli:
            fails.append(f"web lib {v} differs from the WASM CLI")
    same = sum(x == y for x, y in zip(native, lib[pre + "simd128"]))
    wer = lambda hyp: jiwer.wer([norm(x) for x in refs], [norm(x) for x in hyp])
    print(f"files, web lib vs native build/tstt: {same}/{len(files)} byte-identical; "
          f"WER native {wer(native):.4f}, web lib {wer(lib[pre + 'simd128']):.4f}")
    for x, y in zip(native, lib[pre + "simd128"]):
        if x != y:
            print(f"  native: {x}\n  wasm:   {y}")

    m = tstt.Model(a.model)
    if LANG:
        m.set_language(LANG)
    with tempfile.TemporaryDirectory() as tmp:
        cases = {"gaps": (6, False, {}), "continuous": (6, True, {}), "gaps, 5 s cap": (6, False, {"max_seg_s": 5.0})}
        for label, (n, cont, kw) in cases.items():
            audio, _ = build_audio(n, 1.5, 7, cont)
            audio = np.clip(audio, -1, 1).astype(np.float32)
            f = os.path.join(tmp, "a.f32")
            audio.tofile(f)
            want = native_stream(m, audio, **kw)
            for v in (pre + "simd128", pre + "relaxed", mt):
                got = json.loads(node(v, a.model, "stream", f, json.dumps(kw))[0])["segments"]
                bounds = lambda ss: [(s["start"], s["end"], s["reason"]) for s in ss]
                reasons = ",".join(s["reason"] for s in got)
                ok = bounds(got) == bounds(want)
                texts = sum(x["text"] == y["text"] for x, y in zip(got, want))
                print(f"stream {label} ({len(audio) / 16000:.1f} s), {v}: {len(got)} segments ({reasons}); boundaries "
                      f"{'identical' if ok else 'DIFFERENT'}; texts {texts}/{len(want)} byte-identical to native")
                if not ok:
                    fails.append(f"{v} stream {label}: segment boundaries differ")
            if kw and not any(s["reason"] == "max_len" for s in want):
                fails.append(f"stream {label} did not exercise the max_len cut")
    m.close()
    print("FAIL: " + "; ".join(fails) if fails else "PASS")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
