// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal mainline userspace for Kindle D01200 (Whitney).
 * Embedded in initramfs. Mounts pseudo filesystems, starts WPA2 via
 * static wpa_supplicant, runs udhcpc, spawns the on-device dashboard
 * renderer (/usr/bin/kindle_dash) and a debug shell on the serial console.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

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

static void run_dash_forever(void)
{
	char *argv[] = { "/usr/bin/kindle_dash", NULL };
	char *envp[] = { "HOME=/", "PATH=/sbin:/usr/sbin:/bin:/usr/bin", NULL };

	for (;;) {
		pid_t p = fork();
		int st = 0;
		if (p == 0) {
			execve(argv[0], argv, envp);
			_exit(127);
		}
		if (p < 0) {
			logmsg("init: fork dashboard failed: %s\n", strerror(errno));
			msleep(2000);
			continue;
		}
		if (waitpid(p, &st, 0) < 0)
			msleep(1000);
		logmsg("init: kindle_dash exited (status %d), restarting\n", st);
		msleep(2000);
	}
}

int main(void)
{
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
	start_wifi();
	spawn_shell();
	logmsg("init: starting on-device dashboard\n");
	run_dash_forever();
	return 0;
}
