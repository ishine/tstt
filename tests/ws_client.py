"""Minimal client for `tstt serve` / demo/server.py (Python standard library only): streams a 16 kHz WAV over the
WebSocket protocol in 50 ms chunks, like the web page, and prints a JSON summary.

  python3 tests/ws_client.py --port 8765 file.wav [--pace 1] [--model NAME] [--lang CODE] [--origin URL] [--file]

--pace 1 sends in real time (0 = as fast as possible). --file uses the "file" message instead of live streaming.
Summary: the finals' text, number of partials, partial audio->text lag (time from sending the last sample a partial
covers to receiving it), speech end -> final latency, decode times. Exit status 1 if the server refused or sent an
error.
"""
import argparse
import json
import os
import struct
import sys
import time
import wave

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_serve_live import WS  # noqa: E402

SR = 16000


def read_wav(path):
    with wave.open(path) as w:
        assert w.getframerate() == SR and w.getsampwidth() == 2, "16 kHz PCM16 WAV expected"
        ch = w.getnchannels()
        raw = w.readframes(w.getnframes())
    x = struct.unpack(f"<{len(raw) // 2}h", raw)
    if ch > 1:
        x = [sum(x[i:i + ch]) / ch for i in range(0, len(x), ch)]
    return struct.pack(f"<{len(x)}f", *[v / 32768.0 for v in x])


def pct(xs, q):
    if not xs:
        return None
    xs = sorted(xs)
    k = (len(xs) - 1) * q / 100
    f = int(k)
    return round(xs[f] + (xs[min(f + 1, len(xs) - 1)] - xs[f]) * (k - f), 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("wav")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--pace", type=float, default=1.0)
    ap.add_argument("--model")
    ap.add_argument("--origin")
    ap.add_argument("--lang", help="language of a Cohere model (sent with start / file)")
    ap.add_argument("--file", action="store_true")
    a = ap.parse_args()
    audio = read_wav(a.wav)
    n = len(audio) // 4
    ws = WS(a.port, a.origin, timeout=60)
    if ws.status != 101:
        print(json.dumps({"error": f"handshake refused: HTTP {ws.status}"}))
        sys.exit(1)
    hello = ws.recv_json(until={"hello", "error"})[-1]
    if hello["type"] != "hello":
        print(json.dumps({"error": hello}))
        sys.exit(1)
    model = a.model or hello["web_default"]
    if a.file:
        t0 = time.perf_counter()
        ws.json(type="file", name=os.path.basename(a.wav), model=model, **({"lang": a.lang} if a.lang else {}))
        ws.send(2, audio)
        msgs = ws.recv_json(until={"file_done", "error"}, limit=100000)
        finals = [m for m in msgs if m["type"] == "final"]
        out = {"model": model, "text": " ".join(m["text"] for m in finals), "file_done": msgs[-1],
               "wall_ms": round((time.perf_counter() - t0) * 1000, 1)}
        print(json.dumps(out, indent=1))
        sys.exit(1 if msgs[-1]["type"] == "error" else 0)
    ws.json(type="start", model=model, **({"lang": a.lang} if a.lang else {}))
    ready = ws.recv_json(until={"ready", "error"})[-1]
    if ready["type"] != "ready":
        print(json.dumps({"error": ready}))
        sys.exit(1)
    chunk = 800
    sent_t = []
    msgs = []
    ws.s.setblocking(False)
    t0 = time.perf_counter()

    def drain():
        while True:
            try:
                c = ws.s.recv(65536)
            except (BlockingIOError, InterruptedError):
                return
            if not c:
                return
            ws.buf += c
            while len(ws.buf) >= 2:
                ln, k = ws.buf[1] & 127, 2
                if ln == 126:
                    if len(ws.buf) < 4:
                        break
                    ln, k = struct.unpack(">H", ws.buf[2:4])[0], 4
                elif ln == 127:
                    if len(ws.buf) < 10:
                        break
                    ln, k = struct.unpack(">Q", ws.buf[2:10])[0], 10
                if len(ws.buf) < k + ln:
                    break
                op, p = ws.buf[0] & 15, ws.buf[k:k + ln]
                ws.buf = ws.buf[k + ln:]
                if op == 1:
                    d = json.loads(p)
                    d["_t"] = time.perf_counter()
                    msgs.append(d)

    for i in range(0, n, chunk):
        if a.pace > 0:
            while time.perf_counter() < t0 + (i + chunk) / SR / a.pace:
                drain()
                time.sleep(0.002)
        ws.s.setblocking(True)
        ws.send(2, audio[4 * i:4 * (i + chunk)])
        ws.s.setblocking(False)
        sent_t.append(time.perf_counter())
        drain()
    ws.s.setblocking(True)
    ws.json(type="stop")
    ws.s.setblocking(False)
    end = time.perf_counter() + 60
    while not any(m["type"] in ("stopped", "error") for m in msgs) and time.perf_counter() < end:
        drain()
        time.sleep(0.005)

    def sent_time(sample):
        return sent_t[min(len(sent_t) - 1, max(0, (sample + chunk - 1) // chunk - 1))]

    partials = [m for m in msgs if m["type"] == "partial"]
    finals = [m for m in msgs if m["type"] == "final"]
    lag = [(m["_t"] - sent_time(m["audio_end"])) * 1000 for m in partials]
    eos = [(m["_t"] - sent_time(m["audio_end"] - int(0.3 * SR))) * 1000 for m in finals if m["reason"] == "silence"]
    out = {
        "model": model, "audio_sec": round(n / SR, 2), "text": " ".join(m["text"] for m in finals if m["text"].strip()),
        "finals": len(finals), "partials": len(partials),
        "partial_lag_ms_p50": pct(lag, 50), "partial_lag_ms_p95": pct(lag, 95),
        "partial_decode_ms_p50": pct([m["decode_ms"] for m in partials], 50),
        "partial_decode_ms_p95": pct([m["decode_ms"] for m in partials], 95),
        "speech_end_to_final_ms_p50": pct(eos, 50), "speech_end_to_final_ms_max": round(max(eos), 1) if eos else None,
        "final_rtf": round(sum(m["decode_ms"] for m in finals) / 1000 / max(1e-9, sum(m["seg_sec"] for m in finals)), 4)
        if finals else None,
        "errors": [m for m in msgs if m["type"] == "error"],
        "stopped": next((m for m in msgs if m["type"] == "stopped"), None),
    }
    print(json.dumps(out, indent=1))
    sys.exit(1 if out["errors"] or not out["stopped"] else 0)


if __name__ == "__main__":
    main()
