// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal mainline userspace for Kindle D01200 (Whitney).
 * Embedded in initramfs. Mounts pseudo filesystems, starts WPA2 via
 * static wpa_supplicant, runs udhcpc, pulls a raw 600x800 grayscale frame
 * from the host dashboard server, and updates /dev/fb0 through the mainline
 * EPDC framebuffer driver's MXCFB_SEND_UPDATE ioctl. Spawns a shell on the
 * serial console for debugging.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <linux/ioctl.h>

#define FRAME_W 600
#define FRAME_H 800
#define FRAME_BYTES (FRAME_W * FRAME_H)
#ifndef FRAME_URL
#define FRAME_URL "http://192.0.2.10:18080/frame.raw"
#endif

struct mxcfb_rect {
	uint32_t top;
	uint32_t left;
	uint32_t width;
	uint32_t height;
};

struct mxcfb_alt_buffer_data {
	uint32_t phys_addr;
	uint32_t width;
	uint32_t height;
	struct mxcfb_rect alt_update_region;
};

struct mxcfb_update_data {
	struct mxcfb_rect update_region;
	uint32_t waveform_mode;
	uint32_t update_mode;
	uint32_t update_marker;
	uint32_t hist_bw_waveform_mode;
	uint32_t hist_gray_waveform_mode;
	int32_t temp;
	uint32_t flags;
	struct mxcfb_alt_buffer_data alt_buffer_data;
};

#define MXCFB_SEND_UPDATE _IOW('F', 0x2E, struct mxcfb_update_data)
#define WAVEFORM_MODE_AUTO 257
#define TEMP_USE_PAPYRUS 0x1001

static int console_fd = -1;

static void logmsg(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0) {
		if (console_fd >= 0)
			(void)write(console_fd, buf, n < (int)sizeof(buf) ? n : (int)sizeof(buf));
		(void)write(2, buf, n < (int)sizeof(buf) ? n : (int)sizeof(buf));
	}
}

static void msleep(unsigned int ms)
{
	struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
	nanosleep(&ts, NULL);
}

static void reap_zombies(void)
{
	while (waitpid(-1, NULL, WNOHANG) > 0)
		;
}

static int run_cmd(char *const argv[], int quiet)
{
	pid_t p;
	int st;

	p = fork();
	if (p < 0)
		return -1;
	if (p == 0) {
		if (quiet) {
			int fd = open("/dev/null", O_RDWR);
			if (fd >= 0) {
				dup2(fd, 0);
				dup2(fd, 1);
				dup2(fd, 2);
				if (fd > 2)
					close(fd);
			}
		}
		execv(argv[0], argv);
		_exit(127);
	}
	if (waitpid(p, &st, 0) < 0)
		return -1;
	if (WIFEXITED(st))
		return WEXITSTATUS(st);
	return -1;
}

static int wait_for_path(const char *path, int timeout_ms)
{
	for (int i = 0; i < timeout_ms / 50; i++) {
		struct stat st;
		if (!stat(path, &st))
			return 1;
		msleep(50);
	}
	return 0;
}

static void setup_fs(void)
{
	mkdir("/dev", 0755);
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mkdir("/tmp", 0777);
	chmod("/tmp", 0777);
	mkdir("/tmp/wpa_ctrl", 0750);
}

static void start_wifi(void)
{
	char *ifup[] = { "/bin/busybox", "ifconfig", "wlan0", "up", NULL };
	char *wpa[] = { "/usr/bin/wpa_supplicant", "-B", "-Dwext",
			"-iwlan0", "-c/etc/wpa_supplicant.conf",
			"-P/tmp/wpa.pid", "-f/tmp/wpa.log", NULL };
	char *dhcp[] = { "/sbin/udhcpc", "-i", "wlan0", "-q", "-n",
			 "-t", "6", "-T", "2", "-s", "/etc/udhcpc.script", NULL };

	if (!wait_for_path("/sys/class/net/wlan0", 6000)) {
		logmsg("init: wlan0 did not appear\n");
		return;
	}
	run_cmd(ifup, 1);
	run_cmd(wpa, 1);
	for (int i = 0; i < 15; i++) {
		msleep(1500);
		if (run_cmd(dhcp, 1) == 0) {
			logmsg("init: wlan0 DHCP lease acquired\n");
			return;
		}
	}
	logmsg("init: WiFi/DHCP did not complete\n");
}

static int fb_fd = -1;
static unsigned char *fb_map;
static struct fb_var_screeninfo fb_var;
static struct fb_fix_screeninfo fb_fix;
static unsigned int update_marker;

static int fb_open(void)
{
	if (!wait_for_path("/dev/fb0", 8000)) {
		logmsg("init: /dev/fb0 did not appear\n");
		return -1;
	}
	fb_fd = open("/dev/fb0", O_RDWR);
	if (fb_fd < 0) {
		logmsg("init: open /dev/fb0 failed: %s\n", strerror(errno));
		return -1;
	}
	if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &fb_var) ||
	    ioctl(fb_fd, FBIOGET_FSCREENINFO, &fb_fix)) {
		logmsg("init: fb ioctl failed: %s\n", strerror(errno));
		return -1;
	}
	fb_map = mmap(NULL, fb_fix.smem_len, PROT_READ | PROT_WRITE,
		      MAP_SHARED, fb_fd, 0);
	if (fb_map == MAP_FAILED) {
		logmsg("init: fb mmap failed: %s\n", strerror(errno));
		return -1;
	}
	logmsg("init: fb0 %ux%u stride %u\n", fb_var.xres, fb_var.yres,
	       fb_fix.line_length);
	return 0;
}

static int fb_show(const unsigned char *raw)
{
	struct mxcfb_update_data upd;

	if (!fb_map)
		return -1;
	for (unsigned int y = 0; y < fb_var.yres; y++) {
		const unsigned char *src = raw + (size_t)y * fb_var.xres;
		unsigned char *dst = fb_map + (size_t)y * fb_fix.line_length;
		unsigned int x;

		/*
		 * Dashboard raw frames use standard grayscale (0 = black,
		 * 255 = white), while the EPDC framebuffer is configured as
		 * GRAYSCALE_8BIT_INVERTED (0 = white, 255 = black).
		 */
		for (x = 0; x < fb_var.xres; x++)
			dst[x] = 0xff - src[x];
		if (fb_fix.line_length > fb_var.xres)
			memset(dst + fb_var.xres, 0xff,
			       fb_fix.line_length - fb_var.xres);
	}
	memset(&upd, 0, sizeof(upd));
	upd.update_region.left = 0;
	upd.update_region.top = 0;
	upd.update_region.width = fb_var.xres;
	upd.update_region.height = fb_var.yres;
	upd.waveform_mode = WAVEFORM_MODE_AUTO;
	upd.update_mode = 0;
	upd.update_marker = ++update_marker;
	upd.temp = TEMP_USE_PAPYRUS;
	upd.flags = 0;
	if (ioctl(fb_fd, MXCFB_SEND_UPDATE, &upd) < 0) {
		logmsg("init: MXCFB_SEND_UPDATE failed: %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

static void spawn_shell(void)
{
	pid_t p = fork();
	char *argv[] = { "sh", NULL };
	char *envp[] = {
		"HOME=/",
		"PATH=/sbin:/usr/sbin:/bin:/usr/bin",
		"TERM=linux",
		NULL
	};

	if (p != 0)
		return;
	setsid();
	int fd = open("/dev/console", O_RDWR);
	if (fd >= 0) {
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
		if (fd > 2)
			close(fd);
	}
	execve("/bin/sh", argv, envp);
	_exit(127);
}

int main(void)
{
	static unsigned char frame[FRAME_BYTES];
	static unsigned char shown[FRAME_BYTES];
	int have_shown = 0;
	char *wget_argv[] = { "/bin/busybox", "wget", "-q", "-O",
			      "/tmp/frame.raw", FRAME_URL, NULL };

	console_fd = open("/dev/console", O_RDWR);
	if (console_fd >= 0) {
		dup2(console_fd, 0);
		dup2(console_fd, 1);
		dup2(console_fd, 2);
	}
	setenv("HOME", "/", 1);
	setenv("PATH", "/sbin:/usr/sbin:/bin:/usr/bin", 1);
	setenv("TERM", "linux", 1);

	logmsg("init: minimal Kindle userspace starting\n");
	setup_fs();
	fb_open();
	start_wifi();
	spawn_shell();
	logmsg("init: dashboard loop started\n");

	for (;;) {
		int fd;
		ssize_t n;
		int ret;

		reap_zombies();
		if (run_cmd(wget_argv, 1) == 0) {
			fd = open("/tmp/frame.raw", O_RDONLY);
			if (fd >= 0) {
				n = read(fd, frame, sizeof(frame));
				close(fd);
				if (n == FRAME_BYTES &&
				    (!have_shown ||
				     memcmp(frame, shown, FRAME_BYTES))) {
					ret = fb_show(frame);
					if (ret == 0) {
						memcpy(shown, frame, FRAME_BYTES);
						have_shown = 1;
					}
				}
			}
		}
		msleep(2000);
	}
	return 0;
}
