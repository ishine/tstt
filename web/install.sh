#!/bin/sh
# tstt local app installer (macOS and Linux). Installs into ~/.tstt, no sudo, then starts the local app.
#
#   curl -fsSL https://tstt.spelabs.ai/install.sh | sh
#   curl -fsSL https://tstt.spelabs.ai/install.sh | sh -s -- --accurate     # also the Accurate model
#   curl -fsSL https://tstt.spelabs.ai/install.sh | sh -s -- --multilingual # also Cohere Transcribe 2 Nano
#
# Options (after `sh -s --`):
#   --accurate         also install the Accurate model (117 MB; the local app then uses it)
#   --multilingual     also install Cohere Transcribe 2 Nano (446 MB; best accuracy, 14 languages; the local app
#                      then uses it, in English unless you start it with `tstt serve --lang CODE` or pick a language
#                      in the web app)
#   --tiny             only the Tiny model (14 MB), don't ask
#   --no-start         install only; don't start the local app
#   --port N           start it on port N instead of 8765 (open the web app with ?port=N)
#   --allow-origin URL also accept WebSocket connections from this page origin (repeatable)
#   --dir DIR          install somewhere else than ~/.tstt
# Environment:
#   TSTT_DOWNLOAD_BASE  where the release files are (default: the latest GitHub release of spelabs-ai/tstt), e.g. a
#                       local mirror for testing: TSTT_DOWNLOAD_BASE=http://127.0.0.1:9000
#   TSTT_VERSION        a release tag (e.g. v0.1.0) instead of the latest release
#   TSTT_HOME           same as --dir
#   TSTT_MODELS         tiny | accurate (= tiny + accurate) | multilingual (= tiny + Cohere)   TSTT_NO_START=1   same
#                       as the flags
#
# What it does: detects your OS and CPU, downloads the `tstt` binary and the model(s) plus SHA256SUMS, checks every
# file's SHA-256, puts the binary in ~/.tstt/bin and the models in ~/.tstt/models, and runs `tstt serve`
# (127.0.0.1:8765 only). Re-running it updates the binary and skips models that are already there.
# Uninstall: rm -rf ~/.tstt
set -eu

repo=spelabs-ai/tstt
home=${TSTT_HOME:-$HOME/.tstt}
want=${TSTT_MODELS:-}
start=1
port=
origins=
[ -n "${TSTT_NO_START:-}" ] && start=
while [ $# -gt 0 ]; do
    case "$1" in
    --accurate) want=accurate ;;
    --multilingual) want=multilingual ;;
    --tiny) want=tiny ;;
    --no-start) start= ;;
    --port) [ $# -ge 2 ] || { echo "--port needs a value" >&2; exit 2; }; port=$2; shift ;;
    --allow-origin) [ $# -ge 2 ] || { echo "--allow-origin needs a value" >&2; exit 2; }; origins="$origins
$2"; shift ;;
    --dir) [ $# -ge 2 ] || { echo "--dir needs a value" >&2; exit 2; }; home=$2; shift ;;
    -h|--help) sed -n '2,28p' "$0" 2>/dev/null || echo "see https://github.com/$repo#local-app"; exit 0 ;;
    *) echo "tstt install: unknown option $1" >&2; exit 2 ;;
    esac
    shift
done
if [ -n "${TSTT_DOWNLOAD_BASE:-}" ]; then base=${TSTT_DOWNLOAD_BASE%/}
elif [ -n "${TSTT_VERSION:-}" ]; then base=https://github.com/$repo/releases/download/$TSTT_VERSION
else base=https://github.com/$repo/releases/latest/download; fi

say() { printf '%s\n' "$*"; }
die() { printf 'tstt install: %s\n' "$*" >&2; exit 1; }

# ---------------------------------------------------------------- platform
os=$(uname -s)
arch=$(uname -m)
case "$os" in
Darwin) os=macos
    # an x86_64 shell under Rosetta on Apple silicon: install the native arm64 binary
    [ "$arch" = x86_64 ] && [ "$(sysctl -n sysctl.proc_translated 2>/dev/null || echo 0)" = 1 ] && arch=arm64 ;;
Linux) os=linux ;;
MINGW*|MSYS*|CYGWIN*) die "native Windows is not supported yet. Use WSL (wsl --install), then run this in the WSL shell." ;;
*) die "unsupported OS: $os (macOS and Linux only for now)" ;;
esac
case "$arch" in
arm64|aarch64) arch=arm64 ;;
x86_64|amd64) arch=x86_64 ;;
*) die "unsupported CPU: $arch (arm64 and x86_64 only for now)" ;;
esac
bin_asset=tstt-$os-$arch

# ---------------------------------------------------------------- tools
if command -v curl >/dev/null 2>&1; then dl() { curl -fL --proto '=https,http' --retry 2 -sS -o "$2" "$1"; }
elif command -v wget >/dev/null 2>&1; then dl() { wget -q -O "$2" "$1"; }
else die "needs curl or wget"; fi
if command -v sha256sum >/dev/null 2>&1; then sha() { sha256sum "$1" | cut -d' ' -f1; }
elif command -v shasum >/dev/null 2>&1; then sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
elif command -v openssl >/dev/null 2>&1; then sha() { openssl dgst -sha256 "$1" | sed 's/.*= *//'; }
else die "needs sha256sum, shasum or openssl to verify the downloads"; fi

# interactive question (curl | sh: stdin is the script, so ask on the terminal)
ask() {
    [ -t 1 ] || return 1
    { exec 3</dev/tty; } 2>/dev/null || return 1
    printf '%s ' "$1"
    read -r ans <&3 || ans=
    exec 3<&-
    case "$ans" in y|Y|yes|YES) return 0 ;; *) return 1 ;; esac
}

tmp=$(mktemp -d 2>/dev/null || mktemp -d -t tstt)
trap 'rm -rf "$tmp"' EXIT INT TERM

say "tstt local app: installing for $os-$arch into $home"
dl "$base/SHA256SUMS" "$tmp/SHA256SUMS" || die "could not download $base/SHA256SUMS"
expected() { awk -v f="$1" '$2 == f || $2 == "*" f { print $1; exit }' "$tmp/SHA256SUMS"; }

# stage NAME DEST: download into tmp and verify (nothing is installed until every file has been verified)
: > "$tmp/plan"
stage() {
    sum=$(expected "$1")
    [ -n "$sum" ] || die "$1 is not in SHA256SUMS (no build for this platform?)"
    if [ -f "$2" ] && [ "$(sha "$2")" = "$sum" ]; then say "  $1: already installed"; return 0; fi
    say "  downloading $1"
    dl "$base/$1" "$tmp/$1" || die "could not download $base/$1"
    got=$(sha "$tmp/$1")
    [ "$got" = "$sum" ] || die "$1: SHA-256 mismatch (expected $sum, got $got). Nothing was installed."
    printf '%s\t%s\n' "$1" "$2" >> "$tmp/plan"
}

if [ -z "$want" ]; then
    if [ -f "$home/models/cohere_nano.q8.tstt" ]; then want=multilingual
    elif [ -f "$home/models/accurate.q8.tstt" ]; then want=accurate
    elif ask "Also download the Accurate model (117 MB, fewer errors; the Tiny one is 14 MB)? [y/N]"; then want=accurate
    else want=tiny; fi
fi
case "$want" in tiny|accurate|multilingual) ;; *) die "TSTT_MODELS must be tiny, accurate or multilingual" ;; esac

stage "$bin_asset" "$home/bin/tstt"
stage tiny.q8.tstt "$home/models/tiny.q8.tstt"
if [ "$want" = accurate ]; then stage accurate.q8.tstt "$home/models/accurate.q8.tstt"; fi
if [ "$want" = multilingual ]; then stage cohere_nano.q8.tstt "$home/models/cohere_nano.q8.tstt"; fi
stage MODELS-LICENSE.txt "$home/models/MODELS-LICENSE.txt"
[ -f "$tmp/$bin_asset" ] && chmod 755 "$tmp/$bin_asset"
mkdir -p "$home/bin" "$home/models"
tab=$(printf '\t')
while IFS="$tab" read -r name dest; do
    mv -f "$tmp/$name" "$dest.new" && mv -f "$dest.new" "$dest"
done < "$tmp/plan"
# curl does not set the quarantine flag, but if this script was saved by a browser, clear it for our binary
if [ "$os" = macos ]; then xattr -d com.apple.quarantine "$home/bin/tstt" 2>/dev/null || true; fi
"$home/bin/tstt" --version >/dev/null 2>&1 || die "the installed binary does not run on this machine ($home/bin/tstt)"

say ""
say "Installed $("$home/bin/tstt" --version) in $home"
say "  models: $(cd "$home/models" && ls *.tstt | tr '\n' ' ')(licences: $home/models/MODELS-LICENSE.txt)"
say "  start it any time with:  $home/bin/tstt serve"
case ":$PATH:" in *":$home/bin:"*) ;; *) say "  (or add it to your PATH:  export PATH=\"$home/bin:\$PATH\")" ;; esac
say "  uninstall:               rm -rf $home"
say ""
if [ -n "$start" ]; then
    say "Starting the local app. Keep this window open; Ctrl-C stops it."
    set -- "$home/bin/tstt" serve
    [ -n "$port" ] && set -- "$@" --port "$port"
    if [ -n "$origins" ]; then
        nl=$(printf '\n')
        old_ifs=$IFS; IFS=$nl
        for o in $origins; do [ -n "$o" ] && set -- "$@" --allow-origin "$o"; done
        IFS=$old_ifs
    fi
    exec "$@" </dev/null
fi
