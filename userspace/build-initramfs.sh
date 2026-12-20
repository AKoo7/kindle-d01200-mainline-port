#!/bin/sh
# Build the minimal initramfs rootfs for the Kindle D01200 mainline port.
# Required environment variables:
#   BUSYBOX_BIN          static ARM busybox binary
#   WPA_SUPPLICANT_BIN   static ARM wpa_supplicant (2.10, wext + internal crypto)
# Optional:
#   ROUTER_HOST          OpenWrt gateway IP/hostname (default: 192.0.2.1)
#   SWITCH_HOST          OpenWrt switch IP/hostname (default: 192.0.2.2)
#   CROSS_COMPILE        toolchain prefix (default arm-linux-gnueabihf-)
#   WPA_CONF             path to wpa_supplicant.conf (default ./etc/wpa_supplicant.conf)
#                        copy etc/wpa_supplicant.conf.example and fill in credentials
#   FONT_DIR             directory containing DejaVu TTF fonts
#                        (default /usr/share/fonts/truetype/dejavu/)
# Requires python3 + Pillow to generate the glyph atlas from DejaVu fonts.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT="$HERE/rootfs"
BUILD="$HERE/build"
CC="${CROSS_COMPILE:-arm-linux-gnueabihf-}gcc"
BUSYBOX_BIN="${BUSYBOX_BIN:?set BUSYBOX_BIN to a static ARM busybox}"
WPA_SUPPLICANT_BIN="${WPA_SUPPLICANT_BIN:?set WPA_SUPPLICANT_BIN to a static ARM wpa_supplicant}"
ROUTER_HOST="${ROUTER_HOST:-192.0.2.1}"
SWITCH_HOST="${SWITCH_HOST:-192.0.2.2}"
FONT_DIR="${FONT_DIR:-/usr/share/fonts/truetype/dejavu/}"
WPA_CONF="${WPA_CONF:-$HERE/etc/wpa_supplicant.conf}"
if [ ! -f "$WPA_CONF" ]; then
  echo "Missing $WPA_CONF (copy etc/wpa_supplicant.conf.example first)" >&2
  exit 1
fi
rm -rf "$OUT" "$BUILD"
mkdir -p "$OUT"/bin "$OUT"/sbin "$OUT"/usr/bin "$OUT"/etc "$OUT"/dev "$OUT"/proc "$OUT"/sys "$OUT"/tmp "$BUILD"
FONT_DIR="$FONT_DIR" python3 "$HERE/gen_fonts.py" "$BUILD/kindle_dash_fonts.h"
"$CC" -static -Os -s -o "$OUT/init" "$HERE/init.c"
"$CC" -static -O2 -s -I"$BUILD" \
  -DROUTER_HOST="\"$ROUTER_HOST\"" -DSWITCH_HOST="\"$SWITCH_HOST\"" \
  -o "$OUT/usr/bin/kindle_dash" "$HERE/kindle_dash.c" -lm
cp "$BUSYBOX_BIN" "$OUT/bin/busybox"
cp "$WPA_SUPPLICANT_BIN" "$OUT/usr/bin/wpa_supplicant"
chmod 755 "$OUT/init" "$OUT/usr/bin/kindle_dash" "$OUT/bin/busybox" "$OUT/usr/bin/wpa_supplicant"
for a in sh cat ls sleep md5sum ps dmesg mkdir rm echo printf mount dd nc; do
  ln -sf busybox "$OUT/bin/$a"
done
for a in ifconfig route udhcpc; do
  ln -sf ../bin/busybox "$OUT/sbin/$a"
done
ln -sf ../../bin/busybox "$OUT/usr/bin/wget"
cp "$WPA_CONF" "$OUT/etc/wpa_supplicant.conf"
cp "$HERE/etc/udhcpc.script" "$OUT/etc/udhcpc.script"
chmod 755 "$OUT/etc/udhcpc.script"
echo "Built $OUT (router hosts: gateway=$ROUTER_HOST switch=$SWITCH_HOST)"
echo "Create dev/console (5:1) and dev/null (1:3) nodes if packaging as a directory initramfs."
