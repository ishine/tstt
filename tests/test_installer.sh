#!/bin/sh
# End-to-end test of web/install.sh against a local mirror of the release files (nothing is published yet).
#
#   tools/release.sh && tests/test_installer.sh dist [speech.wav]
#
# 1. serves DIST with python3 -m http.server on a free port (the mirror);
# 2. a fresh temporary HOME: `curl -fsSL MIRROR/install.sh | TSTT_DOWNLOAD_BASE=MIRROR sh -s -- --no-start`;
#    checks the binary and the model; re-runs with --accurate (Tiny is skipped, Accurate added);
# 3. a mirror with one corrupted model: the installer must fail and install nothing;
# 4. the real thing: `curl | sh` without --no-start (it starts `tstt serve` on a free port), then a WebSocket client
#    (tests/ws_client.py) streams speech.wav and must get a transcript; then the server is stopped;
# 5. if DIST has cohere_nano.q8.tstt: re-run with --multilingual, start `tstt serve`, the web default must be the
#    Cohere model, and a WebSocket session (lang en, then a bad language) must transcribe / be refused.
# Needs: sh, curl, python3 (standard library only).
set -eu
dist=$(cd "${1:?usage: tests/test_installer.sh DIST_DIR [speech.wav]}" && pwd)
wav=${2:-}
here=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d)
pids=
cleanup() { for p in $pids; do kill "$p" 2>/dev/null || true; done; rm -rf "$work"; }
trap cleanup EXIT INT TERM
fail=0
ok() { echo "ok   $*"; }
bad() { echo "FAIL $*"; fail=1; }
freeport() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'; }
mirror() { # dir -> base URL
    p=$(freeport)
    (cd "$1" && exec python3 -m http.server "$p" --bind 127.0.0.1 >/dev/null 2>&1) &
    pids="$pids $!"
    i=0; until curl -fs "http://127.0.0.1:$p/SHA256SUMS" >/dev/null 2>&1; do i=$((i+1)); [ $i -gt 50 ] && break; sleep 0.1; done
    echo "http://127.0.0.1:$p"
}
inst() { # home base args...
    h=$1; b=$2; shift 2
    env -i HOME="$h" PATH=/usr/bin:/bin:/usr/sbin:/sbin sh -c "curl -fsSL $b/install.sh | TSTT_DOWNLOAD_BASE=$b sh -s -- $*"
}

base=$(mirror "$dist")
echo "mirror: $base"
H=$work/home1; mkdir -p "$H"
if inst "$H" "$base" --no-start > "$work/out1" 2>&1 && [ -x "$H/.tstt/bin/tstt" ] && [ -f "$H/.tstt/models/tiny.q8.tstt" ] \
    && [ ! -f "$H/.tstt/models/accurate.q8.tstt" ] && [ -f "$H/.tstt/models/MODELS-LICENSE.txt" ]; then
    ok "fresh install (curl | sh, non-interactive): $("$H/.tstt/bin/tstt" --version), Tiny model only"
else bad "fresh install"; cat "$work/out1"; fi
if inst "$H" "$base" --accurate --no-start > "$work/out2" 2>&1 && grep -q "tiny.q8.tstt: already installed" "$work/out2" \
    && [ -f "$H/.tstt/models/accurate.q8.tstt" ]; then ok "re-run with --accurate: Tiny skipped, Accurate added"
else bad "re-run with --accurate"; cat "$work/out2"; fi

cp -R "$dist" "$work/bad"
printf x >> "$work/bad/tiny.q8.tstt"
badbase=$(mirror "$work/bad")
H2=$work/home2; mkdir -p "$H2"
if inst "$H2" "$badbase" --no-start > "$work/out3" 2>&1; then bad "corrupted model accepted"; cat "$work/out3"
elif grep -q "SHA-256 mismatch" "$work/out3" && [ ! -e "$H2/.tstt/bin/tstt" ] && [ ! -e "$H2/.tstt/models/tiny.q8.tstt" ]; then
    ok "corrupted model: SHA-256 mismatch, nothing installed"
else bad "corrupted model: unexpected result"; cat "$work/out3"; fi

H3=$work/home3; mkdir -p "$H3"
port=$(freeport)
inst "$H3" "$base" --port "$port" > "$work/out4" 2>&1 &
pids="$pids $!"
i=0; until curl -fs "http://127.0.0.1:$port/health" > "$work/health" 2>/dev/null; do i=$((i+1)); [ $i -gt 600 ] && break; sleep 0.1; done
if grep -q '"ok":true' "$work/health" 2>/dev/null; then ok "curl | sh started tstt serve on 127.0.0.1:$port: $(cat "$work/health")"
else bad "server did not start"; cat "$work/out4"; fi
if [ -n "$wav" ]; then
    if python3 "$here/tests/ws_client.py" --port "$port" --pace 0 --origin https://tstt.spelabs.ai "$wav" > "$work/ws.json"; then
        ok "WebSocket session (origin https://tstt.spelabs.ai): $(python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d["model"], "|", d["finals"], "finals |", d["text"][:100])' "$work/ws.json")"
    else bad "WebSocket session"; cat "$work/ws.json"; fi
fi
pkill -f "$H3/.tstt/bin/tstt serve" 2>/dev/null || true

if [ -f "$dist/cohere_nano.q8.tstt" ]; then
    if inst "$H" "$base" --multilingual --no-start > "$work/out5" 2>&1 && grep -q "tiny.q8.tstt: already installed" "$work/out5" \
        && [ -f "$H/.tstt/models/cohere_nano.q8.tstt" ]; then ok "re-run with --multilingual: Tiny skipped, Cohere added"
    else bad "re-run with --multilingual"; cat "$work/out5"; fi
    port=$(freeport)
    HOME="$H" "$H/.tstt/bin/tstt" serve --port "$port" > "$work/out6" 2>&1 &
    pids="$pids $!"
    i=0; until curl -fs "http://127.0.0.1:$port/health" > "$work/health2" 2>/dev/null; do i=$((i+1)); [ $i -gt 600 ] && break; sleep 0.1; done
    if [ -n "$wav" ]; then
        if python3 "$here/tests/ws_client.py" --port "$port" --pace 0 --lang en --origin https://tstt.spelabs.ai "$wav" > "$work/ws2.json" \
            && grep -q '"model": "cohere_nano.q8.tstt"' "$work/ws2.json"; then
            ok "multilingual session (web default = Cohere, lang en): $(python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); print(d["finals"], "finals |", d["text"][:100])' "$work/ws2.json")"
        else bad "multilingual session"; cat "$work/ws2.json" "$work/out6"; fi
        if python3 "$here/tests/ws_client.py" --port "$port" --pace 0 --lang xx --origin https://tstt.spelabs.ai "$wav" > "$work/ws3.json" 2>&1; then :; fi
        if grep -q "unsupported language" "$work/ws3.json"; then ok "unknown language refused: unsupported language 'xx'"
        else bad "unknown language not refused"; cat "$work/ws3.json"; fi
    fi
    kill $(echo $pids | awk '{print $NF}') 2>/dev/null || true
fi
[ $fail -eq 0 ] && echo "INSTALLER TEST PASSED" || echo "INSTALLER TEST FAILED"
exit $fail
