# Kindle D01200 (Whitney) mainline Linux 7.3.9 port

<p align="center">
  <img src="docs/images/kindle_dashboard_page2_switch_2026-12-19_1722.png" alt="Kindle e-ink dashboard — switch page" width="360">
</p>

Mainline Linux bring-up for the Amazon Kindle Touch (D01200, board `Whitney`,
Freescale i.MX50): e-ink display (EPDC + TPS65185), zForce touchscreen, AR6003
SDIO WiFi, and a small self-contained initramfs userspace with an on-device
e-ink dashboard. The Kindle fetches live statistics directly from OpenWrt
routers over HTTP and renders the dashboard locally — no host dashboard
service is required at runtime.

The kernel tree is based on Linux 7.3.9. The port consists of a patch series
and overlay files under `kernel/`, a minimal static userspace under `userspace/`,
a small router-side CGI endpoint under `router/`, and a legacy host dashboard
script under `dashboard/`.

For step-by-step instructions to install on a stock Kindle Touch D01200, see
[`docs/INSTALL.md`](docs/INSTALL.md).

## What works

- **UART console**: `ttymxc0` at 115200.
- **eMMC**: `eSDHC3` 8-bit eMMC (`mmcblk2`, stock rootfs p1 read-only).
- **PMIC**: MC13892 over CSPI with regulators and RTC.
- **E-ink display**: EPDC framebuffer driver (`mxc_epdc_whitney.c`), full panel
  waveform loaded via `request_firmware` with temperature-range selection,
  600x800 inverted grayscale framebuffer, stock MXCFB ABI.
  - TPS65185 ("Papyrus") at alternate I2C address `0x48` on hardware I2C2.
  - Panel VCOM is set to 2.22 V (from the panel data stored in panel SPI flash).
  - Vendor `SSI_RXC` (`GPIO6_5`) enables the EPD PMIC supply (with 30 ms delay).
  - TPS65185 `ENABLE` register uses full rail sequence `0xbf` / `0x7f`.
  - EPDC AXI/PIX clocks configured through CCM registers; CCGR6 gates are
    re-enabled on every power-up because the generic i.MX5 clock driver clears
    the EPDC PIX gate as an unused display gate during late init.
  - Full-screen software rotation/inversion update path (no PxP dependency).
  - The 25 °C-only 48 KB built-in fallback waveform works but leaves visible
    ghosting; use the full panel `.wrf` waveform for clean refreshes.
- **Touchscreen**: zForce on I2C3 @ `0x50`, with a legacy protocol path added
  to `zforce_ts.c` (raw commands, version command `0x0a`, legacy touch payload
  layout). Verified press/move/release events.
- **WiFi**: AR6003 SDIO (`ath6kl`), old WEXT cfg80211 compatibility enabled so
  legacy `wext` supplicants work; ath6kl skips a duplicate same-SSID connect
  while `CONNECT_PEND` is set (old WEXT issues SIOCSIWESSID and SIOCSIWAP
  back-to-back).
- **On-device dashboard**: static `/init` + static BusyBox + static
  `wpa_supplicant 2.10` (wext + internal crypto), no dependency on the stock
  rootfs. It mounts pseudo-filesystems, starts WiFi with `udhcpc`, and launches
  `/usr/bin/kindle_dash`. That binary fetches `/cgi-bin/kindle-stats` from the
  OpenWrt gateway and switch over HTTP, computes traffic rates and sparkline
  history, renders a two-page 600x800 grayscale dashboard in software with an
  embedded DejaVu glyph atlas, converts it to the `GRAYSCALE_8BIT_INVERTED`
  framebuffer polarity, writes `/dev/fb0`, and triggers `MXCFB_SEND_UPDATE`.
  A BusyBox shell is provided on the serial console.
- **Normal eMMC boot**: the final uImage is written to the kernel slot used by
  U-Boot's existing `bootcmd=bootm 0x41000`; a normal power cycle boots directly
  into the port.

## Repository layout

```
kernel/          Modified/new Linux 7.3.9 source files (overlay)
patches/         0001-kindle-d01200-mainline-port.patch (apply to Linux 7.3.9)
userspace/       Minimal static init, on-device dashboard renderer, configs,
                 and initramfs build script
router/          Read-only OpenWrt CGI stats endpoint (kindle_stats.cgi)
dashboard/       Legacy host-side dashboard frame renderer (optional/not needed)
tools/           Serial-console YMODEM upload helper for U-Boot loady
docs/            Stock Kindle installation guide
config/          Sanitized kernel configuration for the port
COPYING          GPL-2.0 license text
```

## Kernel changes (`patches/0001-kindle-d01200-mainline-port.patch`)

Apply to a pristine Linux 7.3.9 tree:

```sh
tar xJf linux-7.3.9.tar.xz
cd linux-7.3.9
git apply /path/to/patches/0001-kindle-d01200-mainline-port.patch
```

Files touched:

- `arch/arm/boot/dts/nxp/imx/imx50-amazon-whitney.dts` (new)
- `arch/arm/boot/dts/nxp/imx/Makefile`
- `drivers/video/fbdev/mxc_epdc_whitney.c` (new)
- `drivers/video/fbdev/epdc_regs.h` (new)
- `drivers/video/fbdev/Kconfig`, `drivers/video/fbdev/Makefile`
- `include/uapi/linux/mxcfb.h` (new)
- `drivers/regulator/tps65185.c`
- `drivers/i2c/busses/i2c-imx.c`
- `drivers/input/touchscreen/zforce_ts.c`
- `drivers/net/wireless/ath/ath6kl/cfg80211.c`

### Firmware inputs

The kernel config uses `CONFIG_EXTRA_FIRMWARE` for:

- `ath6k/AR6003/hw2.1.1/{bdata.SD31.bin,fw-2.bin,fw-3.bin}` from the kernel
  `linux-firmware` collection.
- `builtin_wrf.bin`, the panel's full waveform/proxy file copied from the stock
  user partition (`/var/local/eink/panel/*.wrf` on the Kindle Touch; 1,172,655
  bytes on the tested ED060SCGT1 panel, mode version 4, TRT 14 temperature
  ranges). It can also be dumped from the panel SPI flash starting at offset
  `0x886`. The driver selects the temperature range for 25 °C (`temp_idx=8`).
  The 48,786-byte built-in 25 °C fallback (`builtin_waveform.h`) also works but
  causes noticeable ghosting on page changes, so prefer the full `.wrf` file.
- A small firmware directory is referenced by `CONFIG_EXTRA_FIRMWARE_DIR` in
  `config/whitney.config`; update the placeholder path for your build tree.
- `CONFIG_INITRAMFS_SOURCE` points to the generated minimal userspace rootfs;
  update that placeholder path as well.

## Minimal userspace

`userspace/init.c` is compiled as a static ARM executable and runs as `/init`.
It mounts devtmpfs/proc/sysfs, brings up WiFi with `udhcpc`, spawns a debug
shell on the serial console, and respawns `/usr/bin/kindle_dash`.

`userspace/kindle_dash.c` is compiled as a static ARM binary. It fetches stats
directly from the OpenWrt gateway and switch over HTTP, parses the key/value
payload, computes per-interface rates and sparkline history, draws the
600x800 dashboard on an in-memory canvas using an embedded DejaVu glyph atlas,
and pushes the frame to `/dev/fb0` through the mainline EPDC driver's
`MXCFB_SEND_UPDATE` ioctl. The Kindle's own `wlan0` MAC is read from sysfs to
match its DHCP lease, and the clock is derived from the gateway's Unix
timestamp (IST display).

`userspace/build-initramfs.sh` assembles the initramfs tree from:

- static BusyBox 1.36.1 (trimmed applets: `sh`, `ifconfig`, `route`, `udhcpc`,
  `wget`, `dd`, `nc`, `cat`, `ls`, `md5sum`, `ps`, `dmesg`, `mount`, etc.)
- static `wpa_supplicant 2.10` built with `CONFIG_DRIVER_WEXT=y`,
  `CONFIG_TLS=internal`, `CONFIG_INTERNAL_LIBTOMMATH=y`, no EAP methods
- `userspace/init.c`
- `userspace/kindle_dash.c` plus `userspace/gen_fonts.py`, which generates
  `kindle_dash_fonts.h` from DejaVu fonts using `python3` + Pillow
- `etc/wpa_supplicant.conf` (copy and fill from
  `etc/wpa_supplicant.conf.example`; do not commit real credentials)
- `etc/udhcpc.script`

Configure the router addresses at build time:

```sh
ROUTER_HOST=192.0.2.1 SWITCH_HOST=192.0.2.2 \
BUSYBOX_BIN=/path/to/static/busybox \
WPA_SUPPLICANT_BIN=/path/to/static/wpa_supplicant \
./userspace/build-initramfs.sh
```

`ROUTER_HOST` and `SWITCH_HOST` are compile-time constants embedded in
`kindle_dash`; use your OpenWrt gateway and switch addresses. Then add device
nodes (`dev/console` 5:1, `dev/null` 1:3) if required by your initramfs
packaging flow and point `CONFIG_INITRAMFS_SOURCE` at the resulting rootfs
directory (or pack it into a cpio archive and point the config at that file).

## Router stats endpoint

Copy `router/kindle_stats.cgi` to `/www/cgi-bin/kindle-stats` on both OpenWrt
routers and make it executable:

```sh
scp router/kindle_stats.cgi root@192.0.2.1:/www/cgi-bin/kindle-stats
scp router/kindle_stats.cgi root@192.0.2.2:/www/cgi-bin/kindle-stats
ssh root@192.0.2.1 'chmod 755 /www/cgi-bin/kindle-stats'
ssh root@192.0.2.2 'chmod 755 /www/cgi-bin/kindle-stats'
```

It is a read-only shell CGI script served by the existing uhttpd on port 80;
it reports system/uptime/memory/temp, netdev counters, interface details,
mwan3 status/policy, DHCP leases, WiFi station counts/SSID/channel, and port
link state/speed. The Kindle requests:

- `http://<ROUTER_HOST>/cgi-bin/kindle-stats` (gateway page)
- `http://<SWITCH_HOST>/cgi-bin/kindle-stats` (switch page)

No authentication is added to the CGI endpoint; keep it on a trusted LAN.

## Legacy host dashboard

`dashboard/openwrt_dashboard.py` is the original host-side renderer that
grabbed router data over SSH and served `frame.raw` images. It is kept for
reference/fallback only; the current userspace boots `/usr/bin/kindle_dash`
directly and does not contact a host HTTP server. Configuration (if used) is
via environment variables:

- `OPENWRT_HOST`, `OPENWRT_PASS`
- `OPENWRT_SWITCH_HOST`, `OPENWRT_SWITCH_PASS`
- `DASHBOARD_WWW_DIR`
- `KINDLE_MAC`
- `MWAN_INTERFACES`, `MWAN_EXCLUDE`

## Build and deploy outline

1. Apply the kernel patch, set the kernel config from `config/whitney.config`,
   and adjust `CONFIG_EXTRA_FIRMWARE_DIR` / `CONFIG_INITRAMFS_SOURCE`.
2. Build `zImage` and `imx50-amazon-whitney.dtb`; concatenate zImage + DTB and
   wrap with `mkimage -A arm -O linux -T kernel -C none -a 0x70008000 -e
   0x70008000` to produce the uImage.
3. Back up the stock kernel region from your device before writing anything.
4. Write the new uImage to the kernel slot (`0x41000` on this device) or keep it
   in a test location and boot via U-Boot.

See [`docs/INSTALL.md`](docs/INSTALL.md) for the complete stock-Kindle
installation, backup, restore, and troubleshooting commands.

## License

Kernel changes and userspace files are GPL-2.0 (see `COPYING`). Portions of the
EPDC, UAPI, and board support definitions derive from Freescale/Amazon vendor
GPL/LGPL source releases and retain their original copyright and license
notices (for example `mxcfb.h` is LGPL-2.1-or-later per its header).
