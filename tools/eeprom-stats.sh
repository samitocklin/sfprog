#!/bin/sh
# Print a markdown summary of the EEPROM collection (used for the README stats section).
# Usage: tools/eeprom-stats.sh [sfprog binary] [eeproms dir]
set -eu
BIN=${1:-./sfprog}
DIR=${2:-eeproms}

oem() { # classify the OEM coding from A0h vendor area 96-255
	v=$(dd if="$1" bs=1 skip=96 count=160 2>/dev/null | tr -c '[:print:]' '.')
	case "$v" in
	HP*) echo "HP ProCurve/Aruba" ;;
	*ALA*) echo "Alcatel-Lucent/Nokia" ;;
	*) if [ -z "$(dd if="$1" bs=1 skip=96 count=32 2>/dev/null | tr -d '\000\377')" ]; then
		echo "none"; else echo "other/unknown"; fi ;;
	esac
}

total=0
rows=""
for a0 in "$DIR"/*/*/*/a0.bin; do
	[ -f "$a0" ] || continue
	total=$((total + 1))
	info=$("$BIN" info "$a0")
	f() { echo "$info" | sed -n "s/^  $1 *: //p" | head -1; }
	type=$(f compliance | sed 's/  \[.*//')
	rows="$rows| $(f vendor) | $(f 'part number') | $type, $(f wavelength) | $(oem "$a0") | $(f 'CC_BASE' | cut -d' ' -f2)/$(f 'CC_EXT' | cut -d' ' -f2) |
"
done
if [ "$total" -eq 0 ]; then echo "No dumps published yet."; exit 0; fi
coded=$(printf '%s' "$rows" | grep -vc '| none |' || true)

echo "$total modules, $coded OEM-coded."
echo
echo "| Vendor field | Part number | Type | OEM coding | Checksums |"
echo "|---|---|---|---|---|"
printf '%s' "$rows"
