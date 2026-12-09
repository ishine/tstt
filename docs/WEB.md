# Web app

`web/` is a static page, hosted on GitHub Pages at https://tstt.spelabs.ai/ (and https://spelabs-ai.github.io/tstt/). It transcribes your
microphone with tstt, and you pick where the engine runs:

| Tab | Engine | What goes over the network |
|---|---|---|
| **In browser** | the C engine compiled to WebAssembly, in a Web Worker | the page and the model file (once; then it comes from Cache Storage). Audio never leaves the tab. |
| **Local app** | the native engine in the local app, `tstt serve` (one binary, installed with one line), on your computer | page ⇄ `ws://127.0.0.1:8765/ws` on the same machine. Nothing goes to a remote server. |

Both tabs use the same UI and the same messages (the protocol in `demo/server.py`'s docstring, which `tstt serve`
implements in C). The page loads nothing
from third parties: no CDN, fonts or analytics. three.js is vendored in `web/vendor/` (MIT, licence header kept,
`three.LICENSE`), and a Content-Security-Policy in `index.html` limits the page to its own origin plus
`ws://127.0.0.1:*` and `ws://localhost:*`.

When the page opens, the cube replays a **demo**: the launch film's dictation, a synthetic TTS voice, muted by default.
The words appear at the times tstt (Accurate model) first printed them, when it was run on every 40 ms prefix of each
line. That output was recorded and is replayed unedited (`web/tools/make_demo.py`). The page shows it with a "demo ·
recorded engine output" chip. Opening the page does not download the model.

Tap the cube (or focus it and press Enter or Space) to start listening. Tap again, or press Esc, to stop. You can
then copy the transcript. The status line shows the model, the decode speed measured on real decodes (audio seconds ÷
decode seconds) and the number of threads.

In the browser tab a small switch picks the model:

| | Tiny | Accurate | Best (desktop) |
|---|---|---|---|
| Model | Conformer-CTC, 13M parameters, int8 | Parakeet TDT-CTC 110M (FastConformer, TDT head), int8 | Cohere Transcribe 2 Nano, 456M, 4-bit (group 32), 14 languages |
| Download (once, then Cache Storage) | 13.9 MB, one file | 116.5 MB, 5 chunks of ≤ 24 MiB | 257.3 MB, 11 chunks of ≤ 24 MiB, plus its own ~190 KB library build |
| WASM memory | ~34 MB | ~121 MB | ~690 MB (up to ~740 MB with 30 s utterances) |
| WER, 120 LibriSpeech test utterances (WASM engine) | 4.42% | 2.88% | |
| WER, Svarah (Indian-accented English, 6,656 clips) | 18.66% ¹ | 11.04% ¹ | 6.95% (WASM engine, the page's configuration) |
| Speed, Chrome, 4 threads | ~200× real time (M2) | ~90× (M2), ~115× (Core Ultra 7 265K) | ~30× (Core Ultra 7 265K) |

¹ native engine (docs/BENCHMARKS.md).

Tiny is the default on every device; the page remembers the last choice. The first tap after picking a model
downloads it, and the cube assembling is the progress bar, with a **Cancel** button (or Esc). Chunks already
downloaded stay cached, so a cancelled or interrupted download resumes where it stopped (the chunk in flight is
fetched again). Before a big download the page checks `navigator.storage.estimate()`: if there is no room to keep
the model it says so (the model still works, it just downloads again next time), and for the big model it asks for
persistent storage (`navigator.storage.persist()`; Chrome decides silently, Firefox may ask the user). On a phone
(coarse pointer, narrow screen) or a metered connection (`navigator.connection`: Save-Data, cellular, 2g/3g, where
the browser exposes it), picking Accurate shows "Accurate is a 117 MB download (once). On mobile data? Tap the cube
to download, or pick Tiny."

**Best** is Cohere Transcribe 2 Nano (Cohere, Apache-2.0), opt-in and meant for desktop browsers. On a phone, picking
it says that it is for desktop browsers (257 MB download, about 700 MB of memory) and that it may not load; it is not
blocked. When Best is picked, a small language menu appears under the switch: English (the default, the same as
`--lang en`), Auto-detect, or one of its 14 languages (`tstt_set_language`; the choice is remembered). Its transcripts
are punctuated and cased. The model runs on separate builds of the library (`wasm/tstt-lib-cohere-*.wasm`, with the
Cohere runtime compiled in), which the page fetches only for Best, so Tiny and Accurate users download exactly what
they did before. Switching between Best and the other models starts a new engine worker, which frees Best's memory.

## Run it locally

```sh
make wasm                       # web/wasm/tstt-lib-{simd128,relaxed}.wasm (+ the CLI builds); needs the WASM toolchain
python3 web/serve.py            # http://127.0.0.1:8000/ : serves web/, and /models/*.tstt from models/
```

The browser tab needs `models/ctc_small.q8.tstt` (Tiny; see README, Quick start: `tools/convert.py ... --quant q8
--fold-ln`, then name the file `ctc_small.q8.tstt`), for Accurate, `models/accurate.q8.tstt` (README: the
`--tdt` conversion), and for Best, `models/cohere_nano.q4.tstt` (`tools/convert_cohere.py models/cohere-nano
models/cohere_nano.q4.tstt --quant q4 --group 32 --rowsums`; served as chunks like Accurate). The dev server serves Accurate as chunks generated on the fly: `models/accurate.q8.tstt.json`
(manifest) and `.part0` … `.part4`, the same bytes `web/tools/split_model.py` writes for deployment.
`python3 web/serve.py --coi` sends the cross-origin isolation headers itself (otherwise the service worker adds
them, as on GitHub Pages); `--throttle-mbit N` limits model downloads to N Mbit/s, to watch a slow download.

For the **Local app** tab, start the local app in another terminal:

```sh
make && build/tstt serve        # models from models/ (the Accurate int8 model if present, else Tiny)
```

`tstt serve` accepts WebSocket connections from https://tstt.spelabs.ai, https://spelabs-ai.github.io, and from the dev server
(http://127.0.0.1:8000, http://localhost:8000). It always listens on 127.0.0.1 only. A page from any other origin is
refused (HTTP 403 on the WebSocket handshake). To allow another origin (for self-hosting `web/` on your own domain),
pass `--allow-origin https://your-domain.example` (repeatable). For another port, use `--port 9000` and open the page
with `?port=9000`. `demo/run.sh --web`
does the same as `make && build/tstt serve` (it used to start `demo/server.py --web`, which still works). The section
below has the details.

The old demo page (`demo/run.sh` without `--web`, http://127.0.0.1:8765/, served by `demo/server.py`) still works. The microphone resampler
`web/worklet.js` is shared by both pages.

URL parameters, for testing: `?mode=browser|local`, `?port=N`, `?variant=simd128|relaxed` (force a WASM build),
`?model=tiny|accurate|best` (or `?model=URL`, another model file; add `&wasm=cohere` for a Cohere file), `?threads=N`
(1 = the single-threaded build), `?nosw`
(no service worker, so no cross-origin isolation and one thread), `?nocoi` (service worker, but no isolation reload).

## The local app (`tstt serve`)

**For users.** One line on macOS or Linux, no compiler, Python or sudo:

```sh
curl -fsSL https://tstt.spelabs.ai/install.sh | sh                   # Tiny model (14 MB)
curl -fsSL https://tstt.spelabs.ai/install.sh | sh -s -- --accurate  # + Accurate (117 MB)
curl -fsSL https://tstt.spelabs.ai/install.sh | sh -s -- --multilingual  # + Cohere Transcribe 2 Nano (446 MB)
```

`web/install.sh` (served by GitHub Pages next to the page) detects the OS and CPU (`uname`; an x86_64 shell under
Rosetta gets the arm64 binary), downloads `SHA256SUMS`, the binary `tstt-<os>-<arch>`, the model(s) and
`MODELS-LICENSE.txt` from `https://github.com/spelabs-ai/tstt/releases/latest/download/`, checks every SHA-256 before
installing anything, puts the binary in `~/.tstt/bin` and the models in `~/.tstt/models`, and runs `tstt serve`.
Run interactively, it asks whether to add the Accurate model; through a pipe with no terminal it installs Tiny only.
Re-running it updates the binary and skips models that are already there. Flags: `--accurate`, `--multilingual`
(Cohere Transcribe 2 Nano, int8, `cohere_nano.q8.tstt`), `--tiny`,
`--no-start`, `--port N`, `--allow-origin URL` (repeatable, forwarded to `tstt serve`), `--dir DIR`. Environment: `TSTT_DOWNLOAD_BASE` (another mirror, e.g. a local
`python3 -m http.server` for testing), `TSTT_VERSION` (a release tag instead of the latest), `TSTT_HOME`. The page's
"Local app" card shows the one-liner with a Copy button, `~/.tstt/bin/tstt serve` for next time, and
`make && build/tstt serve` for a clone; with `?port=N` the commands get `--port N`.

**What it is.** `tstt serve` is a subcommand of the normal `tstt` CLI (`cli/serve.c`, `cli/ws.c`, `cli/segmenter.c`;
C99, POSIX sockets and threads, no dependencies; the binary is 0.3–0.4 MB). It speaks exactly the WebSocket protocol
of `demo/server.py` (hello / start / ready / partial / final / stop / stopped / file / file_done / error, same
fields), and `cli/segmenter.c` is a line-by-line port of `demo/segmenter.py` that follows numpy's arithmetic (pairwise
sum, linear percentile, no FMA contraction), so it cuts at the same samples (250 ms partials, 700 ms silence / 20 s
finals). Two threads: the network thread (poll loop: HTTP, WebSocket frames, segmenter) and one engine thread that
makes every engine call in order. As in `server.py`, partials are never queued: the utterance is re-decoded at most
every 250 ms, after the previous decode finished, only when no final is waiting, and a final supersedes a partial
decoded meanwhile. Models: `--model FILE`, or every `*.tstt` in the first of `$TSTT_MODELS`, `<binary dir>/../models`
(so `~/.tstt/bin/tstt` finds `~/.tstt/models` and `build/tstt` a clone's `models/`), `~/.tstt/models`, `./models`;
the web app is told (`web_default` in `hello`) to use a Cohere Transcribe 2 model if present (int8 before 4-bit),
else the Accurate int8 model, else Tiny. For a Cohere model the page sends its language menu's choice as `lang` with
`start` (and `file`); without one the server uses `--lang` (default `en`; `auto` detects). An unknown code gets
`error` "unsupported language". `hello` and `ready` carry the language in use (`lang`). The default model
is loaded at start (mmap, a few ms). Threads: 4 (at most the number of cores − 1); see the numbers below. `GET /` is a
short page pointing to the web app; `GET /health` a JSON status line.

**Security.** It binds 127.0.0.1 only. A browser must send an allowed `Origin`: https://tstt.spelabs.ai,
https://spelabs-ai.github.io, http://127.0.0.1:8000, http://localhost:8000, the server's own origin, and any
`--allow-origin`; anything else gets 403 (exact string match, so `https://tstt.spelabs.ai.evil.example`,
`https://spelabs-ai.github.io.evil.example` or `null` are refused). Clients without an
`Origin` (scripts, curl) are allowed, as with `server.py`. The `Host` header must be 127.0.0.1, localhost or [::1]
(a DNS-rebinding page gets 421). The HTTP head is limited to 8 KiB (431), text messages to 64 KiB and binary
messages to one hour of audio (close 1009), half-open HTTP connections time out after 10 s, and at most 16 are
pending. Every RFC 6455 rule a server must enforce closes the connection with the right code: unmasked client frames,
RSV bits, reserved opcodes, fragmented or oversized control frames, continuation without a message (1002), invalid
UTF-8 in text messages and close reasons (1007). Model names from the client are looked up in the server's list,
never used as paths. One client at a time: a second tab gets an error message ("already in use by another page or
tab", shown on the card) and close code 1013; if the first client has just hung up (a reload), the server first
finishes reading it, for up to 0.5 s.

**Releases.** `tools/release.sh` builds `dist/` (gitignored): `tstt-macos-arm64` and `tstt-macos-x86_64` (Apple
clang, `-target ...-apple-macos11` / `10.15`), `tstt-linux-x86_64` and `tstt-linux-arm64` (`zig cc -target
...-linux-musl`: fully static, any distribution; 8 MiB thread stacks since musl's default is 128 KiB), `tiny.q8.tstt`,
`accurate.q8.tstt`, `MODELS-LICENSE.txt` (NVIDIA attribution, CC-BY-4.0), `install.sh` and `SHA256SUMS`.
`.github/workflows/release.yml` does the same on GitHub's runners when a release is published (it converts the models
from NVIDIA's checkpoints itself) and uploads the files to the release. Nothing is published yet.

**Not done yet / open.** No native Windows build: `src/model.c` memory-maps the model with POSIX `mmap` and the
engine uses pthreads; a MinGW (`zig cc -target x86_64-windows-gnu`) port needs a `MapViewOfFile` path in the engine
and Winsock in `cli/serve.c`. Windows users run the Linux binary in WSL. The macOS binaries are not signed or
notarized: `curl` does not set the quarantine attribute, so Gatekeeper does not check them (the installer also clears
the attribute if the script itself was downloaded by a browser), but a binary downloaded by a browser would be
blocked. The release assets are on GitHub Releases of spelabs-ai/tstt; the models there are redistributed under
CC-BY-4.0 with attribution. The Linux binaries are static (musl), so they run on any distribution, but their
transcripts can differ by a word from a glibc build (libm, see the numbers below); `zig cc -target
x86_64-linux-gnu.2.17` would give a dynamic glibc binary (glibc 2.17+, not Alpine) with glibc's results.

### Numbers: local app

`demo/tests/test_stream.py --server native|python`: 6 LibriSpeech test-clean utterances with 1.5 s quiet gaps
(42.8 s), streamed in real time in 50 ms chunks over the WebSocket, then the same audio as a file. `tstt serve` with
its default 4 threads and with `--threads 1`; `demo/server.py` (1 thread, the same engine through ctypes). Partial
decode: engine time per partial. Partial lag: from sending the last sample a partial covers to receiving it. Speech
end → final includes the 700 ms of silence that ends an utterance. File RTF: decode time / audio. RSS: resident
memory of the server process, idle = 0.5 s after start, peak = during the live run (sampled every 50 ms; it counts
the touched pages of the memory-mapped model).

Apple M2 (macOS, arm64):

| | Tiny, serve 4 thr | Tiny, serve 1 thr | Tiny, server.py | Accurate, serve 4 thr | Accurate, serve 1 thr | Accurate, server.py |
|---|---|---|---|---|---|---|
| partial decode p50 / p95 (ms) | **9.4** / 22.1 | 22.3 / 49.1 | 23.9 / 58.3 | **15.3** / 40.0 | 50.8 / 101.8 | 47.8 / 103.8 |
| partial lag p50 / p95 (ms) | **39** / 61 | 53 / 84 | 50 / 92 | **43** / 71 | 77 / 134 | 66 / 132 |
| speech end → final p50 (ms) | 714 | 738 | 738 | 724 | 766 | 768 |
| file RTF | 0.0017 | 0.0043 | 0.0039 | 0.0042 | 0.0088 | 0.0089 |
| RSS idle / peak (MiB) | 2.0 / 59 | 2.0 / 45 | 40.7 / 65 | 2.0 / 188 | 1.5 / 162 | 40.7 / 185 |

Intel Core Ultra 7 265K, WSL2 Ubuntu 24.04 (8 logical CPUs given to WSL), the static release binary
`tstt-linux-x86_64` vs `demo/server.py` with a gcc build of `libtstt.so`:

| | Tiny, serve 4 thr | Tiny, serve 1 thr | Tiny, server.py | Accurate, serve 4 thr | Accurate, serve 1 thr | Accurate, server.py |
|---|---|---|---|---|---|---|
| partial decode p50 / p95 (ms) | **5.3** / 12.5 | 10.7 / 27.3 | 11.0 / 30.8 | **11.4** / 101 | 25.7 / 56.9 | 26.3 / 57.0 |
| partial lag p50 / p95 (ms) | **17** / 25 | 30 / 50 | 40 / 65 | **47** / 114 | 65 / 97 | 50 / 84 |
| speech end → final p50 (ms) | 708 | 718 | 721 | 718 | 739 | 747 |
| file RTF | 0.0011 | 0.0025 | 0.0039 | 0.0019 | 0.0055 | 0.0056 |
| RSS idle / peak (MiB) | 112 / 134 | 112 / 130 | 51 / 62 | 112 / 122 | 112 / 120 | 51 / 174 |

Notes. Both servers send a partial for every 250 ms tick that has new audio (129–133 partials) and finalize every
utterance; with one thread, native and Python decode at the same speed (same engine) and the native server's
advantages are the 4 threads (2–3× faster decodes), no Python/numpy (RSS idle 2 MiB instead of 41–51 MiB before a
model is touched), and one 0.3–0.4 MB file instead of a clone + compiler + Python + numpy (24 MB) + websockets. On the
PC the native server's idle RSS is 112 MiB because it loaded the Accurate model at start (on x86 with AVX-VNNI the load
reads every weight to compute row sums; on the M2 the mmap is not touched until the first decode). The Accurate p95 with
4 threads on the PC (101 ms) comes from a few slow decodes of long segments while WSL shared the CPU; the p50 halves.
Thread count (M2, CLI, decode time of one segment): 1 / 2 / 3 / 4 / 6 / 8 threads = 225 / 121 / 92 / 86 / 81 / 85 ms
(Accurate, 20 s) and 121 / 69 / 52 / 53 / 43 / 48 ms (Tiny, 20 s): 4 is the default, beyond it the efficiency cores
add little.

Same output? On macOS the live and file finals of `tstt serve` are identical to decoding the Python segmenter's
segments offline with `libtstt` (both models), and in the browser the Local app tab's finals with `tstt serve` are
identical to those with `demo/server.py` (`web/tests/test_local_app.py`, both models). On Linux, a gcc build of
`tstt serve` gives identical finals too; the static release binary (musl) differs in a word or two over the 43 s
(WER vs the reference text: Tiny 8.6% both, Accurate 6.5% vs 5.4%), because musl's `expf`/`logf` differ from
glibc's in the last bits (see "Same output as the native engine?" below for why that can flip a token). Binary sizes:
macos-arm64 304 KB, macos-x86_64 355 KB, linux-x86_64 393 KB, linux-arm64 284 KB (static, stripped).


## Files

| File | |
|---|---|
| `index.html`, `style.css`, `app.js` | the page: state machine, demo replay, live text, status line |
| `cube.js` | the voxel cube (three.js): assembly = download progress, outer voxels follow 16 audio bands |
| `engine.js` | the engine interface: `BrowserEngine` (worker) and `LocalEngine` (WebSocket) emit the same events (`progress`, `ready`, `partial`, `final`, `stopped`, `error`); `MODELS` (URL, size, live settings per model); `Mic` (getUserMedia → AudioWorklet). `BrowserEngine` also starts the thread workers the engine asks for. |
| `engine-worker.js` | the in-browser engine: WASM + segmenter, the same decode loop as `demo/server.py` (finals first, the utterance is re-decoded at most every 250 ms, never queued). Downloads the model: Cache Storage first; a chunked model chunk by chunk with a SHA-256 check, each chunk written straight into the WASM heap; cancel; model switch. |
| `tstt-wasm.js` | binding for the WASM library: a minimal WASI shim (stderr to the console, a clock, no file system), a 64-byte-aligned model buffer (`reserve` / `write` / `loadReserved` for streaming), `transcribe(Float32Array)`, threads for the `-mt` builds. Runs in browsers and in Node. |
| `tstt-thread.js` | one thread of the `-mt` build (wasi-threads): instantiates the module on the shared memory and runs `wasi_thread_start`. Self-contained (see Threads). |
| `segmenter.js` | a line-by-line port of `demo/segmenter.py` (energy VAD, 700 ms silence, 20 s cap). It follows numpy's float arithmetic, so the cuts are identical. |
| `worklet.js` | AudioWorklet: microphone → 16 kHz, 50 ms chunks (windowed-sinc resampler) |
| `wasm/tstt-lib-{simd128,relaxed}.wasm` | built by `wasm/build.sh` (a WASI reactor: no `main`, it exports `malloc`, `free`, `tstt_load_from_memory_ex`, `tstt_transcribe`, `tstt_info`, `tstt_free`, `tstt_set_threads`). Committed, so the static site deploys as is. Rebuild with `make wasm` after changing `src/`. |
| `wasm/tstt-lib-{simd128,relaxed}-mt.wasm` | the same with threads (wasm32-wasip1-threads: imported shared memory, 32 MiB initial, 1 GiB maximum; exports `wasi_thread_start`). Used when the page is cross-origin isolated. |
| `wasm/tstt-lib-cohere-*.wasm` | the four builds above with the Cohere Transcribe 2 runtime (`-DTSTT_COHERE`; they also export `tstt_set_language` and `tstt_set_mode`; the `-mt` builds have a 2 GiB maximum memory). Fetched only for the Best model. |
| `sw.js` | service worker: network first for the page's files, falling back to the last copy, so the page also opens offline; adds COOP/COEP to the page's responses (cross-origin isolation, for the threaded build). The engine worker keeps the models in Cache Storage itself. |
| `demo/` | the demo clip (AAC in .m4a, 113 KB) and `demo.json` (words + times, band levels) |
| `serve.py` | dev server (stdlib): `/models/*.tstt` from `models/`, chunks + manifest on the fly, `--coi`, `--throttle-mbit` |
| `tools/split_model.py` | splits a `.tstt` into ≤ 24 MiB chunks + a JSON manifest (sizes, SHA-256) for static hosting |
| `install.sh` | the local app installer (`curl -fsSL https://tstt.spelabs.ai/install.sh \| sh`), see above |

The WASM variant is picked with `WebAssembly.validate`: relaxed SIMD where the browser supports it (Chrome, Firefox),
else SIMD128 (Safari). A browser without WASM SIMD gets a plain error message.

## Hosting the models

`MODELS` in `web/engine.js` holds one URL per model (default: same origin, `models/ctc_small.q8.tstt`,
`models/accurate.q8.tstt.json` and `models/cohere_nano.q4.tstt.json`, relative to the page). The repository does not ship weights, so the public page needs
them hosted. Limits that matter (December 2026): GitHub rejects files over **100 MB** in a repository (and warns over
50 MB), so the 116.5 MB Accurate file cannot go into a Pages repository as one file; a Pages site may be up to 1 GB.
Cloudflare Pages allows 25 MiB per file.

**Recommended: same origin, chunked.** `python3 web/tools/split_model.py models/accurate.q8.tstt <site>/models`
writes `accurate.q8.tstt.json` and five chunks of ≤ 24 MiB (under every limit above). The page fetches the manifest
(network first, the cached copy when offline), then each chunk, checks its SHA-256 (WebCrypto), writes it straight
into the WASM heap and caches it under `<chunk URL>?sha=<hash>`, so a new model version never matches an old chunk
(old chunks are deleted after a successful load). The file is never assembled anywhere but in the engine's memory.
This keeps the CSP (`connect-src 'self'`) and the "nothing from third parties" promise, and needs no CORS. The models
are NVIDIA's CC-BY-4.0 checkpoints, which may be redistributed with attribution; Best is Cohere's Transcribe 2 Nano
(`CohereLabs/cohere-transcribe-2.0-nano`, Apache-2.0), converted by the Pages workflow with
`tools/convert_cohere.py --quant q4 --group 32 --rowsums` and split into 11 chunks; `MODELS-LICENSE.txt` next to the
models credits both. Tiny (13.9 MB) stays one file; any model can be chunked. The three models together are ~388 MB,
under the 1 GB limit of a Pages site.

Other origins, checked with `curl -H "Origin: https://example.github.io"`:
* **GitHub Releases: does not work from a web page.** `github.com/<owner>/<repo>/releases/download/...` answers 302
  to `release-assets.githubusercontent.com`, and neither response carries `Access-Control-Allow-Origin` (a preflight
  gets 404). A browser `fetch()` from another origin fails.
* **Hugging Face: works.** `huggingface.co/<repo>/resolve/main/<file>` echoes the origin in
  `Access-Control-Allow-Origin` on its redirect, and the CDN (`*.cdn.hf.co`) sends `Access-Control-Allow-Origin: *`.
  A CORS response also satisfies the page's `Cross-Origin-Embedder-Policy: require-corp`. To use it, set the model
  URL to the HF file (or a manifest whose chunk URLs point there), add the host(s) to `connect-src` in `index.html`,
  and say on the page that the model comes from Hugging Face.

## Threads (cross-origin isolation)

The engine's thread pool (`src/threads.c`, pthreads) also builds for WebAssembly: `wasm/build.sh` compiles the
library a second time for `wasm32-wasip1-threads` (brew's `wasi-libc` and `wasi-runtimes` ship that sysroot and its
compiler-rt), with an imported shared memory. `tstt-wasm.js` implements the wasi-threads `thread-spawn` import.
`pthread_create` (inside `tstt_set_threads`) must get a thread id back synchronously, and a new Web Worker cannot
start while its creator is busy, so the n-1 workers are started first; each instantiates the same module on the same
memory and waits, and `thread-spawn` only posts `wasi_thread_start(tid, arg)` to one of them. Worker threads get a
1 MiB stack (WASM has no guard pages). Transcripts are bit-identical for any thread count, as natively
(`test_parity.py`: 120/120, 4 threads vs 1, both models).

Shared memory needs `SharedArrayBuffer`, which browsers give only to **cross-origin isolated** pages (COOP
`same-origin` + COEP `require-corp`). GitHub Pages cannot send headers, so `sw.js` adds them to the page's own
responses (the coi-serviceworker technique, written here, nothing vendored). They apply from the next navigation:
on the first visit, when the service worker takes control, the page reloads once while the demo plays (a
sessionStorage flag prevents a loop in a browser that ignores the headers). Without isolation (`?nosw`, an insecure
context, or a browser that refuses) the page runs the single-threaded build: same transcripts, slower.

Two things found in testing, both handled: WebKit blocks module imports inside a worker of a page isolated by a
service worker ("Worker load was blocked by Cross-Origin-Embedder-Policy"; with real server headers it works), so
`tstt-thread.js` has no imports and carries its own small WASI shim; and the page, not the engine worker, starts the
thread workers and connects each to the engine with a `MessageChannel` (no nested workers).

Thread count: `min(4, navigator.hardwareConcurrency - 1)`, `?threads=N` to override. On the M2 (4 performance
cores) 8 threads were barely faster than 4 in Node (Accurate 112× vs 102×).

## Live mode with the big model

The decode loop never queues: finals first; a partial re-decodes the current utterance at most every 250 ms, and if
it takes longer, the next one starts when it ends. Measured with 46 s of LibriSpeech speech fed in real time, in
50 ms chunks (`tsttWeb.liveSamples`, `web/tests/bench_web.py --live`), relaxed SIMD:

| | Partial latency, median / p90 | Final, after the 700 ms silence rule (median) | Longest partial decode |
|---|---|---|---|
| M2, Chrome, Tiny, 1 / 4 threads | 72 / 119, 34 / 66 ms | 137, 83 ms | 134, 59 ms |
| M2, Chrome, Accurate, 1 thread | 126 / 237 ms | 208 ms | 282 ms |
| M2, Chrome, Accurate, 4 threads | 55 / 94 ms | 97 ms | 99 ms |
| M2, Firefox, Accurate, 1 thread | 201 / 362 ms | 512 ms | 500 ms |
| M2, Firefox, Accurate, 4 threads | 98 / 169 ms | 199 ms | 255 ms |
| M2, WebKit, Accurate, 1 thread | 123 / 230 ms | 214 ms | 284 ms |
| M2, WebKit, Accurate, 4 threads | 71 / 108 ms | 112 ms | 97 ms |
| Core Ultra 7 265K, Chrome, Accurate, SIMD128, 1 / 4 threads | 171 / 336, 66 / 121 ms | 414, 142 ms | 441, 117 ms |
| Core Ultra 7 265K, Chrome, Accurate, relaxed, 1 / 4 threads | 125 / 238, 51 / 87 ms | 269, 124 ms | 295, 82 ms |
| Core Ultra 7 265K, Chrome, Best, relaxed, 1 thread | 312 / 680 ms | 620 ms | 947 ms |
| Core Ultra 7 265K, Chrome, Best, relaxed, 4 threads | 150 / 254 ms | 309 ms | 320 ms |

Partial latency: a partial's arrival minus the moment its last audio sample was pushed. Final latency counts from
when the segmenter could close the segment (end of speech + 700 ms of silence), so the user sees a final ~0.8–1.2 s
after they stop talking, ~0.7 s of it the silence rule.

**Adaptive segment cap.** A final cannot start before the partial in progress ends, so on a slow configuration the
worst case is two decodes of a 20 s segment. The worker measures the decode speed and lowers the segmenter's cap so
that a full segment decodes in about 1 s (between 8 and 20 s). At 20× real time or faster nothing changes (Tiny,
any threaded run, Accurate in Chrome). Worst case measured: Firefox, Accurate, one thread, SIMD128 (14×), 112 s of
continuous speech: longest partial decode 1.44 → 0.99 s, worst final latency 3.8 → 3.1 s (median 1.1–1.2 s either
way), WER 2.14% → 2.49% (one more cut through a word). File transcription through the test hook turns it off, so its
segments are deterministic.

**Best model (Cohere, encoder-decoder).** Every partial re-runs the encoder and the autoregressive decoder on the
whole utterance, so it costs more than with the CTC/TDT models, but with 4 threads (30× real time) a 10 s utterance
re-decodes in ~0.3 s and the 250 ms schedule holds: partials median 150 ms behind the audio, finals ~0.3 s after the
silence rule, as with Accurate on one thread. On one thread (9× real time) the adaptive cap lowers the segment cap to
~9 s. Measured on the same 46.5 s stream, one thread (one run each): adaptive cap off (fixed 20 s cap): final after
the silence rule 850 ms median, worst final 2.57 s after the end of speech, longest partial 1.08 s; default (adaptive
cap on): 620 ms, 2.01 s, 0.95 s; partials every 500 ms instead of 250 ms: 664 ms, 2.11 s, 0.97 s (fewer, later
partials); a 600 ms decode target instead of 1 s: 575 ms, 2.02 s, 0.85 s. The defaults stay (same live settings as
Accurate); the single-thread case only applies without cross-origin isolation. WER of the live run: 4.42% in every
configuration (Accurate 5.31% on the same stream).

**TSTT_FLAG_FAST_LSTM** (vectorized LSTM sigmoid/tanh in the TDT decoder) was measured and is not enabled: 1.4%
faster in Node (156.7 s of audio: 4.95 → 4.88 s relaxed, 11.35 → 11.18 s SIMD128), with identical transcripts on all
120 parity files and on the 20-utterance set.

## Browser support

Tested headless through Playwright on macOS (Apple M2): **Google Chrome 158** (installed) and **Firefox and WebKit**
(Playwright's own builds, `playwright install firefox webkit`; Playwright's WebKit is close to Safari's engine but
is not Safari), plus **Chrome 159 on Windows 11** (Intel Core Ultra 7 265K). In each: both models, both WASM variants,
1 and 4 threads, the service-worker isolation, the cache, and finals compared with native. Playwright's WebKit
validates relaxed SIMD, so it ran the relaxed build too. **Not tested:** real Safari (safaridriver needs "Allow remote
automation" turned on in Safari's Developer settings, by the user), real phones, the microphone path in Firefox and
WebKit (the fake-microphone test is Chrome only; the other browsers got audio through the same worker from a test
hook), and a public https origin.

| | In browser | Local app (page on https://tstt.spelabs.ai or https://spelabs-ai.github.io, server on 127.0.0.1) |
|---|---|---|
| **Chrome / Edge** (desktop, Android) | Tested: desktop Chrome 158 (macOS) and 159 (Windows), both models, relaxed SIMD and SIMD128, threads through the service worker. | Research only. `ws://127.0.0.1` from an https page is exempt from mixed-content blocking. Since Chrome 147 a public page needs the user's **"local network / apps on this device" permission** (`loopback-network`) to open a WebSocket to 127.0.0.1, and Chrome shows a prompt. There is no server-side header or preflight for WebSockets; Private Network Access preflights are retired. If the prompt was denied, the page tells the user to re-allow it in site settings. Chrome only prompts from secure (https) pages. |
| **Firefox** | Tested (Playwright's Firefox): both models, both variants, threads through the service worker. Slower than Chrome (Accurate 56× vs 90× with 4 threads). | Research only. Firefox treats 127.0.0.1 as potentially trustworthy, so `ws://127.0.0.1` from https is not mixed content. Not tested. |
| **Safari** (macOS, iOS) | Playwright WebKit tested: both models, threads through the service worker (with the two fixes above). Real Safari not tested. Safari versions without relaxed SIMD get the SIMD128 build; AudioWorklet since 14.1 (iOS 14.5), module workers since 15, COOP/COEP since 15.2, `'wasm-unsafe-eval'` in CSP since 16. | **Expected not to work.** WebKit blocks `http://` and `ws://` to 127.0.0.1/localhost from https pages as mixed content ([WebKit bug 171934](https://bugs.webkit.org/show_bug.cgi?id=171934), still open). Workarounds: use the In browser tab, or open the page from the dev server (`python3 web/serve.py`, http://127.0.0.1:8000), which is loopback to loopback. |

Notes:
* The microphone needs a secure context: https, or http://127.0.0.1 / localhost. A phone opening the dev server over
  the LAN (http://192.168…) gets no microphone. Use the public https page.
* Phones: Accurate needs ~121 MB of WASM memory, plus ~250 MB more for a moment while it downloads (see Memory). It
  may not fit on low-end phones, one reason Tiny is the default.
* Best needs ~690 MB of WASM memory (the 257 MB file stays in memory next to its weights unpacked to int8; a browser
  has no mmap) and a 2 GiB maximum for the threaded build. It is offered on phones with a warning only; iOS Safari
  limits a tab's memory and may reload the page. Not tested on a phone, nor in Firefox or Safari.

## Numbers

`web/tests/bench_web.py` (Playwright; page served by `web/serve.py`, service worker on, so isolated in every
browser). Files: 20 LibriSpeech test-clean utterances with 1.5 s gaps (141 s), fed through the page's segmenter and
worker as fast as possible; speed = audio seconds ÷ decode seconds of the finals. Apple M2 (4P+4E cores), macOS:

| Browser | Model | Build | Threads | Speed (× real time) | First load, 127.0.0.1 | First load, 100 Mbit/s | From cache |
|---|---|---|---|---|---|---|---|
| Chrome 158 | Tiny | relaxed | 1 / 4 | 76 / 207 | 101 / 187 ms | 1.4 s (4 thr.) | 22 / 42 ms |
| | Tiny | simd128 | 1 / 4 | 64 / 192 | 119 / 89 ms | | 50 / 42 ms |
| | Accurate | relaxed | 1 / 4 | 32 / 90 | 782 / 423 ms | 9.8 s (4 thr.) | 116 / 381 ms |
| | Accurate | simd128 | 1 / 4 | 29 / 89 | 394 / 487 ms | | 103 / 122 ms |
| Firefox (Playwright) | Tiny | relaxed | 1 / 4 | 49 / 96 | 146 / 328 ms | 1.3 s | 63 / 336 ms |
| | Tiny | simd128 | 1 / 4 | 35 / 92 | 309 / 765 ms | | 71 / 166 ms |
| | Accurate | relaxed | 1 / 4 | 18 / 56 | 1317 / 915 ms | 10.1 s | 490 / 418 ms |
| | Accurate | simd128 | 1 / 4 | 14 / 39 | 885 / 824 ms | | 457 / 474 ms |
| WebKit (Playwright) | Tiny | relaxed | 1 / 4 | 78 / 184 | 1082 / 106 ms | 2.3 s | 38 / 39 ms |
| | Tiny | simd128 | 1 / 4 | 48 / 136 | 1067 / 1118 ms | | 44 / 39 ms |
| | Accurate | relaxed | 1 / 4 | 34 / 100 | 1367 / 1367 ms | 10.6 s | 196 / 176 ms |
| | Accurate | simd128 | 1 / 4 | 19 / 59 | 1356 / 365 ms | | 148 / 251 ms |
| Node 24 (`wasm_lib_run.mjs`) | Tiny | relaxed | 1 / 4 / 8 | 73 / 219 / 244 | | | |
| | Tiny | simd128 | 1 / 4 | 36 / 121 | | | |
| | Accurate | relaxed | 1 / 4 / 8 | 34 / 102 / 112 | | | |
| | Accurate | simd128 | 1 / 4 | 15 / 51 | | | |
| **Native** `build/tstt` (NEON, dotprod) | Tiny | | 1 / 4 | 160–184 / 515 | | | |
| | Accurate | | 1 / 4 | 72–92 / 280–285 | | | |

Local app (native `tstt serve`): see [Numbers: local app](#numbers-local-app).

Intel Core Ultra 7 265K, Windows 11, Chrome 159 (same page and audio; `simd128`/`relaxed` 1 / 4 threads):

| Model | SIMD128 | Relaxed SIMD | First load / cached (127.0.0.1, relaxed, 4 threads) |
|---|---|---|---|
| Tiny | 56 / 181 | 75 / 214 | 436 / 46 ms |
| Accurate | 23 / 81 | 33 / 107 | 534 / 262 ms |
| Accurate (Chrome, December 2026 rerun) | | 33 / 115 | 950 / 329 ms |
| Best (Cohere Nano, 4-bit) | 3.6 / 13.5 | 8.9 / 29.9 | 2.4 / 1.3 to 1.9 s; 22.6 s at 100 Mbit/s |

Best: WASM memory 683 MB (one thread) / 686 MB (four), 724 to 727 MB after the live run; the Chrome processes peak
1.3 to 1.5 GB above the idle page during the first load (chunks waiting for GC, Cache Storage writes) and settle
~1.1 GB above it. Loading from the cache takes 1.3 to 1.9 s because the 257 MB file is read from Cache Storage and
copied into the heap, and its 4-bit weights are unpacked to int8 (Accurate: 0.3 s). Every build and thread count gave the same
WER on the 20 utterances, 3.39% (Accurate 5.42%). Node 24 on the same machine (Windows, 20
LibriSpeech clips, 156.5 s, median of 3): relaxed 6.9× / 24.9× (1 / 4 threads), SIMD128 3.6× / 13.8× (25.5× with 8
threads); the `q8` file runs at the same speed (6.9× / 25.1×) in 483 MB, and `TSTT_FLAG_Q4_GROUPED` is slower and
bigger (3.7× / 15.1×, 757 MB), see BENCHMARKS.md. Native on the same CPU (WSL2): about 27× on one thread (one 10.4 s clip). On x86, relaxed SIMD was
about 2× faster than SIMD128 for Best in both Chrome and Node.

Node and native numbers use the same 20 utterances one by one (157 s); the browser numbers the 141 s recording
above. On the M2, the browser with 4 threads is ~3× slower than native with 4 threads (Accurate: 90× vs 285×), and
one WASM thread ~2.5× slower than one native thread. Unlike Node on x86 (docs/WASM.md: relaxed ~5% slower), Chrome on
the Core Ultra was faster with relaxed SIMD (Accurate 107× vs 81×), so the page prefers relaxed whenever it
validates. First-load times on 127.0.0.1 include the worker start, WASM compile, SHA-256 of each chunk and the Cache
Storage write, and vary from run to run (Firefox and WebKit pay more for the cache write). 100 Mbit/s was simulated
by the dev server (`--throttle-mbit 100`); 116.5 MB needs 9.3 s at that rate. In live mode the status line shows a
lower speed than this table, because partials of short audio count too.

**Memory.** WASM heap (`memory.buffer.byteLength`): Tiny 34 MB; Accurate 118 MB on one thread, 121 MB on four (the
model is written into the heap chunk by chunk, never held twice in WASM); 138 MB after a 46 s live session (the
work arena grows to the longest utterance). Process RSS in Chrome (M2), Accurate, 4 threads: the renderer peaks
~260 MB above the idle page during the download (24 MiB chunks waiting for GC, Cache Storage writes; the browser
process adds ~110 MB for a moment), then settles ~90 MB above idle a few seconds later. `bench_web.py` also samples
the RSS of all browser processes, but those numbers swing by hundreds of MB with GC timing, so they are not quoted.
`performance.measureUserAgentSpecificMemory()` was not used.

**Accuracy in the browser.** On the 20-utterance set, every browser, build and thread count gave the same finals for
a model: Tiny 17/20 and Accurate 15/20 segments byte-identical to native; WER 5.42% for both (a hard sample with many
names; native: Accurate 5.42%, Tiny 5.08%). The real accuracy numbers are the 120-utterance ones below. Fake
microphone in Chrome: Tiny 4.5%, Accurate 3.1% WER against the native offline transcript of the same audio.

Earlier, Tiny only, single-threaded (Chrome 158, `test_web.py`, 24 s): ~70× relaxed, 63–66× SIMD128; page weight on
open without the model 763 KiB in 9 files (206 KiB gzipped; three.js is 676 KiB of it); listening adds the worker,
segmenter, worklet and one ~150 KiB `.wasm`. Local app (Accurate, native): ~58× real time live, partials included.

## Same output as the native engine?

* The in-browser engine gives **byte-identical** output to the documented WASM engine (`wasm/tstt.mjs`, the CLI
  build): 120/120 LibriSpeech utterances (80 test-clean, 40 test-other), both variants, one thread and 4 threads,
  for **both models**. The page's worker in Chrome gives the same finals as the same build in Node (Tiny, and
  Accurate with 4 threads).
* **Accurate model** vs native `build/tstt` (arm64): identical on 104 of 120 utterances, WER 2.84% native vs 2.88%
  WASM. Most differences are punctuation or casing (the TDT model writes both), a few are a letter or a word
  ("Burgson"/"Bergson", "remain"/"remained"). Same cause as for Tiny (below); the TDT decoder's LSTM also calls
  `expf`/`tanhf`.
* The segmenter port cuts at **identical** sample positions to `demo/segmenter.py`, including the 20 s cut, so the
  two tabs split speech the same way.
* Against the **native** engine (`build/tstt` on arm64), transcripts are identical on 108 of 120 utterances (WER
  4.34% native vs 4.42% WASM, ctc_small q8). The rest differ by a token or a letter. The native build lets clang
  contract `a*b+c` into FMA (the WASM build uses `-ffp-contract=off`) and calls the platform libm (`expf`, `logf`,
  `tanhf`, `sinf`, `cosf`), whose last bits differ from wasi-libc's. int8 activation quantization can turn such a
  last-bit difference into a different token. Making the two byte-identical would mean building native with
  `-ffp-contract=off` and bundling the same math functions in both, which changes the native results. With
  `-ffp-contract=off` alone, 23 of 24 matched in a quick check.

## Tests

```sh
.venv/bin/python web/tests/test_parity.py     # WASM lib (1 thread, -mt 4 threads) vs WASM CLI vs native; segmenter
                                              # port vs Python (Node, ~1 min); --model models/accurate.q8.tstt (~3 min)
.venv/bin/python web/tests/test_web.py        # headless Chrome via Playwright: both tabs, fake mic, cache, no
                                              # third-party requests; Accurate: isolation, threads, chunks, cancel +
                                              # resume, model switch (~3 min; needs: uv pip install playwright)
.venv/bin/python web/tests/test_web_best.py   # Best model in headless Chrome: Cohere build, chunks, cache, finals
                                              # vs Node, language picker, phone warning, switch back (no native
                                              # build needed; runs on Windows too)
.venv/bin/python web/tests/test_parity.py --model models/cohere_nano.q4.tstt   # Cohere builds vs WASM CLI vs native
.venv/bin/python web/tests/bench_web.py --live  # the benchmark tables above (Chrome, Firefox, WebKit; ~1 h)
                                              # --models best --no-native on Windows (RSS through psutil)
node demo/tests/test_resampler.mjs            # the shared AudioWorklet resampler
.venv/bin/python web/tests/test_local_app.py  # Local app tab vs `tstt serve` and vs demo/server.py, both models,
                                              # headless Chrome; refused origin; second tab (~2 min)
tools/release.sh && tests/test_installer.sh dist speech.wav   # installer end to end against a local mirror
.venv/bin/python demo/tests/test_stream.py --server native     # protocol, latency and memory of `tstt serve`
```

`make test` also covers `tstt serve`: SHA-1 / base64 / handshake vectors (FIPS 180, RFC 4648, RFC 6455), HTTP and
WebSocket frame parser cases, JSON and UTF-8, and 70,000 fuzz iterations of the frame, HTTP and JSON parsers
(`tests/test_serve.c`, also under ASan + UBSan); a live ASan + UBSan server attacked with malformed HTTP, refused
origins, every protocol violation, 1,000 random / truncated / abandoned connections and a second client
(`tests/test_serve_live.py`, standard library only); and the C segmenter against `demo/segmenter.py` on 27
stream / chunk-size combinations (`tests/test_segmenter_parity.py`, needs numpy).
