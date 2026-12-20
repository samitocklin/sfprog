#!/bin/sh
# Build a synthetic SFF-8472 module image (a0.bin + a2.bin) for the offline tests.
# Usage: tests/mkfixture.sh DIR SFPROG
set -eu
D=$1; BIN=$2
mkdir -p "$D"
# blank pages: A0 0-127 zero, 128-255 0xff (typical unprogrammed upper half); A2 zero
{ dd if=/dev/zero bs=128 count=1; dd if=/dev/zero bs=128 count=1 | tr '\000' '\377'; } 2>/dev/null > "$D/a0.bin"
dd if=/dev/zero of="$D/a2.bin" bs=256 count=1 2>/dev/null
bytes() { # FILE OFF hex...
	f=$1; o=$2; shift 2; s=""
	for b in "$@"; do s="$s$(printf '\\%03o' "0x$b")"; done
	printf "$s" | dd of="$f" bs=1 seek="$o" conv=notrunc 2>/dev/null
}
text() { printf '%s' "$3" | dd of="$1" bs=1 seek="$2" conv=notrunc 2>/dev/null; }
A=$D/a0.bin
bytes $A 0 03 04 07 10          # SFP, LC, 10GBASE-SR
bytes $A 11 06 67               # 64B/66B, 10300 MBd
bytes $A 16 08 03 00 1e         # OM2 80 m, OM1 30 m, OM3 300 m
text  $A 20 "SFPROG TEST     "
text  $A 40 "TEST-10GSR      "
text  $A 56 "A   "
bytes $A 60 03 52               # 850 nm
bytes $A 64 00 1a
text  $A 68 "TEST0001        "
text  $A 84 "261220  "
bytes $A 92 68 f0 03            # DDM internal cal, enhanced, SFF-8472 rev 10.2
text  $A 96 "FIXTURE VENDOR AREA"
"$BIN" checksum --fix "$A" >/dev/null || true
bytes $D/a2.bin 96 19 00 81 34 0b b8 13 88 00 c8   # 25 C, 3.3 V, 6 mA, -3 dBm, -17 dBm
