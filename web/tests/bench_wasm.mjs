// Speed and memory of the browser engine (web/tstt-wasm.js + web/wasm/tstt-lib-*.wasm) in Node, on a list of clips.
//   node web/tests/bench_wasm.mjs VARIANT MODEL LIST.tsv [--lang en] [--flags N] [--limit N] [--runs 3] [--hyps OUT.tsv]
// VARIANT as in wasm_lib_run.mjs (simd128, relaxed-mt@4, cohere-relaxed-mt@4, ...). LIST.tsv rows: id<TAB>wav[<TAB>...]
// (data/librispeech/*.tsv, data/svarah/svarah.tsv). Prints one JSON line: load time, decode time and speed (audio
// seconds / decode seconds; the median of --runs passes over the list, after one warm-up clip), WASM memory (the
// linear memory size, which never shrinks, so it is the peak) and the process's peak RSS. --hyps writes id<TAB>text
// of the first pass, for tools/bench.py / tools/bench_svarah.py scoring.
import { readFileSync, writeFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { Worker } from "node:worker_threads";
import { TsttWasm } from "../tstt-wasm.js";

const args = process.argv.slice(2);
const opt = (k, d) => { const i = args.indexOf(k); if (i < 0) return d; const v = args[i + 1]; args.splice(i, 2); return v; };
const lang = opt("--lang", ""), flags = Number(opt("--flags", 0)), limit = Number(opt("--limit", 0));
const runs = Number(opt("--runs", 3)), hypsOut = opt("--hyps", "");
const [variantArg, model, list] = args;
const [variant, nth] = variantArg.split("@");
const threads = Number(nth) || 1;
const SR = 16000;

function newWorker() {
  const w = new Worker(new URL("../tstt-thread.js", import.meta.url));
  const o = { onmessage: null, onerror: null, postMessage: (m) => w.postMessage(m), terminate: () => w.terminate() };
  w.on("message", (data) => o.onmessage && o.onmessage({ data }));
  w.on("error", (e) => o.onerror && o.onerror(e));
  return o;
}

function readWav(path) { // 16 kHz mono PCM16, converted like src/wav.c
  const b = readFileSync(path), dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  let p = 12;
  while (p + 8 <= b.length) {
    const id = b.toString("ascii", p, p + 4), size = dv.getUint32(p + 4, true);
    if (id === "data") {
      const n = Math.min(size, b.length - p - 8) >> 1, out = new Float32Array(n);
      for (let i = 0; i < n; i++) out[i] = dv.getInt16(p + 8 + 2 * i, true) / 32768;
      return out;
    }
    p += 8 + size + (size & 1);
  }
  throw new Error("no data chunk in " + path);
}

let rows = readFileSync(list, "utf8").split("\n").filter(Boolean).map((l) => l.split("\t"));
if (limit) rows = rows.slice(0, limit);
const clips = rows.map((r) => ({ id: r[0], audio: readWav(r[1]) }));
const audioSec = clips.reduce((a, c) => a + c.audio.length / SR, 0);
let peakRss = 0;
const rss = () => { peakRss = Math.max(peakRss, process.memoryUsage().rss); };

const wasm = readFileSync(fileURLToPath(new URL(`../wasm/tstt-lib-${variant}.wasm`, import.meta.url)));
const eng = await TsttWasm.create(wasm, { log: (s) => process.stderr.write(s + "\n"), threads, newWorker });
const bytes = readFileSync(model);
rss();
const t0 = performance.now();
await eng.loadAsync(bytes, flags);
const loadMs = performance.now() - t0;
if (lang) eng.setLanguage(lang);
rss();
eng.transcribe(clips[0].audio); // warm-up
const times = [];
let hyps = null;
for (let r = 0; r < runs; r++) {
  const out = [];
  const t = performance.now();
  for (const c of clips) { out.push(c.id + "\t" + eng.transcribe(c.audio)); rss(); }
  times.push((performance.now() - t) / 1000);
  if (!hyps) hyps = out;
}
times.sort((a, b) => a - b);
const dec = times[times.length >> 1];
if (hypsOut) writeFileSync(hypsOut, hyps.join("\n") + "\n");
const mem = eng.memory_bytes();
console.log(JSON.stringify({ variant: variantArg, model: model.split(/[\\/]/).pop(), flags, lang, threads: eng.threads(),
  clips: clips.length, audio_s: +audioSec.toFixed(2), load_ms: +loadMs.toFixed(0), decode_s: +dec.toFixed(3),
  runs: times.map((x) => +x.toFixed(3)), speed_x: +(audioSec / dec).toFixed(1), wasm_memory_mib: +(mem.heap / 2 ** 20).toFixed(0),
  arena_mib: +(mem.arena / 2 ** 20).toFixed(1), peak_rss_mib: +(peakRss / 2 ** 20).toFixed(0) }));
eng.destroy();
