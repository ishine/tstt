// Helper for web/tests/test_parity.py: runs the browser engine (web/tstt-wasm.js + web/segmenter.js) in Node.
//   node web/tests/wasm_lib_run.mjs VARIANT MODEL files FILE.wav ...      -> one transcript per line (like build/tstt)
//   node web/tests/wasm_lib_run.mjs VARIANT MODEL stream AUDIO.f32 [OPTS] -> JSON: segments of the stream, as the
//        browser worker cuts and decodes them (segmenter.js feeding 50 ms chunks, then flush)
// VARIANT: simd128 | relaxed | simd128-mt@N | relaxed-mt@N (threaded build, N threads, Node worker_threads running
// web/tstt-thread.js); cohere-simd128, cohere-relaxed-mt@N, ...: the Cohere builds (tstt-lib-cohere-*.wasm).
// Environment: TSTT_FLAGS=load flags (e.g. 256 = TSTT_FLAG_FAST_LSTM), TSTT_LANG=language for Cohere models (e.g. en).
import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { Worker } from "node:worker_threads";
import { TsttWasm } from "../tstt-wasm.js";
import { Segmenter, SR } from "../segmenter.js";

const [variantArg, model, mode, ...rest] = process.argv.slice(2);
const [variant, nth] = variantArg.split("@");
const threads = Number(nth) || 1;
// a browser-Worker-like wrapper (onmessage / postMessage / terminate) around a Node worker thread
function newWorker() {
  const w = new Worker(new URL("../tstt-thread.js", import.meta.url));
  const o = { onmessage: null, onerror: null, postMessage: (m) => w.postMessage(m), terminate: () => w.terminate() };
  w.on("message", (data) => o.onmessage && o.onmessage({ data }));
  w.on("error", (e) => o.onerror && o.onerror(e));
  return o;
}
const wasm = readFileSync(fileURLToPath(new URL(`../wasm/tstt-lib-${variant}.wasm`, import.meta.url)));
const eng = await TsttWasm.create(wasm, { log: (s) => process.stderr.write(s + "\n"), threads, newWorker });
const tl = performance.now();
await eng.loadAsync(readFileSync(model), Number(process.env.TSTT_FLAGS || 0));
if (process.env.TSTT_LANG) eng.setLanguage(process.env.TSTT_LANG);
process.stderr.write(`[wasm-lib ${variantArg}] load ${(performance.now() - tl).toFixed(0)} ms, threads ${eng.threads()}\n`);

function readWav(path) { // 16 kHz mono PCM16 (LibriSpeech), converted like src/wav.c
  const b = readFileSync(path), dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  let p = 12;
  while (p + 8 <= b.length) {
    const id = b.toString("ascii", p, p + 4), size = dv.getUint32(p + 4, true);
    if (id === "data") {
      const n = size >> 1, out = new Float32Array(n);
      for (let i = 0; i < n; i++) out[i] = dv.getInt16(p + 8 + 2 * i, true) / 32768;
      return out;
    }
    p += 8 + size + (size & 1);
  }
  throw new Error("no data chunk in " + path);
}

if (mode === "files") {
  for (const f of rest) {
    const t0 = performance.now(), x = readWav(f), text = eng.transcribe(x);
    process.stdout.write(text + "\n");
    process.stderr.write(`[wasm-lib ${variant}] ${(x.length / SR).toFixed(2)} s in ${(performance.now() - t0).toFixed(0)} ms\n`);
  }
} else if (mode === "stream") {
  const b = readFileSync(rest[0]);
  const audio = new Float32Array(b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength));
  const seg = new Segmenter(rest[1] ? JSON.parse(rest[1]) : {}), segs = [];
  for (let i = 0; i < audio.length; i += 800) segs.push(...seg.feed(audio.subarray(i, i + 800)));
  const last = seg.flush();
  if (last) segs.push(last);
  let audioSec = 0, decSec = 0;
  const out = segs.map((s) => {
    const t0 = performance.now(), text = eng.transcribe(s.audio);
    decSec += (performance.now() - t0) / 1000; audioSec += s.audio.length / SR;
    return { start: s.start, end: s.end, reason: s.reason, text };
  });
  process.stdout.write(JSON.stringify({ segments: out, speed: audioSec / decSec, peak_db: seg.peak_db }) + "\n");
} else throw new Error("mode must be files or stream");
eng.destroy();
