#!/usr/bin/env bash
# Baut die Mod-Firmware fuer den D-Link DCH-S150 aus der Original-Firmware von D-Link.
# Das Repository enthaelt selbst keine D-Link-Dateien; die Original-Firmware laedst du selbst herunter.
#
#   ./build.sh <DCH-S150_REVA_FIRMWARE_v1_23B01.zip | DCHS150A2_FW123B01.bin> [ausgabe.bin]
#
# Umgebungsvariablen:
#   FORCE=1   auch unbekannte Original-Firmware akzeptieren (ungetestet!)
#   ZIG=...   Befehl fuer den Zig-Compiler (Standard: zig oder "python3 -m ziglang")
set -euo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
VERSION=$(cat "$HERE/VERSION")
die() { echo "Fehler: $*" >&2; exit 1; }
info() { echo "==> $*"; }

[ $# -ge 1 ] || { sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'; exit 1; }
IN=$1
OUT=${2:-$HERE/build/DCHS150_MOD_mqtt_v$VERSION.bin}
[ -f "$IN" ] || die "Datei nicht gefunden: $IN"

for c in python3 unsquashfs mksquashfs unzip; do
  command -v "$c" >/dev/null || die "'$c' fehlt (Debian/Ubuntu: apt install python3 squashfs-tools unzip)"
done
MKSQ_HELP=$(mksquashfs -help 2>&1 || true)
grep -qw lzma <<<"$MKSQ_HELP" || die "mksquashfs unterstuetzt kein lzma"

if command -v sha256sum >/dev/null; then sha() { sha256sum "$1" | cut -d' ' -f1; }
else sha() { shasum -a 256 "$1" | cut -d' ' -f1; }; fi

TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT

case "$IN" in
  *.zip|*.ZIP)
    unzip -q -j -o "$IN" '*.bin' -d "$TMP/fw" || die "Keine .bin-Datei im ZIP"
    BIN=$(ls "$TMP"/fw/*.bin | head -n1) ;;
  *) BIN=$IN ;;
esac

SUM=$(sha "$BIN")
if grep -q "^$SUM " "$HERE/firmware.sha256"; then
  info "Original-Firmware erkannt: $(grep "^$SUM " "$HERE/firmware.sha256" | awk '{print $2}')"
elif [ "${FORCE:-0}" = 1 ]; then
  echo "WARNUNG: unbekannte Firmware ($SUM), FORCE=1 gesetzt - ungetestet!" >&2
else
  die "Unbekannte Firmware ($SUM). Unterstuetzt: siehe firmware.sha256 (FORCE=1 zum Erzwingen)"
fi
python3 "$HERE/dchpack.py" info "$BIN"

# Daemon bauen (statisch, MIPS32r2 big endian, soft-float, musl)
DAEMON="$HERE/build/dchmqttd"
if [ ! -x "$DAEMON" ] || [ "$HERE/src/dchmqttd.c" -nt "$DAEMON" ] || [ "$HERE/src/ui.html" -nt "$DAEMON" ] || [ "$HERE/VERSION" -nt "$DAEMON" ]; then
  if [ -z "${ZIG:-}" ]; then
    if command -v zig >/dev/null; then ZIG=zig
    elif python3 -c 'import ziglang' 2>/dev/null; then ZIG="python3 -m ziglang"
    else die "Zig-Compiler fehlt (pip install ziglang)"; fi
  fi
  info "Kompiliere dchmqttd mit $ZIG"
  mkdir -p "$HERE/build"
  python3 "$HERE/tools/embed.py" "$HERE/src/ui.html" APP_HTML > "$HERE/build/ui_html.h"
  $ZIG cc -target mips-linux-musleabi -mcpu=mips32r2 -msoft-float -static -Os -s \
      -DVERSION="\"$VERSION\"" -I"$HERE/build" -o "$DAEMON" "$HERE/src/dchmqttd.c"
fi

info "Entpacke Original"
python3 "$HERE/dchpack.py" unpack "$BIN" "$TMP/work" >/dev/null
R=$TMP/work/root

info "Fuege Mod-Dateien hinzu"
install -m 755 "$DAEMON" "$R/usr/sbin/dchmqttd"
for f in "$HERE"/overlay/usr/sbin/*; do install -m 755 "$f" "$R/usr/sbin/"; done
echo "$VERSION" > "$R/version.mod"
# Den D-Link-Start (control_center) durch das eigene Init-Skript ersetzen
RCS="$R/etc/rc.d/rcS"
grep -q '^control_center &$' "$RCS" || die "rcS: Zeile 'control_center &' nicht gefunden"
sed -e 's|^control_center &$|/usr/sbin/mod_init.sh </dev/null >/dev/null 2>\&1 \& # DCH-S150 Mod, ersetzt control_center|' "$RCS" > "$TMP/rcS"
cat "$TMP/rcS" > "$RCS"
grep -q '^/usr/sbin/mod_init.sh' "$RCS" || die "rcS konnte nicht angepasst werden"

info "Packe neues Image"
mkdir -p "$(dirname "$OUT")"
python3 "$HERE/dchpack.py" pack "$BIN" "$R" "$OUT" --mod-version "$VERSION"

info "Aenderungen gegenueber dem Original:"
python3 "$HERE/dchpack.py" diff "$BIN" "$OUT"
info "Fertig: $OUT"
info "SHA-256: $(sha "$OUT")"
