# Installing the mainline port on a stock Kindle Touch (D01200 / Whitney)

This guide covers installing the self-contained mainline Linux 7.3.9 image on
an unmodified **Kindle Touch D01200** (board `Whitney`, stock firmware 5.3.2.1
tested). The final result replaces only the stock kernel in eMMC and boots the
mainline kernel automatically through the existing stock U-Boot
`bootcmd=bootm 0x41000`.

Stock partitions and the stock rootfs are **not** modified. The minimal
initramfs is embedded inside the new kernel image and runs entirely from RAM.
It brings up WiFi, connects directly to the OpenWrt gateway and switch HTTP
stats endpoints (`/cgi-bin/kindle-stats`), renders the dashboard on the Kindle,
and updates the e-ink display — no host dashboard server is needed at runtime.

> **Read before flashing**
>
> - This procedure is specific to the D01200 / Whitney hardware and eMMC
>   layout of stock firmware 5.3.2.1. Verify the offsets on your own unit
>   before writing; do not use these commands on other Kindle models.
> - The stock kernel slot at eMMC byte `0x41000` is backed up first. Do not
>   skip that step; it is your restore path.
> - Do not change U-Boot environment variables. The stock
>   `bootcmd=bootm 0x41000` is left untouched.
> - Keep power connected and do not interrupt an eMMC write.
> - Stock user data and the stock UI remain intact on the untouched rootfs
>   partition; after flashing, the device boots directly into the mainline
>   userspace (serial shell + e-ink dashboard).

## What the install writes

| Region | Purpose |
| --- | --- |
| eMMC byte `0x41000`, `0x500000` bytes | Stock kernel region (backed up before writing) |
| eMMC byte `0x900000`, `0x500000` bytes | Unused stock gap; used for the on-device stock backup |
| eMMC byte `0x41000` after flashing | Mainline `mainline-whitney-dash.uImage` (embedded initramfs) |

The new image starts at byte `0x41000` and must end before byte `0x900000`
(maximum usable image size `0x8BF000` bytes = 17,912 blocks), otherwise it
would overwrite the on-device backup.

The stock `bootcmd=bootm 0x41000` loads the uImage from this byte offset on
every normal power-up. The tested image with the on-device dashboard is
8,622,238 bytes (`0x41C9` blocks).

## 1. Build or prepare the install image

You can use a `mainline-whitney.uImage` built from this repository as described
in the main README. The image must include your WiFi credentials and the
dashboard frame URL, because both are compiled into the embedded initramfs.

### Kernel, firmware, and initramfs inputs

1. Extract a pristine Linux 7.3.9 tree and apply the patch:

   ```sh
   tar xJf linux-7.3.9.tar.xz
   cd linux-7.3.9
   git apply /path/to/kindle-port/patches/0001-kindle-d01200-mainline-port.patch
   cp /path/to/kindle-port/config/whitney.config .config
   ```

2. Populate a firmware directory referenced by
   `CONFIG_EXTRA_FIRMWARE_DIR`:

   ```text
   firmware-dir/
     builtin_wrf.bin
     ath6k/AR6003/hw2.1.1/bdata.SD31.bin
     ath6k/AR6003/hw2.1.1/fw-2.bin
     ath6k/AR6003/hw2.1.1/fw-3.bin
   ```

   - The three `ath6k` files are the standard AR6003 SDIO firmware files from
     `linux-firmware`.
   - `builtin_wrf.bin` is the panel's full waveform proxy
     (`/var/local/eink/panel/*.wrf` on the stock Kindle user partition, e.g.
     `/dev/mmcblk0p3` on stock firmware or `/dev/mmcblk2p3` from mainline;
     1,172,655 bytes on the tested ED060SCGT1 panel, mode version 4, with 14
     temperature ranges). Copy the `.wrf` file into the firmware directory as
     `builtin_wrf.bin` (it can also be dumped from the panel SPI flash at
     offset `0x886`). The driver selects the 25 °C temperature range
     (`temp_idx=8`) and uses 2.22 V VCOM from the panel data.
   - The 48,786-byte built-in 25 °C waveform fallback from the vendor GPL
     `drivers/video/eink/waveform/builtin_waveform.h` still works, but shows
     visible ghosting when dashboard pages change; prefer the full panel
     `.wrf` waveform.

   Reference SHA-256 checksums for the tested inputs:

   ```text
   0563c2e3c5f49ee2b1358b8df2fd00351981870bd38b927f26329f2e6dccad8b  builtin_wrf.bin (panel .wrf)
   2bd79ecb33d7644702e250cb544c8a4dfcb73f4264b47b445ee94467b1d9d2f2  bdata.SD31.bin
   05cbc35708afa22dadef1b4ae7fb8532262565bbbae95faa2c6a93ab12800994  fw-2.bin
   b627e9c74010a0947e2ab9a7138344ec2985ba3934e1ab7085fb45a75599645c  fw-3.bin
   ```

### Minimal userspace

The initramfs needs static ARM builds of:

- BusyBox 1.36.1 with `CONFIG_STATIC=y`, `CONFIG_LFS=y`, and the applets used by
  `init.c` (`sh`, `ifconfig`, `route`, `udhcpc`, `wget`, `dd`, `nc`, `cat`, `ls`,
  `ps`, `dmesg`, `md5sum`, `mount`, `sleep`, `mkdir`, `rm`, `echo`, `printf`).
- `wpa_supplicant` 2.10 built with `CONFIG_DRIVER_WEXT=y`,
  `CONFIG_TLS=internal`, `CONFIG_INTERNAL_LIBTOMMATH=y` and no OpenSSL/libnl/EAP
  dependencies.

The on-device dashboard sources are `userspace/kindle_dash.c` and
`userspace/gen_fonts.py`. `gen_fonts.py` uses Python 3 + Pillow and the DejaVu
fonts (`fonts-dejavu-core`) to generate a glyph atlas header at build time.
`userspace/init.c` starts WiFi and respawns `/usr/bin/kindle_dash`.

Configure WiFi and router addresses, then assemble the rootfs:

```sh
cp userspace/etc/wpa_supplicant.conf.example userspace/etc/wpa_supplicant.conf
chmod 600 userspace/etc/wpa_supplicant.conf
# edit SSID and PASSPHRASE in userspace/etc/wpa_supplicant.conf

ROUTER_HOST=192.0.2.1 SWITCH_HOST=192.0.2.2 \
BUSYBOX_BIN=/path/to/static/busybox \
WPA_SUPPLICANT_BIN=/path/to/static/wpa_supplicant \
./userspace/build-initramfs.sh
```

Replace `192.0.2.1` and `192.0.2.2` with the actual OpenWrt gateway and switch
addresses. The router addresses, WiFi credentials, and DHCP settings live in
the embedded initramfs in the kernel image, so do not publish a built image
containing private credentials.

`wpa_supplicant.conf.example` uses WPA2-PSK (`key_mgmt=WPA-PSK`, `proto=RSN`).
Use a 2.4 GHz network.

### Build the uImage

In the Linux tree, point the kernel config at your generated rootfs and
firmware directory, then build:

```sh
./scripts/config --set-str INITRAMFS_SOURCE /path/to/kindle-port/userspace/rootfs
./scripts/config --set-str EXTRA_FIRMWARE_DIR /path/to/firmware-dir
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- olddefconfig

make -j"$(nproc)" ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- zImage dtbs

cat arch/arm/boot/zImage \
    arch/arm/boot/dts/nxp/imx/imx50-amazon-whitney.dtb > /tmp/zImage-dtb

mkimage -A arm -O linux -T kernel -C none \
  -a 0x70008000 -e 0x70008000 -n "Linux-7.3.9-whitney" \
  -d /tmp/zImage-dtb mainline-whitney.uImage
```

Check the resulting image size and block count:

```sh
SIZE=$(stat -c%s mainline-whitney.uImage)
BLOCKS=$(( (SIZE + 511) / 512 ))
printf 'size=%d bytes  blocks=%d  0x%x\n' "$SIZE" "$BLOCKS" "$BLOCKS"
test "$SIZE" -le $((0x8BF000)) || echo 'ERROR: image is too large for the kernel slot'
mkimage -l mainline-whitney.uImage
```

The tested image reports `Image Type: ARM Linux Kernel Image (uncompressed)`
and `Data Size: 8622174 Bytes` (file size 8,622,238 bytes, `0x41C9` blocks).
If your image exceeds `0x8BF000` bytes, reduce the initramfs or kernel config
before flashing.

### Router stats endpoint

The Kindle fetches live stats directly from both OpenWrt routers over HTTP.
Install the read-only CGI endpoint on the gateway and switch:

```sh
scp router/kindle_stats.cgi root@192.0.2.1:/www/cgi-bin/kindle-stats
scp router/kindle_stats.cgi root@192.0.2.2:/www/cgi-bin/kindle-stats
ssh root@192.0.2.1 'chmod 755 /www/cgi-bin/kindle-stats'
ssh root@192.0.2.2 'chmod 755 /www/cgi-bin/kindle-stats'
```

The existing uhttpd on port 80 serves:

- `http://<ROUTER_HOST>/cgi-bin/kindle-stats` — gateway stats
- `http://<SWITCH_HOST>/cgi-bin/kindle-stats` — switch stats

Verify with `curl http://192.0.2.1/cgi-bin/kindle-stats` (should end with
`END`). The endpoint is read-only and unauthenticated; keep it on a trusted LAN.

`dashboard/openwrt_dashboard.py` is the legacy host-side renderer kept for
reference; it is not needed when the Kindle runs `kindle_dash` directly.

## 2. Enter the stock U-Boot BIST shell

1. Connect a UART adapter to the Kindle's debug UART (`ttymxc0`) at
   **115200 8N1**, no flow control. Use an adapter with compatible logic
   levels; never connect RS-232 voltage levels.
2. Power on the Kindle and capture the serial output.
3. At `Hit any key to stop autoboot`, send a single space promptly. Do not
   flood the prompt.
4. At `uboot >`, type `bist` and press Enter. You should see the `bist >`
   prompt.

The BIST `mmc` command syntax on this stock U-Boot is unusual:

```text
mmc read  <dev> <ram_addr> <byte_offset> <blocks>
mmc write <dev> <ram_addr> <byte_offset> <blocks>
```

- `<ram_addr>` uses a `0x` prefix (for example `0x74000000`).
- `<byte_offset>` and `<blocks>` are bare hexadecimal numbers (no `0x`).
- `<byte_offset>` is a physical byte offset, not a block number.
- `<blocks>` counts 512-byte blocks.

## 3. Back up the stock kernel (do not skip)

At the `bist >` prompt, copy the stock kernel region to RAM and store it in the
unused eMMC gap at byte `0x900000`:

```text
mmc read 0 0x74000000 41000 2800
mmc write 0 0x74000000 900000 2800
```

This reads 10,240 blocks (`0x2800`) = 5 MiB starting at physical byte
`0x41000` (the stock kernel region) into RAM at `0x74000000`, then writes that
exact region to byte `0x900000` in the free gap.

The stock 5.3.2.1 gap `0x900000..0xE00000` is zero-filled and unused. Verify
that on your unit before relying on it. If you can also extract the region to
a host (for example from a rooted stock shell or by dumping RAM after
`mmc read`), keep an off-device copy as well. For reference, the stock
5.3.2.1 region backup checksum is:

```text
71428a7ee0635021d50a1e821fef4b4c  stock-kernel-5.3.2.1-region.img
```

(Wait for both `mmc` commands to report success before continuing.)

## 4. Upload and install the mainline kernel

At the `bist >` prompt, start a YMODEM upload into RAM at `0x74000000`:

```text
loady 0x74000000
```

U-Boot prints a YMODEM `C` prompt. Send `mainline-whitney.uImage` from the host
using any YMODEM sender on the same serial port at 115200 baud. A small helper
is included in this repository (requires Python 3 and `pyserial`):

```sh
python3 tools/bist_ymodem.py /dev/ttyUSB0 mainline-whitney.uImage
```

The transfer takes several minutes at 115200 baud. Keep the cable and power
connected. When finished, U-Boot reports the received size; it must match
`stat -c%s mainline-whitney.uImage` exactly.

Optionally verify the loaded image header in BIST:

```text
iminfo 0x74000000
```

It should show `Linux-7.3.9-whitney` and the expected data size.

Now write the loaded image to the stock kernel slot at physical byte
`0x41000`, using the hex block count calculated above. For the tested image
the count is `41C9`:

```text
mmc write 0 0x74000000 41000 <BLOCKS_HEX>
```

For example:

```text
mmc write 0 0x74000000 41000 41C9
```

Wait for the write to report success. **Do not remove power during the write.**
Once it completes, power-cycle the Kindle (or use `reset` if supported).

## 5. First boot

No keypress is needed on subsequent boots. Stock U-Boot runs its existing
`bootm 0x41000`, and the mainline kernel boots from the image you wrote.
Expected milestones on the serial console:

```text
mxc_epdc_fb 41010000.epdc: ...
init: minimal Kindle userspace starting
init: wlan0 DHCP lease acquired
init: starting on-device dashboard
```

You should get a BusyBox shell prompt (`#`) on the serial console. In the
background, `init` runs `/usr/bin/kindle_dash`, which fetches stats over HTTP
from the OpenWrt gateway and switch, renders the 600x800 dashboard, writes it
to `/dev/fb0`, and issues `MXCFB_SEND_UPDATE`. The dashboard alternates pages
every 10 seconds. The touchscreen works (zForce events on `/dev/input/event0`),
but there is no graphical application UI in this minimal userspace.

If the panel stays blank and the serial log does not show `starting on-device
dashboard`, check that the Kindle joined WiFi, that the router CGI endpoints
respond, and that `ROUTER_HOST`/`SWITCH_HOST` were compiled with the correct
addresses. Changing the SSID, passphrase, or router addresses requires
rebuilding and reinstalling the image.

## 6. Restore the stock kernel

To return to stock firmware, enter the BIST shell as in section 2 and copy the
on-device backup back to the stock kernel slot:

```text
mmc read 0 0x74000000 900000 2800
mmc write 0 0x74000000 41000 2800
```

Power-cycle normally. The original stock kernel boots and the stock UI and
rootfs are unchanged. The mainline image's tail (bytes beyond the original
5 MiB stock kernel region, inside the previously unused gap) is harmless; the
stock kernel is 5 MiB or less and reads only its own image length.

## Troubleshooting

- **U-Boot still boots the stock kernel after flashing** — the image was not
  written at the right offset or the write did not finish. Enter BIST, redo
  the YMODEM upload, verify `iminfo 0x74000000`, and repeat
  `mmc write 0 0x74000000 41000 <BLOCKS_HEX>`. Confirm `bootcmd` is still the
  stock `bootm 0x41000`.
- **`mmc write` writes the wrong area** — double-check the BIST semantics:
  `41000` and `900000` are physical byte offsets in hex, not block numbers;
  block counts are also hex.
- **Image is too large** — the image must stay below `0x8BF000` bytes to avoid
  the backup at `0x900000`. Trim initramfs binaries or kernel features.
- **Mainline kernel boots but no dashboard update** — verify the serial log
  shows `wlan0 DHCP lease acquired` and `starting on-device dashboard`. Check:
  - SSID is 2.4 GHz WPA2-PSK and the credentials embedded at build time are
    correct;
  - `curl http://<router>/cgi-bin/kindle-stats` responds with `END` on both
    routers;
  - `ROUTER_HOST` and `SWITCH_HOST` match those router addresses;
  - host ISOLATION/AP client isolation or routing is not blocking Kindle HTTP
    requests to the router LAN addresses.
- **Need emergency recovery** — U-Boot and BIST remain available because this
  procedure never touches the bootloader, U-Boot environment, or partitions.
  Run the restore commands in section 6.
