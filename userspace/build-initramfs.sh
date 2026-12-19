#!/bin/sh
# Build the minimal initramfs rootfs for the Kindle D01200 mainline port.
# Required environment variables:
#   BUSYBOX_BIN          static ARM busybox binary
#   WPA_SUPPLICANT_BIN   static ARM wpa_supplicant (2.10, wext + internal crypto)
#   FRAME_URL            dashboard raw frame URL, default:
#                        http://192.0.2.10:18080/frame.raw
#   CROSS_COMPILE        toolchain prefix (default arm-linux-gnueabihf-)
# Optional:
#   WPA_CONF             path to wpa_supplicant.conf (default ./etc/wpa_supplicant.conf)
#                        copy etc/wpa_supplicant.conf.example and fill in credentials
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT="$HERE/rootfs"
CC="${CROSS_COMPILE:-arm-linux-gnueabihf-}gcc"
BUSYBOX_BIN="${BUSYBOX_BIN:?set BUSYBOX_BIN to a static ARM busybox}"
WPA_SUPPLICANT_BIN="${WPA_SUPPLICANT_BIN:?set WPA_SUPPLICANT_BIN to a static ARM wpa_supplicant}"
FRAME_URL="${FRAME_URL:-http://192.0.2.10:18080/frame.raw}"
WPA_CONF="${WPA_CONF:-$HERE/etc/wpa_supplicant.conf}"
if [ ! -f "$WPA_CONF" ]; then
  echo "Missing $WPA_CONF (copy etc/wpa_supplicant.conf.example first)" >&2
  exit 1
fi
rm -rf "$OUT"
mkdir -p "$OUT"/bin "$OUT"/sbin "$OUT"/usr/bin "$OUT"/etc "$OUT"/dev "$OUT"/proc "$OUT"/sys "$OUT"/tmp
"$CC" -static -Os -s -DFRAME_URL="\"$FRAME_URL\"" -o "$OUT/init" "$HERE/init.c"
cp "$BUSYBOX_BIN" "$OUT/bin/busybox"
cp "$WPA_SUPPLICANT_BIN" "$OUT/usr/bin/wpa_supplicant"
chmod 755 "$OUT/init" "$OUT/bin/busybox" "$OUT/usr/bin/wpa_supplicant"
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
echo "Built $OUT (create dev/console and dev/null nodes if using as an initramfs source tree)"
