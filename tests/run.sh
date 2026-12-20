#!/bin/sh
# Offline tests: exercise edit/checksum/diff and the full write path against a simulated
# module (--image). Needs no hardware. Usage: tests/run.sh [path/to/sfprog]
set -eu
BIN=$(cd "$(dirname "${1:-./sfprog}")" && pwd)/$(basename "${1:-./sfprog}")
HERE=$(cd "$(dirname "$0")" && pwd)
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
cd "$T"
SRC=$T/fixture
sh "$HERE/mkfixture.sh" "$SRC" "$BIN"
pass=0
ok() { pass=$((pass + 1)); echo "ok $pass - $1"; }
fail() { echo "FAIL - $1"; exit 1; }

"$BIN" --version >/dev/null && ok "version"
"$BIN" checksum "$SRC/a0.bin" >/dev/null && ok "reference image checksums valid"
"$BIN" info "$SRC/a0.bin" "$SRC/a2.bin" | grep -q "part number   : TEST-10GSR" && ok "offline info decodes PN"

"$BIN" edit "$SRC/a0.bin" -o clone.bin --vendor "HP" --pn "J9150A" --sn "CN12345678" >/dev/null
"$BIN" checksum clone.bin >/dev/null && ok "edit keeps checksums valid"
"$BIN" info clone.bin | grep -q "part number   : J9150A" && ok "edit sets PN"
n=$("$BIN" diff "$SRC/a0.bin" clone.bin | tail -1 | cut -d' ' -f1)
[ "$n" -gt 0 ] && ok "diff reports $n changed bytes"

cp clone.bin bad.bin; printf '\001' | dd of=bad.bin bs=1 seek=63 conv=notrunc 2>/dev/null
if "$BIN" checksum bad.bin >/dev/null; then fail "bad checksum not detected"; fi
ok "corrupt CC_BASE detected"
"$BIN" checksum --fix bad.bin >/dev/null && "$BIN" checksum bad.bin >/dev/null && ok "checksum --fix"

# simulated module = copy of the Intel module
mkdir mod && cp "$SRC/a0.bin" "$SRC/a2.bin" mod/
"$BIN" --image mod write clone.bin --dry-run | grep -q "dry run" && ok "write --dry-run"
cmp -s mod/a0.bin "$SRC/a0.bin" && ok "dry run left module untouched"
"$BIN" --image mod -y write clone.bin --backup-dir bk >/dev/null && ok "write"
cmp -s mod/a0.bin clone.bin && ok "module now equals clone image"
[ "$(ls bk | wc -l)" -eq 1 ] && cmp -s bk/*.bin "$SRC/a0.bin" && ok "backup holds original"
"$BIN" --image mod -y write clone.bin --no-backup | grep -q "already matches" && ok "idempotent rewrite"
"$BIN" --image mod -y write "$SRC/a0.bin" --no-backup >/dev/null && cmp -s mod/a0.bin "$SRC/a0.bin" && ok "restore original"
"$BIN" --image mod dump out >/dev/null && cmp -s out/a0.bin "$SRC/a0.bin" && ok "dump"
"$BIN" --image mod dump --store store >/dev/null && [ -f store/SFPROG_TEST/TEST-10GSR/TEST0001/a2.bin ] && ok "dump --store layout"
if "$BIN" --image mod dump out >/dev/null 2>&1; then fail "dump overwrote without --force"; fi
ok "dump refuses to overwrite"
"$BIN" --image mod read -s 20 -n 16 -o - | grep -q "SFPROG TEST" && ok "raw read"
"$BIN" info "$SRC/a0.bin" "$SRC/a2.bin" | grep -q "temperature   : 25.00 C" && ok "DDM decode"
"$BIN" info "$SRC/a0.bin" "$SRC/a2.bin" | grep -q "rx power      : 0.0200 mW / -16.99 dBm" && ok "DDM rx power"
if "$BIN" bogus >/dev/null 2>&1; then fail "unknown command accepted"; fi
ok "unknown command rejected"
echo "all $pass tests passed"
