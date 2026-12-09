#!/bin/sh
# Release build of the local app: static-ish `tstt` binaries per platform, the models, attribution, SHA256SUMS.
#
#   tools/release.sh                 # every target this machine can build (see below) + models -> dist/
#   tools/release.sh native          # only this machine's OS/arch (what `make release` runs)
#   tools/release.sh linux-x86_64 linux-arm64     # some targets
#   tools/release.sh package         # no build: models, attribution, install.sh, SHA256SUMS around the binaries
#                                    # already in dist/ (the GitHub workflow builds them on separate runners)
#   VERSION=v0.1.0 MODELS_DIR=models tools/release.sh
#
# Targets and how they are built:
#   macos-arm64, macos-x86_64   on macOS with Apple clang (-target ...-apple-macos11 / 10.15); one binary per arch
#   linux-x86_64, linux-arm64   with zig cc (-target ...-linux-musl): fully static, runs on any Linux distribution.
#                               Without zig, on Linux, the native target is built with the system compiler (dynamic
#                               glibc) instead.
# Output (dist/, gitignored), the asset names install.sh downloads:
#   tstt-<os>-<arch>            the binary (CLI + `tstt serve`)
#   tiny.q8.tstt                the Tiny model (13.9 MB)    from $MODELS_DIR/tiny.q8.tstt or ctc_small.q8.tstt
#   accurate.q8.tstt            the Accurate model (117 MB) from $MODELS_DIR/accurate.q8.tstt or pk110t.q8.tstt
#   cohere_nano.q8.tstt         Cohere Transcribe 2 Nano (446 MB, install.sh --multilingual) from $MODELS_DIR/cohere_nano.q8.tstt
#   MODELS-LICENSE.txt          NVIDIA and Cohere attribution and the CC-BY-4.0 / Apache-2.0 notices
#   install.sh                  copy of web/install.sh
#   SHA256SUMS                  sha256 of every file above
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
out=${OUT:-$here/dist}
models=${MODELS_DIR:-$here/models}
version=${VERSION:-$(git -C "$here" describe --tags --match 'v[0-9]*' --always --dirty 2>/dev/null || echo dev)}
os=$(uname -s)
march=$(uname -m)
case "$march" in arm64|aarch64) march=arm64 ;; x86_64|amd64) march=x86_64 ;; esac
case "$os" in Darwin) native=macos-$march ;; Linux) native=linux-$march ;; *) native=unknown ;; esac
have() { command -v "$1" >/dev/null 2>&1; }

targets=
if [ $# -eq 0 ]; then
    [ "$os" = Darwin ] && targets="macos-arm64 macos-x86_64"
    if have zig; then targets="$targets linux-x86_64 linux-arm64"
    elif [ "$os" = Linux ]; then targets="$targets $native"; fi
elif [ "$1" = native ]; then targets=$native
elif [ "$1" = package ]; then targets=
else targets="$*"; fi

mkdir -p "$out"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

build() { # target
    t=$1
    src=$tmp/$t
    mkdir -p "$src"
    cp -R "$here/src" "$here/cli" "$here/Makefile" "$src/"
    common="VERSION=$version"
    case "$t" in
    macos-arm64|macos-x86_64)
        [ "$os" = Darwin ] || { echo "$t: build it on macOS" >&2; return 1; }
        a=${t#macos-}; min=11.0; [ "$a" = x86_64 ] && min=10.15
        make -C "$src" -j4 build/tstt $common ARCH="$a" CC="clang -target $a-apple-macos$min" >"$src/log" 2>&1 \
            || { tail -20 "$src/log"; return 1; }
        strip "$src/build/tstt" ;;
    linux-x86_64|linux-arm64)
        a=${t#linux-}; za=$a; [ "$a" = arm64 ] && za=aarch64
        # musl's default thread stack is 128 KiB: give threads 8 MiB (PT_GNU_STACK size, honoured by musl)
        libs="-lm -pthread -s -Wl,-z,stack-size=8388608"
        if have zig; then
            if [ "$za" = aarch64 ]; then # zig cc spells the ARM feature flags with -mcpu
                make -C "$src" -j4 build/tstt $common ARCH=aarch64 CC="zig cc -target aarch64-linux-musl" AR="zig ar" \
                    LIBS="$libs" BASEFLAGS=-mcpu=generic KFLAGS_neon="-mcpu=generic -DTSTT_NO_DOTPROD" \
                    KFLAGS_dotprod=-mcpu=generic+dotprod KFLAGS_fp16=-mcpu=generic+dotprod+fullfp16 >"$src/log" 2>&1 \
                    || { tail -20 "$src/log"; return 1; }
            else
                make -C "$src" -j4 build/tstt $common ARCH=x86_64 CC="zig cc -target x86_64-linux-musl" AR="zig ar" \
                    LIBS="$libs" >"$src/log" 2>&1 || { tail -20 "$src/log"; return 1; }
            fi
        elif [ "$t" = "$native" ]; then
            echo "($t: no zig, building with the system compiler: dynamic glibc)"
            make -C "$src" -j4 build/tstt $common LIBS="-lm -pthread -s" >"$src/log" 2>&1 || { tail -20 "$src/log"; return 1; }
        else
            echo "$t: needs zig (https://ziglang.org) to cross-compile" >&2; return 1
        fi ;;
    *) echo "unknown target $t (macos-arm64 macos-x86_64 linux-x86_64 linux-arm64)" >&2; return 1 ;;
    esac
    cp "$src/build/tstt" "$out/tstt-$t"
    chmod 755 "$out/tstt-$t"
    printf '%-24s %s\n' "tstt-$t" "$(wc -c < "$out/tstt-$t" | tr -d ' ') bytes"
}

echo "tstt $version -> $out"
for t in $targets; do build "$t"; done

pick() { for f in "$@"; do [ -f "$models/$f" ] && { echo "$models/$f"; return 0; }; done; return 0; }
tiny=$(pick tiny.q8.tstt ctc_small.q8.tstt)
acc=$(pick accurate.q8.tstt pk110t.q8.tstt)
if [ -n "$tiny" ]; then cp "$tiny" "$out/tiny.q8.tstt"; else echo "warning: no Tiny model in $models" >&2; fi
if [ -n "$acc" ]; then cp "$acc" "$out/accurate.q8.tstt"; else echo "warning: no Accurate model in $models" >&2; fi
coh=$(pick cohere_nano.q8.tstt)
if [ -n "$coh" ]; then cp "$coh" "$out/cohere_nano.q8.tstt"; else echo "warning: no Cohere model in $models" >&2; fi
cat > "$out/MODELS-LICENSE.txt" <<'EOF'
tstt models: attribution and licence
====================================

tiny.q8.tstt and accurate.q8.tstt are converted (int8-quantized) versions of NVIDIA's NeMo speech recognition
checkpoints. The models are NVIDIA's work; tstt only converts and runs them.

  tiny.q8.tstt      nvidia/stt_en_conformer_ctc_small
                    https://huggingface.co/nvidia/stt_en_conformer_ctc_small
  accurate.q8.tstt  nvidia/parakeet-tdt_ctc-110m
                    https://huggingface.co/nvidia/parakeet-tdt_ctc-110m

Both checkpoints are published by NVIDIA under the Creative Commons Attribution 4.0 International licence
(CC-BY-4.0), https://creativecommons.org/licenses/by/4.0/ , as stated on their model cards.

Changes made: the weights were converted to the .tstt format with tools/convert.py of
https://github.com/spelabs-ai/tstt (layer norms folded into the following linear layers, weights quantized to int8
per output channel). The conversion changes the outputs slightly (see docs/MODELS.md in that repository for the
measured word error rates). NVIDIA does not endorse tstt.

cohere_nano.q8.tstt is a converted (int8-quantized) version of Cohere's Transcribe 2 Nano checkpoint. The model is
Cohere's work; tstt only converts and runs it.

  cohere_nano.q8.tstt  CohereLabs/cohere-transcribe-2.0-nano
                       https://huggingface.co/CohereLabs/cohere-transcribe-2.0-nano

Published by Cohere under the Apache License 2.0, https://www.apache.org/licenses/LICENSE-2.0 .
Changes made: converted to the .tstt format with tools/convert_cohere.py of https://github.com/spelabs-ai/tstt
(BatchNorm and scale folds, cross-attention projections merged with the encoder bridge, weights quantized to int8
per output channel). The conversion changes the outputs slightly (see docs/BENCHMARKS.md in that repository).
Cohere does not endorse tstt.

If you redistribute these files, keep this notice with them.
EOF
cp "$here/web/install.sh" "$out/install.sh"
(cd "$out" && rm -f SHA256SUMS && files=$(ls | grep -v '^SHA256SUMS$') &&
    if have sha256sum; then sha256sum $files; else shasum -a 256 $files; fi > SHA256SUMS)
echo "SHA256SUMS:"
cat "$out/SHA256SUMS"
