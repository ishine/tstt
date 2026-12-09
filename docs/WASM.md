# WebAssembly

The whole engine (front end, model, decoder) builds as a WASI preview-1 module, in two variants, each as a
command-line program (for Node) and as a library (for the browser):

| Module | Instruction set | Runs on |
|---|---|---|
| `wasm/tstt-simd128.wasm` | SIMD128 | every current engine |
| `wasm/tstt-relaxed.wasm` | SIMD128 + relaxed SIMD int8 dot product | Chrome 114+, Firefox 145+, Node 22+; not Safari |
| `web/wasm/tstt-lib-simd128.wasm`, `web/wasm/tstt-lib-relaxed.wasm` | the same, as a WASI reactor (no `main`; exports the C API) | browsers, via `web/tstt-wasm.js` |
| `web/wasm/tstt-lib-simd128-mt.wasm`, `web/wasm/tstt-lib-relaxed-mt.wasm` | the library with threads: `wasm32-wasip1-threads`, imported shared memory (32 MiB initial, 1 GiB max), wasi-threads | cross-origin isolated pages (and Node), via `web/tstt-wasm.js` + `web/tstt-thread.js` |
| `web/wasm/tstt-lib-cohere-{simd128,relaxed}{,-mt}.wasm` | the four library builds above with the Cohere Transcribe 2 runtime (`-DTSTT_COHERE`; also export `tstt_set_language`, `tstt_set_mode`; the `-mt` builds have a 2 GiB maximum memory) | the web app's Best model only |

**Status:** the CLI modules run in **Node** (`wasm/tstt.mjs`); the library modules run in the **browser** in the web
app (`web/`, see [WEB.md](WEB.md)): `web/tstt-wasm.js` provides a minimal WASI shim and calls
`tstt_load_from_memory_ex` / `tstt_transcribe` directly. The library build gives byte-identical transcripts to the
CLI build (`web/tests/test_parity.py`), for both the Tiny and the Accurate (110M TDT) model. The CLI and the plain
library builds are single-threaded; the `-mt` library builds run the engine's pthread pool on wasi-threads (Web
Workers / Node worker threads sharing one memory), with transcripts bit-identical for any thread count. See
[WEB.md](WEB.md#threads-cross-origin-isolation).

**Cohere Transcribe 2.** The CLI modules include the Cohere runtime (`--lang`, `--clean` / `--verbatim` work as
natively). The default library builds do not: Cohere adds 63 KB to each library (`tstt-lib-relaxed.wasm` 130,316 ->
193,372 bytes; 54.0 -> 78.8 KB gzipped), and the page would download that for every visitor. So there are separate
Cohere library builds, which the web app fetches only when the user picks the Best model; the default library builds
are byte-identical to the ones without Cohere support. `TsttWasm.setLanguage("en")` / `setMode("clean")` set the
language and mode after a load. The Cohere `-mt` builds declare a 2 GiB maximum memory because a 4-bit Cohere model
needs about 710 MiB of WASM memory (below); the default `-mt` builds keep 1 GiB, since a shared memory reserves its
maximum up front and mobile Safari refuses large reservations.

## Build

Needs clang with the wasm32 target, `wasm-ld`, a WASI sysroot and the compiler-rt builtins. On macOS:

```sh
brew install llvm@22 lld@22 wasi-libc wasi-runtimes
make wasm          # wasm/tstt-{simd128,relaxed}.wasm, web/wasm/tstt-lib-[cohere-]{simd128,relaxed}{,-mt}.wasm
make test-wasm     # kernel unit tests of both builds, in Node
```

Elsewhere, point `wasm/build.sh` at your toolchain with `CC`, `WASM_LD`, `WASI_SYSROOT`, `WASI_RT` and (threads)
`WASI_RT_MT` (compiler-rt builtins for `wasm32-wasip1-threads`; the sysroot must include that target).

## Run

```sh
node --no-warnings wasm/tstt.mjs -m models/tiny.q8.tstt hello.wav   # same arguments as the native CLI
node --no-warnings wasm/tstt.mjs --relaxed -m ...                    # force a variant (--simd128, --relaxed, --auto)
```

`--auto` (the default) picks the relaxed-SIMD module on arm64 hosts when `WebAssembly.validate` accepts a probe
module, and SIMD128 otherwise. Relaxed SIMD was 2.1× faster on arm64 V8 but about 5% slower on x86 V8, which lowers
the instruction to `pmaddubsw`/`pmaddwd`.

## Numbers

Tiny model, int8, one thread: RTF 0.013 in Node on an Apple M2 (relaxed SIMD) and 0.018 on an Intel Core Ultra 7
265K (SIMD128), about 2.2–2.4× slower than native. Accurate model (110M, TDT), M2, Node 24, 20 LibriSpeech
utterances: 34× real time on one thread (relaxed), 102× on 4 threads (`-mt`), vs native 72–92× / 285×; SIMD128 15× /
51×. In browsers (WEB.md#numbers): Chrome 32× / 90×, Firefox 18× / 56×, WebKit 34× / 100× (1 / 4 threads). Both modules give identical transcripts on every host
(`-ffp-contract=off` keeps every float result the same), and the fp32 build matches the PyTorch reference on all
5,559 LibriSpeech test utterances. Cohere Transcribe 2 Nano, 4-bit (`tstt-lib-cohere-*`), Node 24 on an Intel Core
Ultra 7 265K: 6.9× / 24.9× real time with relaxed SIMD (1 / 4 threads), 3.6× / 13.8× with SIMD128, ~705 MiB of WASM
memory; 6.95% WER on Svarah, against 6.97% for the native `q4` run. On that CPU relaxed SIMD was about 2× faster than
SIMD128 for Cohere and Accurate alike, so `wasm/tstt.mjs --relaxed` is worth passing on x86 too. Details in
[BENCHMARKS.md](BENCHMARKS.md#webassembly).
