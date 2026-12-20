// SPDX-License-Identifier: GPL-2.0
/*
 * On-device Kindle D01200 (Whitney) dashboard.
 *
 * Fetches live stats directly from the OpenWrt gateway and switch (configured
 * at build time) over HTTP (/cgi-bin/kindle-stats), renders a 600x800 8-bit
 * grayscale dashboard in software using an embedded DejaVu glyph atlas, and
 * pushes it to /dev/fb0 through the mainline EPDC driver's MXCFB_SEND_UPDATE.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <linux/fb.h>
#include <linux/ioctl.h>

#include "kindle_dash_fonts.h"

#define SCR_W 600
#define SCR_H 800
#ifndef ROUTER_HOST
#define ROUTER_HOST "192.0.2.1"
#endif
#ifndef SWITCH_HOST
#define SWITCH_HOST "192.0.2.2"
#endif
#define STATS_PATH "/cgi-bin/kindle-stats"
#define INTERVAL_SEC 10.0
#define IST_OFFSET 19800LL

static char g_kindle_mac[24] = "";
static void load_kindle_mac(void)
{
    int fd = open("/sys/class/net/wlan0/address", O_RDONLY);
    if (fd >= 0) {
        char b[32] = "";
        ssize_t n = read(fd, b, sizeof(b) - 1);
        close(fd);
        if (n > 0) {
            b[n] = 0;
            for (int i = 0; b[i] && b[i] != '\n' && b[i] != '\r'; i++) {
                if (b[i] >= 'A' && b[i] <= 'F') b[i] += 'a' - 'A';
                g_kindle_mac[i] = b[i];
            }
        }
    }
}

enum {
    F_TITLE = 0, F_CLOCK, F_H, F_B, F_BB, F_N, F_S, F_M, F_MB, F_SMALLB
};

static uint8_t canvas[SCR_W * SCR_H];

/* ---- glyph/text rendering ---- */
static const uint8_t *glyph_bitmap(const Glyph *g) { return font_blob + g->off; }

static int find_glyph_index(uint32_t cp)
{
    for (int i = 0; i < GLYPH_COUNT; i++)
        if (glyph_codes[i] == cp)
            return i;
    return -1;
}

static uint32_t utf8_next(const char **pp)
{
    const unsigned char *s = (const unsigned char *)*pp;
    uint32_t c = *s++;
    if (c >= 0x80) {
        if ((c & 0xE0) == 0xC0 && (s[0] & 0xC0) == 0x80) {
            c = ((c & 0x1F) << 6) | (s[0] & 0x3F); s++;
        } else if ((c & 0xF0) == 0xE0 && (s[0] & 0xC0) == 0x80 && (s[1] & 0xC0) == 0x80) {
            c = ((c & 0x0F) << 12) | ((s[0] & 0x3F) << 6) | (s[1] & 0x3F); s += 2;
        } else if ((c & 0xF8) == 0xF0 && (s[0] & 0xC0) == 0x80 &&
                   (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
            c = ((c & 0x07) << 18) | ((s[0] & 0x3F) << 12) |
                ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); s += 3;
        }
    }
    *pp = (const char *)s;
    return c;
}

static int text_width(int font, const char *s)
{
    int q8 = 0;
    while (*s) {
        uint32_t cp = utf8_next(&s);
        int gi = find_glyph_index(cp);
        if (gi >= 0)
            q8 += font_glyphs[font][gi].adv;
    }
    return (q8 + 128) >> 8;
}

static void draw_text(int x, int y, const char *s, int font, int color)
{
    int pen = x << 8;
    while (*s) {
        uint32_t cp = utf8_next(&s);
        int gi = find_glyph_index(cp);
        if (gi < 0)
            continue;
        const Glyph *g = &font_glyphs[font][gi];
        int gx = (pen >> 8) + g->xoff;
        int gy = y + g->yoff;
        if (g->w && g->h) {
            const uint8_t *bm = glyph_bitmap(g);
            for (int row = 0; row < g->h; row++) {
                int py = gy + row;
                if (py < 0 || py >= SCR_H) continue;
                for (int col = 0; col < g->w; col++) {
                    int px = gx + col;
                    if (px < 0 || px >= SCR_W) continue;
                    int a = bm[row * g->w + col];
                    if (!a) continue;
                    uint8_t *d = &canvas[py * SCR_W + px];
                    *d = (uint8_t)((*d * (255 - a) + color * a + 127) / 255);
                }
            }
        }
        pen += g->adv;
    }
}

static void draw_text_right(int xright, int y, const char *s, int font, int color)
{
    draw_text(xright - text_width(font, s), y, s, font, color);
}

static void fill_rect(int x0, int y0, int x1, int y1, int color)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= SCR_W) x1 = SCR_W - 1;
    if (y1 >= SCR_H) y1 = SCR_H - 1;
    for (int y = y0; y <= y1; y++)
        memset(&canvas[y * SCR_W + x0], color, x1 - x0 + 1);
}

static void outline_rect(int x0, int y0, int x1, int y1, int width, int color)
{
    for (int t = 0; t < width; t++) {
        fill_rect(x0 + t, y0 + t, x1 - t, y0 + t, color);
        fill_rect(x0 + t, y1 - t, x1 - t, y1 - t, color);
        fill_rect(x0 + t, y0 + t, x0 + t, y1 - t, color);
        fill_rect(x1 - t, y0 + t, x1 - t, y1 - t, color);
    }
}

static void put_brush(int x, int y, int width, int color)
{
    int off = width / 2;
    for (int dy = 0; dy < width; dy++)
        for (int dx = 0; dx < width; dx++) {
            int px = x - off + dx, py = y - off + dy;
            if (px >= 0 && px < SCR_W && py >= 0 && py < SCR_H)
                canvas[py * SCR_W + px] = (uint8_t)color;
        }
}

static void draw_line(int x0, int y0, int x1, int y1, int width, int color)
{
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        put_brush(x0, y0, width, color);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

/* ---- stats parsing ---- */
typedef struct { char name[32]; long long rx, tx; } NetDev;
typedef struct { char name[32]; int up; char dev[32], proto[16], v4[32]; long uptime; } Iface;
typedef struct { char name[32]; int online; } MwanIf;
typedef struct { char mac[24], ip[32], host[64]; } Lease;
typedef struct { char name[32]; int sta; } WifiIf;
typedef struct { char name[16], state[24]; int carrier, speed, has_speed; } Port;

typedef struct {
    long long ts;
    char model[96], version[64], revision[64], kernel[64];
    long long uptime;
    long load[3];
    long long mem_total, mem_avail;
    long long root_total, root_used, tmp_total, tmp_used;
    int has_temp; double temp_c;
    long ct, ct_max;
    NetDev netdev[48]; int nnet;
    Iface iface[24]; int nif;
    MwanIf mwan[16]; int nmwan;
    char pol_lb[12][32]; int npol;
    Lease leases[160]; int nlease;
    WifiIf wifi[16]; int nwifi;
    char ap_ssid[64]; int ap_ch, has_ap_ch;
    Port ports[8]; int nport;
} Stats;

static void trim_eol(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n-1] == '\n' || s[n-1] == '\r' || s[n-1] == ' ' || s[n-1] == '\t'))
        s[--n] = 0;
}

static char *rest_field(char *line, const char *prefix)
{
    size_t pl = strlen(prefix);
    if (strncmp(line, prefix, pl) != 0) return NULL;
    char *v = line + pl;
    if (*v == ' ') v++;
    trim_eol(v);
    return v;
}

static const Iface *find_iface(const Stats *st, const char *name)
{
    for (int i = 0; i < st->nif; i++)
        if (!strcmp(st->iface[i].name, name)) return &st->iface[i];
    return NULL;
}
static const NetDev *find_netdev(const Stats *st, const char *name)
{
    for (int i = 0; i < st->nnet; i++)
        if (!strcmp(st->netdev[i].name, name)) return &st->netdev[i];
    return NULL;
}
static int mwan_status(const Stats *st, const char *name)
{
    for (int i = 0; i < st->nmwan; i++)
        if (!strcmp(st->mwan[i].name, name)) return st->mwan[i].online;
    return -1;
}
static const Port *find_port(const Stats *st, const char *name)
{
    for (int i = 0; i < st->nport; i++)
        if (!strcmp(st->ports[i].name, name)) return &st->ports[i];
    return NULL;
}
static int wifi_sta(const Stats *st, const char *name, int *found)
{
    for (int i = 0; i < st->nwifi; i++)
        if (!strcmp(st->wifi[i].name, name)) { *found = 1; return st->wifi[i].sta; }
    *found = 0; return 0;
}

static void parse_stats(char *body, Stats *st)
{
    memset(st, 0, sizeof(*st));
    char *p = body;
    while (*p) {
        char *line = p;
        char *nl = strchr(p, '\n');
        if (nl) { *nl = 0; p = nl + 1; } else p += strlen(p);
        trim_eol(line);
        if (!*line) continue;
        if (!strncmp(line, "TS ", 3)) {
            st->ts = strtoll(line + 3, NULL, 10);
        } else if (!strncmp(line, "BOARD_MODEL ", 12)) {
            snprintf(st->model, sizeof(st->model), "%s", line + 12);
        } else if (!strncmp(line, "BOARD_VERSION ", 14)) {
            snprintf(st->version, sizeof(st->version), "%s", line + 14);
        } else if (!strncmp(line, "BOARD_REVISION ", 15)) {
            snprintf(st->revision, sizeof(st->revision), "%s", line + 15);
        } else if (!strncmp(line, "BOARD_KERNEL ", 13)) {
            snprintf(st->kernel, sizeof(st->kernel), "%s", line + 13);
        } else if (!strncmp(line, "SYS_UPTIME ", 11)) {
            st->uptime = strtoll(line + 11, NULL, 10);
        } else if (!strncmp(line, "SYS_LOAD ", 9)) {
            sscanf(line + 9, "%ld %ld %ld", &st->load[0], &st->load[1], &st->load[2]);
        } else if (!strncmp(line, "SYS_MEM ", 8)) {
            sscanf(line + 8, "%lld %lld", &st->mem_total, &st->mem_avail);
        } else if (!strncmp(line, "SYS_ROOT ", 9)) {
            sscanf(line + 9, "%lld %lld", &st->root_total, &st->root_used);
        } else if (!strncmp(line, "SYS_TMP ", 8)) {
            sscanf(line + 8, "%lld %lld", &st->tmp_total, &st->tmp_used);
        } else if (!strncmp(line, "TEMP ", 5)) {
            long v = strtol(line + 5, NULL, 10);
            st->temp_c = v / 1000.0; st->has_temp = 1;
        } else if (!strncmp(line, "CONN ", 5)) {
            sscanf(line + 5, "%ld %ld", &st->ct, &st->ct_max);
        } else if (!strncmp(line, "NETDEV ", 7) && st->nnet < 48) {
            NetDev *n = &st->netdev[st->nnet];
            if (sscanf(line + 7, "%31s %lld %lld", n->name, &n->rx, &n->tx) == 3)
                st->nnet++;
        } else if (!strncmp(line, "IFACE ", 6) && st->nif < 24) {
            Iface *e = &st->iface[st->nif];
            memset(e, 0, sizeof(*e));
            char dev[32], proto[16], v4[32];
            if (sscanf(line + 6, "%31s %d %31s %15s %31s %ld",
                       e->name, &e->up, dev, proto, v4, &e->uptime) == 6) {
                if (strcmp(dev, "-")) snprintf(e->dev, sizeof(e->dev), "%s", dev);
                if (strcmp(proto, "-")) snprintf(e->proto, sizeof(e->proto), "%s", proto);
                if (strcmp(v4, "-")) snprintf(e->v4, sizeof(e->v4), "%s", v4);
                st->nif++;
            }
        } else if (!strncmp(line, "MWAN ", 5) && st->nmwan < 16) {
            MwanIf *m = &st->mwan[st->nmwan];
            char status[16];
            if (sscanf(line + 5, "%31s %15s", m->name, status) == 2) {
                m->online = !strcmp(status, "online");
                st->nmwan++;
            }
        } else if (!strncmp(line, "POLICY_LB ", 10) && st->npol < 12) {
            snprintf(st->pol_lb[st->npol], sizeof(st->pol_lb[0]), "%s", line + 10);
            st->npol++;
        } else if (!strncmp(line, "LEASE ", 6) && st->nlease < 160) {
            Lease *l = &st->leases[st->nlease];
            if (sscanf(line + 6, "%23s %31s %63s", l->mac, l->ip, l->host) == 3)
                st->nlease++;
        } else if (!strncmp(line, "WIFI ", 5) && st->nwifi < 16) {
            WifiIf *w = &st->wifi[st->nwifi];
            if (sscanf(line + 5, "%31s %d", w->name, &w->sta) == 2)
                st->nwifi++;
        } else if (!strncmp(line, "AP_SSID", 7)) {
            char *v = rest_field(line, "AP_SSID");
            if (v) snprintf(st->ap_ssid, sizeof(st->ap_ssid), "%s", v);
        } else if (!strncmp(line, "AP_CH ", 6)) {
            st->ap_ch = (int)strtol(line + 6, NULL, 10); st->has_ap_ch = 1;
        } else if (!strncmp(line, "PORT ", 5) && st->nport < 8) {
            Port *pt = &st->ports[st->nport];
            char state[24], carrier[8], speed[16];
            memset(pt, 0, sizeof(*pt));
            if (sscanf(line + 5, "%15s %23s %7s %15s", pt->name, state, carrier, speed) == 4) {
                snprintf(pt->state, sizeof(pt->state), "%s", state);
                pt->carrier = (carrier[0] == '1');
                char *endp = NULL;
                long v = strtol(speed, &endp, 10);
                if (endp && endp != speed) { pt->speed = (int)v; pt->has_speed = 1; }
                st->nport++;
            }
        }
    }
}

/* ---- minimal HTTP/1.0 client ---- */
static int fetch_stats(const char *host, Stats *st, char *errbuf, size_t errlen)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { snprintf(errbuf, errlen, "socket: %s", strerror(errno)); return -1; }
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port = htons(80);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        snprintf(errbuf, errlen, "bad host %s", host); close(fd); return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        snprintf(errbuf, errlen, "connect: %s", strerror(errno)); close(fd); return -1;
    }
    char req[256];
    int rl = snprintf(req, sizeof(req),
                      "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n",
                      STATS_PATH, host);
    if (write(fd, req, rl) != rl) {
        snprintf(errbuf, errlen, "write: %s", strerror(errno)); close(fd); return -1;
    }
    static char buf[262144];
    size_t len = 0;
    for (;;) {
        if (len >= sizeof(buf) - 1) break;
        ssize_t n = read(fd, buf + len, sizeof(buf) - 1 - len);
        if (n < 0) {
            if (errno == EINTR) continue;
            snprintf(errbuf, errlen, "read: %s", strerror(errno));
            close(fd); return -1;
        }
        if (n == 0) break;
        len += n;
    }
    close(fd);
    buf[len] = 0;
    char *body = strstr(buf, "\r\n\r\n");
    if (!body) { snprintf(errbuf, errlen, "bad HTTP response"); return -1; }
    body += 4;
    int status = 0;
    if (sscanf(buf, "HTTP/%*s %d", &status) == 1 && status != 200) {
        snprintf(errbuf, errlen, "HTTP %d", status); return -1;
    }
    if (!strstr(body, "END")) {
        snprintf(errbuf, errlen, "incomplete stats"); return -1;
    }
    parse_stats(body, st);
    if (!st->ts || !st->model[0]) { snprintf(errbuf, errlen, "empty stats"); return -1; }
    return 0;
}

/* ---- formatting helpers ---- */
static void fmt_uptime(long long sec, char *out, size_t n)
{
    long long d = sec / 86400; sec %= 86400;
    int h = (int)(sec / 3600); sec %= 3600;
    int m = (int)(sec / 60);
    if (d) snprintf(out, n, "%lldd %02d:%02d", d, h, m);
    else snprintf(out, n, "%02d:%02d:%02d", h, m, (int)sec);
}
static void human_rate(double v, char *out, size_t n)
{
    if (v >= 1e9) snprintf(out, n, "%.2fG", v / 1e9);
    else if (v >= 1e6) snprintf(out, n, "%.2fM", v / 1e6);
    else if (v >= 1e3) snprintf(out, n, "%.0fK", v / 1e3);
    else snprintf(out, n, "%.0fB", v);
}
static void fmt_bits(double bps, char *out, size_t n)
{
    double bits = bps * 8;
    if (bits >= 1e6) snprintf(out, n, "%.2f Mbps", bits / 1e6);
    else if (bits >= 1e3) snprintf(out, n, "%.0f Kbps", bits / 1e3);
    else snprintf(out, n, "%.0f bps", bits);
}
static void fmt_speed(int speed, int has_speed, char *out, size_t n)
{
    if (!has_speed || speed < 0) { snprintf(out, n, "\xe2\x80\x94"); return; }
    if (speed >= 1000) snprintf(out, n, "%gG", speed / 1000.0);
    else snprintf(out, n, "%dM", speed);
}

static double mono_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

typedef struct {
    NetDev prev[48]; int nprev;
    long long prev_t;
    int have_prev;
    struct { long long t; double rx, tx; } hist[24]; int nhist;
} PageState;

static void rates_for(const Stats *st, const PageState *ps, const char *name,
                      double *rx, double *tx)
{
    *rx = *tx = 0;
    if (!ps->have_prev || st->ts <= ps->prev_t) return;
    double dt = (double)(st->ts - ps->prev_t);
    if (dt <= 0.2) return;
    const NetDev *cur = find_netdev(st, name);
    if (!cur) return;
    for (int i = 0; i < ps->nprev; i++) {
        if (!strcmp(ps->prev[i].name, name)) {
            double dr = (double)(cur->rx - ps->prev[i].rx);
            double dt2 = (double)(cur->tx - ps->prev[i].tx);
            if (dr < 0) dr = 0;
            if (dt2 < 0) dt2 = 0;
            *rx = dr / dt; *tx = dt2 / dt;
            return;
        }
    }
}

static void state_save(PageState *ps, const Stats *st, double agg_rx, double agg_tx)
{
    ps->nprev = st->nnet;
    for (int i = 0; i < st->nnet && i < 48; i++) ps->prev[i] = st->netdev[i];
    ps->prev_t = st->ts; ps->have_prev = 1;
    if (ps->nhist >= 24) {
        memmove(&ps->hist[0], &ps->hist[1], sizeof(ps->hist[0]) * 23);
        ps->nhist = 23;
    }
    ps->hist[ps->nhist].t = st->ts;
    ps->hist[ps->nhist].rx = agg_rx;
    ps->hist[ps->nhist].tx = agg_tx;
    ps->nhist++;
}

/* ---- drawing ---- */
typedef struct { int hh, mm, ss, wday, mday, mon; } NowTime;

static NowTime make_now(long long epoch)
{
    time_t t = (time_t)(epoch + IST_OFFSET);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    NowTime n = { tmv.tm_hour, tmv.tm_min, tmv.tm_sec, tmv.tm_wday, tmv.tm_mday, tmv.tm_mon };
    return n;
}

static void draw_header(const NowTime *now, const char *title, const char *host, const Stats *d)
{
    static const char *wdays[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
    static const char *months[] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
    draw_text(22, 12, title, F_TITLE, 0);
    char clock[16], ds[32];
    snprintf(clock, sizeof(clock), "%02d:%02d", now->hh, now->mm);
    snprintf(ds, sizeof(ds), "%s %02d %s", wdays[now->wday], now->mday, months[now->mon]);
    draw_text_right(578, 12, clock, F_CLOCK, 0);
    draw_text_right(578, 48, ds, F_S, 60);
    char line[256];
    snprintf(line, sizeof(line), "%s  \xc2\xb7  %s", host, d ? d->model : "");
    draw_text(22, 52, line, F_B, 0);
    char rev[19] = "";
    if (d) snprintf(rev, sizeof(rev), "%.18s", d->revision);
    snprintf(line, sizeof(line), "OpenWrt %s %s \xc2\xb7 kernel %s",
             d ? d->version : "?", rev, d ? d->kernel : "");
    draw_text(22, 78, line, F_S, 60);
    draw_line(22, 100, 578, 100, 2, 0);
}

static void draw_system(const Stats *d)
{
    outline_rect(22, 112, 578, 286, 2, 0);
    draw_text(32, 118, "SYSTEM", F_H, 0);
    draw_text(32, 148, "UPTIME", F_SMALLB, 80);
    char tmp[64], line[256];
    fmt_uptime(d->uptime, tmp, sizeof(tmp));
    draw_text(32, 164, tmp, F_N, 0);
    draw_text(204, 148, "LOAD 1/5/15", F_SMALLB, 80);
    snprintf(line, sizeof(line), "%.2f  %.2f  %.2f",
             d->load[0] / 65536.0, d->load[1] / 65536.0, d->load[2] / 65536.0);
    draw_text(204, 166, line, F_MB, 0);
    draw_text(438, 148, "CPU TEMP", F_SMALLB, 80);
    if (d->has_temp) snprintf(line, sizeof(line), "%.1f\xc2\xb0" "C", d->temp_c);
    else snprintf(line, sizeof(line), "n/a");
    draw_text(438, 164, line, F_N, 0);

    double mt = (double)(d->mem_total ? d->mem_total : 1);
    double mav = (double)d->mem_avail;
    double mused = mt - mav;
    double mf = mused / mt; if (mf < 0) mf = 0; if (mf > 1) mf = 1;
    snprintf(line, sizeof(line), "MEMORY  %.0f / %.0f MB   %.0f%%",
             mused / 1048576.0, mt / 1048576.0, mf * 100.0);
    draw_text(32, 202, line, F_SMALLB, 60);
    outline_rect(32, 220, 568, 238, 1, 0);
    fill_rect(33, 221, 32 + (int)(534 * mf), 237, 90);
    double rt = (double)(d->root_total ? d->root_total : 1);
    double ru = (double)d->root_used;
    double rf = ru / rt; if (rf < 0) rf = 0; if (rf > 1) rf = 1;
    snprintf(line, sizeof(line), "ROOTFS  %.1f / %.1f MB   %.0f%%    TMP %.0f/%.0f MB",
             ru / 1024.0, rt / 1024.0, rf * 100.0,
             d->tmp_used / 1024.0, (double)(d->tmp_total ? d->tmp_total : 1) / 1024.0);
    draw_text(32, 244, line, F_SMALLB, 60);
    outline_rect(32, 260, 568, 272, 1, 0);
    fill_rect(33, 261, 32 + (int)(534 * rf), 271, 90);
}

static void draw_chip(int y, int online)
{
    if (online) {
        fill_rect(32, y, 74, y + 21, 0);
        int tw = text_width(F_SMALLB, "UP");
        draw_text(53 - tw / 2, y + 3, "UP", F_SMALLB, 255);
    } else {
        outline_rect(32, y, 74, y + 21, 2, 0);
        int tw = text_width(F_SMALLB, "OFF");
        draw_text(53 - tw / 2, y + 3, "OFF", F_SMALLB, 0);
    }
}

static void draw_rates(int y, double rx, double tx)
{
    char a[32], b[32], line[64];
    human_rate(rx, a, sizeof(a));
    human_rate(tx, b, sizeof(b));
    snprintf(line, sizeof(line), "\xe2\x86\x93 %sB/s", a);
    draw_text(388, y - 2, line, F_M, 0);
    snprintf(line, sizeof(line), "\xe2\x86\x91 %sB/s", b);
    draw_text(388, y + 14, line, F_M, 0);
}

static void draw_sparkline(const PageState *ps)
{
    int bx0 = 32, by0 = 678, bx1 = 568, by1 = 734;
    outline_rect(bx0, by0, bx1, by1, 1, 120);
    if (ps->nhist >= 2) {
        double mxv = 1000.0;
        for (int i = 0; i < ps->nhist; i++) {
            if (ps->hist[i].rx > mxv) mxv = ps->hist[i].rx;
            if (ps->hist[i].tx > mxv) mxv = ps->hist[i].tx;
        }
        int n = ps->nhist;
        int px[2][24], py[2][24];
        for (int idx = 0; idx < 2; idx++) {
            for (int k = 0; k < n; k++) {
                double val = idx == 0 ? ps->hist[k].rx : ps->hist[k].tx;
                px[idx][k] = bx0 + (int)((bx1 - bx0 - 4) * k / (n > 1 ? n - 1 : 1)) + 2;
                py[idx][k] = by1 - 2 - (int)((by1 - by0 - 6) * (val / mxv));
            }
        }
        int cols[2] = { 0, 90 };
        for (int idx = 0; idx < 2; idx++)
            for (int k = 1; k < n; k++)
                draw_line(px[idx][k-1], py[idx][k-1], px[idx][k], py[idx][k], 2, cols[idx]);
        char line[64], bits[32];
        long long span = ps->hist[n-1].t - ps->hist[0].t;
        snprintf(line, sizeof(line), "last %llds", span);
        draw_text(bx0 + 4, by0 + 2, line, F_S, 120);
        fmt_bits(mxv, bits, sizeof(bits));
        snprintf(line, sizeof(line), "max %s", bits);
        draw_text_right(bx1 - 4, by0 + 2, line, F_S, 120);
    }
}

static void draw_footer(int page_no, int page_total)
{
    draw_line(22, 774, 578, 774, 1, 120);
    char line[96];
    snprintf(line, sizeof(line), "Kindle WiFi Display  \xc2\xb7  page %d/%d", page_no, page_total);
    draw_text(22, 778, line, F_S, 80);
    draw_text_right(578, 778, "10s/page", F_S, 80);
}

static void draw_error(const char *label, const char *host, const char *err)
{
    char tmp[96];
    draw_text(40, 360, label, F_N, 0);
    draw_text(40, 400, host, F_B, 0);
    snprintf(tmp, sizeof(tmp), "%.70s", err ? err : "");
    draw_text(40, 430, tmp, F_S, 60);
}

static int is_mwan_online(const Stats *d, const char *name, const Iface *ifm)
{
    int st = mwan_status(d, name);
    if (st >= 0) return st;
    return ifm && ifm->up;
}

static void render_gateway(const Stats *d, const PageState *ps, const double *rates_rx,
                           const double *rates_tx, double agg_rx, double agg_tx,
                           const NowTime *now, const char *err)
{
    static const char *ORDER[6] = {"airtel","airtel2","excitel","digiworld","jio","jio4"};
    memset(canvas, 255, sizeof(canvas));
    draw_header(now, "OpenWrt Gateway", ROUTER_HOST, d);
    if (err) {
        draw_error("ROUTER ERROR", ROUTER_HOST, err);
        draw_footer(1, 2);
        return;
    }
    draw_system(d);
    outline_rect(22, 294, 578, 560, 2, 0);
    draw_text(32, 300, "UPLINKS  \xc2\xb7  mwan3", F_H, 0);
    char line[256];
    if (d->npol) {
        char pol[512] = "";
        for (int i = 0; i < d->npol; i++) {
            if (i) strncat(pol, " \xc2\xb7 ", sizeof(pol) - strlen(pol) - 1);
            strncat(pol, d->pol_lb[i], sizeof(pol) - strlen(pol) - 1);
        }
        snprintf(line, sizeof(line), "policy load_balancing: %s", pol);
    } else {
        snprintf(line, sizeof(line), "policy load_balancing: n/a");
    }
    draw_text(32, 321, line, F_S, 70);
    int y = 340;
    for (int i = 0; i < 6; i++) {
        const char *name = ORDER[i];
        const Iface *ifm = find_iface(d, name);
        int online = is_mwan_online(d, name, ifm);
        draw_chip(y, online);
        draw_text(84, y - 3, name, F_BB, 0);
        const char *dev = ifm ? ifm->dev : "";
        const char *proto = ifm ? ifm->proto : "";
        const char *v4 = ifm ? ifm->v4 : "";
        if (v4[0]) snprintf(line, sizeof(line), "%s  \xc2\xb7  %s %s", v4, dev, proto);
        else snprintf(line, sizeof(line), "%s  \xc2\xb7  %s", proto, dev);
        draw_text(84, y + 16, line, F_S, 60);
        draw_rates(y, rates_rx[i], rates_tx[i]);
        char up[32];
        fmt_uptime(ifm ? ifm->uptime : 0, up, sizeof(up));
        draw_text_right(568, y + 3, up, F_S, 60);
        y += 35;
    }
    outline_rect(22, 572, 578, 762, 2, 0);
    draw_text(32, 578, "TRAFFIC & CLIENTS", F_H, 0);
    char bs[32];
    draw_text(32, 602, "\xe2\x86\x93 DOWN", F_SMALLB, 70);
    fmt_bits(agg_rx, bs, sizeof(bs));
    draw_text(32, 618, bs, F_N, 0);
    draw_text(300, 602, "\xe2\x86\x91 UP", F_SMALLB, 70);
    fmt_bits(agg_tx, bs, sizeof(bs));
    draw_text(300, 618, bs, F_N, 0);
    int ap_sta = 0;
    for (int i = 0; i < d->nwifi; i++)
        if (strstr(d->wifi[i].name, "-ap")) ap_sta += d->wifi[i].sta;
    char kip[32] = "?";
    for (int i = 0; i < d->nlease; i++) {
        char lmac[24];
        snprintf(lmac, sizeof(lmac), "%s", d->leases[i].mac);
        for (char *q = lmac; *q; q++) if (*q >= 'A' && *q <= 'F') *q += 'a' - 'A';
        if (g_kindle_mac[0] && !strcmp(lmac, g_kindle_mac)) { snprintf(kip, sizeof(kip), "%s", d->leases[i].ip); break; }
    }
    snprintf(line, sizeof(line), "conntrack %ld/%ld  \xc2\xb7  DHCP %d  \xc2\xb7  AP stations %d  \xc2\xb7  Kindle %s",
             d->ct, d->ct_max, d->nlease, ap_sta, kip);
    draw_text(32, 658, line, F_S, 40);
    draw_sparkline(ps);
    snprintf(line, sizeof(line), "updated %02d:%02d:%02d  \xc2\xb7  source %s over HTTP",
             now->hh, now->mm, now->ss, ROUTER_HOST);
    draw_text(32, 740, line, F_S, 80);
    draw_footer(1, 2);
}

static void render_switch(const Stats *d, const PageState *rate_ps, const PageState *ps,
                          double agg_rx, double agg_tx, const NowTime *now, const char *err)
{
    static const char *SPORTS[5] = {"wan","lan1","lan2","lan3","lan4"};
    memset(canvas, 255, sizeof(canvas));
    draw_header(now, "OpenWrt Switch", SWITCH_HOST, d);
    if (err) {
        draw_error("SWITCH ERROR", SWITCH_HOST, err);
        draw_footer(2, 2);
        return;
    }
    draw_system(d);
    outline_rect(22, 294, 578, 560, 2, 0);
    draw_text(32, 300, "PORTS & WIRELESS", F_H, 0);
    char line[256], spd[32];
    const Iface *lan = find_iface(d, "lan");
    const char *lan_ip = (lan && lan->v4[0]) ? lan->v4 : SWITCH_HOST;
    int present = 0, linked = 0;
    for (int i = 0; i < 5; i++) {
        const Port *p = find_port(d, SPORTS[i]);
        if (p) { present++; if (p->carrier) linked++; }
    }
    snprintf(line, sizeof(line), "br-lan %s  \xc2\xb7  %d/%d ports linked", lan_ip, linked, present);
    draw_text(32, 321, line, F_S, 70);
    int y = 340;
    for (int i = 0; i < 5; i++) {
        const Port *p = find_port(d, SPORTS[i]);
        if (!p) continue;
        int online = p->carrier;
        fmt_speed(p->speed, p->has_speed, spd, sizeof(spd));
        draw_chip(y, online);
        draw_text(84, y - 3, p->name, F_BB, 0);
        if (online) snprintf(line, sizeof(line), "bridge port  \xc2\xb7  %s", spd);
        else snprintf(line, sizeof(line), "no carrier");
        draw_text(84, y + 16, line, F_S, 60);
        double rx, tx;
        rates_for(d, rate_ps, p->name, &rx, &tx);
        draw_rates(y, rx, tx);
        draw_text_right(568, y + 3, online ? spd : "\xe2\x80\x94", F_S, 60);
        y += 35;
    }
    const char *ap_name = "phy1-ap0";
    int found = 0;
    int sta = wifi_sta(d, "phy1-ap0", &found);
    if (!found && !find_netdev(d, "phy1-ap0")) {
        for (int i = 0; i < d->nwifi; i++) {
            if (strstr(d->wifi[i].name, "-ap")) { ap_name = d->wifi[i].name; break; }
        }
        sta = wifi_sta(d, ap_name, &found);
    }
    int ap_online = found || find_netdev(d, ap_name) != NULL;
    if (!found) {
        int sum = 0;
        for (int i = 0; i < d->nwifi; i++)
            if (strstr(d->wifi[i].name, "-ap")) sum += d->wifi[i].sta;
        sta = sum;
    }
    char ssid[24];
    snprintf(ssid, sizeof(ssid), "%.18s", d->ap_ssid[0] ? d->ap_ssid : "AP");
    draw_chip(y, ap_online);
    draw_text(84, y - 3, ap_name, F_BB, 0);
    snprintf(line, sizeof(line), "%s  \xc2\xb7  ch %d", ssid, d->has_ap_ch ? d->ap_ch : 0);
    /* If channel unknown, show '?'. */
    if (!d->has_ap_ch) snprintf(line, sizeof(line), "%s  \xc2\xb7  ch ?", ssid);
    draw_text(84, y + 16, line, F_S, 60);
    double ap_rx, ap_tx;
    rates_for(d, rate_ps, ap_name, &ap_rx, &ap_tx);
    draw_rates(y, ap_rx, ap_tx);
    snprintf(line, sizeof(line), "%d sta", sta);
    draw_text_right(568, y + 3, line, F_S, 60);

    outline_rect(22, 572, 578, 762, 2, 0);
    draw_text(32, 578, "UPLINK TRAFFIC  \xc2\xb7  wan port", F_H, 0);
    char bs[32];
    draw_text(32, 602, "\xe2\x86\x93 DOWN", F_SMALLB, 70);
    fmt_bits(agg_rx, bs, sizeof(bs));
    draw_text(32, 618, bs, F_N, 0);
    draw_text(300, 602, "\xe2\x86\x91 UP", F_SMALLB, 70);
    fmt_bits(agg_tx, bs, sizeof(bs));
    draw_text(300, 618, bs, F_N, 0);
    int ap_sta_sum = 0;
    for (int i = 0; i < d->nwifi; i++)
        if (strstr(d->wifi[i].name, "-ap")) ap_sta_sum += d->wifi[i].sta;
    snprintf(line, sizeof(line), "conntrack %ld/%ld  \xc2\xb7  DHCP %d  \xc2\xb7  AP stations %d  \xc2\xb7  ports %d/%d",
             d->ct, d->ct_max, d->nlease, ap_sta_sum, linked, present);
    draw_text(32, 658, line, F_S, 40);
    draw_sparkline(ps);
    snprintf(line, sizeof(line), "updated %02d:%02d:%02d  \xc2\xb7  source %s over HTTP",
             now->hh, now->mm, now->ss, SWITCH_HOST);
    draw_text(32, 740, line, F_S, 80);
    draw_footer(2, 2);
}

/* ---- framebuffer output (device) ---- */
#ifndef HOST_TEST
struct mxcfb_rect { uint32_t top, left, width, height; };
struct mxcfb_alt_buffer_data {
    uint32_t phys_addr, width, height;
    struct mxcfb_rect alt_update_region;
};
struct mxcfb_update_data {
    struct mxcfb_rect update_region;
    uint32_t waveform_mode, update_mode, update_marker;
    uint32_t hist_bw_waveform_mode, hist_gray_waveform_mode;
    int32_t temp;
    uint32_t flags;
    struct mxcfb_alt_buffer_data alt_buffer_data;
};
#define MXCFB_SEND_UPDATE _IOW('F', 0x2E, struct mxcfb_update_data)
#define WAVEFORM_MODE_AUTO 257
#define TEMP_USE_PAPYRUS 0x1001

static int fb_fd = -1;
static uint8_t *fb_map;
static struct fb_var_screeninfo fb_var;
static struct fb_fix_screeninfo fb_fix;
static uint32_t update_marker;

static int fb_open(void)
{
    for (int i = 0; i < 80; i++) {
        fb_fd = open("/dev/fb0", O_RDWR);
        if (fb_fd >= 0) break;
        usleep(100000);
    }
    if (fb_fd < 0) return -1;
    if (ioctl(fb_fd, FBIOGET_VSCREENINFO, &fb_var) ||
        ioctl(fb_fd, FBIOGET_FSCREENINFO, &fb_fix)) return -1;
    fb_map = mmap(NULL, fb_fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb_fd, 0);
    if (fb_map == MAP_FAILED) { fb_map = NULL; return -1; }
    return 0;
}

static void fb_show(void)
{
    if (!fb_map) return;
    for (unsigned y = 0; y < fb_var.yres && y < SCR_H; y++) {
        const uint8_t *src = &canvas[y * SCR_W];
        uint8_t *dst = fb_map + (size_t)y * fb_fix.line_length;
        for (unsigned x = 0; x < fb_var.xres && x < SCR_W; x++)
            dst[x] = (uint8_t)(0xff - src[x]);
        if (fb_fix.line_length > fb_var.xres)
            memset(dst + fb_var.xres, 0xff, fb_fix.line_length - fb_var.xres);
    }
    struct mxcfb_update_data upd;
    memset(&upd, 0, sizeof(upd));
    upd.update_region.left = 0;
    upd.update_region.top = 0;
    upd.update_region.width = fb_var.xres;
    upd.update_region.height = fb_var.yres;
    upd.waveform_mode = WAVEFORM_MODE_AUTO;
    upd.update_mode = 0;
    upd.update_marker = ++update_marker;
    upd.temp = TEMP_USE_PAPYRUS;
    ioctl(fb_fd, MXCFB_SEND_UPDATE, &upd);
}
#endif

static int have_anchor = 0;
static long long anchor_wall;
static double anchor_mono;
static PageState pstates[2];
static Stats stats;

static void do_page(int pi, double interval)
{
    const char *host = pi == 0 ? ROUTER_HOST : SWITCH_HOST;
    double t0 = mono_now();
    char err[128] = "";
    int ok = fetch_stats(host, &stats, err, sizeof(err)) == 0;
    if (ok && pi == 0) {
        anchor_wall = stats.ts;
        anchor_mono = mono_now();
        have_anchor = 1;
    }
    long long now_epoch;
    if (have_anchor)
        now_epoch = anchor_wall + (long long)(mono_now() - anchor_mono);
    else
        now_epoch = ok ? stats.ts : 0;
    NowTime now = make_now(now_epoch);
    if (!ok) {
        if (pi == 0) render_gateway(NULL, &pstates[0], NULL, NULL, 0, 0, &now, err);
        else render_switch(NULL, &pstates[1], &pstates[1], 0, 0, &now, err);
    } else if (pi == 0) {
        static const char *ORDER[6] = {"airtel","airtel2","excitel","digiworld","jio","jio4"};
        double rx[6], tx[6];
        double agg_rx = 0, agg_tx = 0;
        for (int i = 0; i < 6; i++) {
            rx[i] = tx[i] = 0;
            const Iface *ifm = find_iface(&stats, ORDER[i]);
            if (ifm && ifm->dev[0])
                rates_for(&stats, &pstates[0], ifm->dev, &rx[i], &tx[i]);
            int online = is_mwan_online(&stats, ORDER[i], ifm);
            if (online && strcmp(ORDER[i], "jio4")) { agg_rx += rx[i]; agg_tx += tx[i]; }
        }
        state_save(&pstates[0], &stats, agg_rx, agg_tx);
        render_gateway(&stats, &pstates[0], rx, tx, agg_rx, agg_tx, &now, NULL);
    } else {
        const Port *wp = find_port(&stats, "wan");
        const char *uplink = wp ? "wan" : NULL;
        if (!uplink) {
            for (int i = 0; i < stats.nport; i++)
                if (find_port(&stats, stats.ports[i].name)) {
                    for (int k = 0; k < 5; k++) {
                        static const char *SPORTS[5] = {"wan","lan1","lan2","lan3","lan4"};
                        if (!strcmp(stats.ports[i].name, SPORTS[k])) { uplink = SPORTS[k]; break; }
                    }
                    if (uplink) break;
                }
        }
        PageState old_ps = pstates[1];
        double agg_rx = 0, agg_tx = 0;
        if (uplink) rates_for(&stats, &old_ps, uplink, &agg_rx, &agg_tx);
        state_save(&pstates[1], &stats, agg_rx, agg_tx);
        render_switch(&stats, &old_ps, &pstates[1], agg_rx, agg_tx, &now, NULL);
    }
#ifndef HOST_TEST
    fb_show();
#else
    (void)interval; (void)t0;
#endif
}

#ifdef HOST_TEST
static int out_fd = -1;
static void write_host_raw(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { (void)!write(fd, canvas, sizeof(canvas)); close(fd); }
    (void)out_fd;
}
int main(int argc, char **argv)
{
    int page = 1, loops = 1, both = 0;
    const char *out = "/tmp/kindle_dash.raw";
    const char *mac = NULL;
    double interval = 1.0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--page") && i + 1 < argc) page = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--out") && i + 1 < argc) out = argv[++i];
        else if (!strcmp(argv[i], "--loops") && i + 1 < argc) loops = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval = atof(argv[++i]);
        else if (!strcmp(argv[i], "--both")) both = 1;
        else if (!strcmp(argv[i], "--mac") && i + 1 < argc) mac = argv[++i];
    }
    if (mac) snprintf(g_kindle_mac, sizeof(g_kindle_mac), "%s", mac);
    if (both) {
        for (int k = 0; k < loops; k++) {
            int p = (k % 2) + 1;
            do_page(p - 1, interval);
            char path[256];
            snprintf(path, sizeof(path), "%s_%d.raw", out, p);
            write_host_raw(path);
            fprintf(stderr, "rendered page %d -> %s\n", p, path);
            if (k + 1 < loops) {
                struct timespec ts = { (time_t)interval, (long)((interval - (time_t)interval) * 1e9) };
                nanosleep(&ts, NULL);
            }
        }
    } else {
        for (int k = 0; k < loops; k++) {
            do_page(page - 1, interval);
            write_host_raw(out);
            fprintf(stderr, "rendered page %d -> %s\n", page, out);
        }
    }
    return 0;
}
#else
int main(void)
{
    load_kindle_mac();
    if (fb_open() < 0) return 1;
    int idx = 0;
    for (;;) {
        double t0 = mono_now();
        do_page(idx % 2, INTERVAL_SEC);
        idx++;
        double el = mono_now() - t0;
        double sl = INTERVAL_SEC - el;
        if (sl < 0.2) sl = 0.2;
        struct timespec ts = { (time_t)sl, (long)((sl - (time_t)sl) * 1e9) };
        nanosleep(&ts, NULL);
    }
}
#endif
