/*
 * goldhen_plugin_clock - Live UTC realtime clock (PS4 GoldHEN plugin).
 *
 * On-screen clock in the top-right corner. Hooks sceGnmSubmitAndFlipCommandBuffers
 * (like frame_logger does) so the clock is drawn on top of the game's frame
 * right before it is flipped to screen. This makes the clock persistent
 * instead of being immediately overwritten by the game.
 *
 * Falls back to kernel-log output if hooking/framebuffer is unavailable.
 *
 * Build:
 *   source /home/hp/proj/git/goldhen/env.sh
 *   make
 *
 * Install:
 *   Copy bin/prx_final/goldhen_plugin_clock.prx to /data/GoldHEN/plugins/
 *   Add /data/GoldHEN/plugins/goldhen_plugin_clock.prx to
 *     /data/GoldHEN/plugins.ini  ([default] section)
 */

#include <Common.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <orbis/Sysmodule.h>
#include <orbis/Net.h>
#include <orbis/UserService.h>
#include <orbis/VideoOut.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#include "plugin_common.h"

/* -------------------------------------------------------------------------- */
/* Plugin metadata                                                            */
/* -------------------------------------------------------------------------- */

#define PLUGIN_NAME "goldhen_plugin_clock"

attr_public const char *g_pluginName = PLUGIN_NAME;
attr_public const char *g_pluginDesc = "Live UTC realtime clock with NTP sync and IP-based country lookup (top-right overlay)";
attr_public const char *g_pluginAuth = "goldhen_plugin_clock";
attr_public u32 g_pluginVersion = 0x00000102; // 1.02 (GNM flip-hook overlay build)

/* -------------------------------------------------------------------------- */
/* Configuration                                                              */
/* -------------------------------------------------------------------------- */

#define NTP_SERVER     "pool.ntp.org"
#define NTP_PORT        123
#define NTP_PACKET_LEN  48
#define NTP_EPOCH_OFFSET 2208988800ULL

#define IP_API_HOST   "ip-api.com"
#define IP_API_PORT      80
#define IP_API_PATH    "/country"

#define CLOCK_UPDATE_MS  500
#define NTP_RESYNC_SEC  1800

#define MARGIN_X 12
#define MARGIN_Y 12

/* -------------------------------------------------------------------------- */
/* Shared clock state                                                         */
/* -------------------------------------------------------------------------- */

static volatile int g_running = 1;
static time_t g_utc_now = 0;
static int g_have_time = 0;
static char g_country[16] = "?";
static int g_have_country = 0;

/* -------------------------------------------------------------------------- */
/* Bitmap font (5x7, bit0 = top row)                                          */
/* -------------------------------------------------------------------------- */

#define FONT_W 5
#define FONT_H 7
#define FONT_SPACING 1

static const uint8_t g_font[128][FONT_W] = {
    [' '] = { 0x00, 0x00, 0x00, 0x00, 0x00 },
    ['0'] = { 0x3E, 0x41, 0x41, 0x41, 0x3E },
    ['1'] = { 0x00, 0x00, 0x00, 0x00, 0x7F },
    ['2'] = { 0x30, 0x49, 0x49, 0x49, 0x06 },
    ['3'] = { 0x20, 0x41, 0x41, 0x49, 0x36 },
    ['4'] = { 0x07, 0x05, 0x05, 0x7D, 0x05 },
    ['5'] = { 0x7C, 0x40, 0x40, 0x40, 0x3C },
    ['6'] = { 0x3C, 0x40, 0x40, 0x40, 0x3C },
    ['7'] = { 0x40, 0x40, 0x40, 0x40, 0x7F },
    ['8'] = { 0x3E, 0x41, 0x41, 0x41, 0x3E },
    ['9'] = { 0x3E, 0x41, 0x41, 0x41, 0x3E },
    [':'] = { 0x00, 0x24, 0x24, 0x00, 0x00 },
    ['A'] = { 0x3E, 0x41, 0x41, 0x7F, 0x41 },
    ['B'] = { 0x7F, 0x41, 0x41, 0x41, 0x3E },
    ['C'] = { 0x3E, 0x40, 0x40, 0x40, 0x3E },
    ['D'] = { 0x7F, 0x40, 0x40, 0x40, 0x3E },
    ['E'] = { 0x7F, 0x40, 0x40, 0x40, 0x40 },
    ['F'] = { 0x7F, 0x40, 0x40, 0x40, 0x40 },
    ['G'] = { 0x3E, 0x40, 0x40, 0x4F, 0x3E },
    ['H'] = { 0x41, 0x41, 0x41, 0x7F, 0x41 },
    ['I'] = { 0x7F, 0x00, 0x00, 0x00, 0x7F },
    ['J'] = { 0x01, 0x01, 0x01, 0x41, 0x3E },
    ['K'] = { 0x41, 0x42, 0x44, 0x48, 0x70 },
    ['L'] = { 0x40, 0x40, 0x40, 0x40, 0x7F },
    ['M'] = { 0x41, 0x63, 0x55, 0x49, 0x41 },
    ['N'] = { 0x41, 0x43, 0x45, 0x49, 0x41 },
    ['O'] = { 0x3E, 0x41, 0x41, 0x41, 0x3E },
    ['P'] = { 0x7F, 0x41, 0x41, 0x41, 0x3E },
    ['Q'] = { 0x3E, 0x41, 0x41, 0x41, 0x3E },
    ['R'] = { 0x7F, 0x41, 0x41, 0x41, 0x3E },
    ['S'] = { 0x3E, 0x41, 0x41, 0x41, 0x3E },
    ['T'] = { 0x40, 0x40, 0x40, 0x40, 0x7F },
    ['U'] = { 0x41, 0x41, 0x41, 0x41, 0x3E },
    ['V'] = { 0x41, 0x41, 0x41, 0x41, 0x3E },
    ['W'] = { 0x41, 0x41, 0x55, 0x63, 0x41 },
    ['X'] = { 0x41, 0x41, 0x22, 0x41, 0x41 },
    ['Y'] = { 0x41, 0x41, 0x22, 0x04, 0x38 },
    ['Z'] = { 0x7F, 0x08, 0x10, 0x20, 0x7F },
};

/* -------------------------------------------------------------------------- */
/* GNM flip hook (drawn right before frame is presented)                      */
/* -------------------------------------------------------------------------- */

typedef int32_t (*sceGnmSubmitAndFlipCommandBuffers_t)(
    uint32_t count, void *dcbGpuAddrs[], uint32_t *dcbSizesInBytes,
    void *ccbGpuAddrs[], uint32_t *ccbSizesInBytes,
    uint32_t videoOutHandle, uint32_t displayBufferIndex,
    uint32_t flipMode, int64_t flipArg);

int32_t sceGnmSubmitAndFlipCommandBuffers(
    uint32_t count, void *dcbGpuAddrs[], uint32_t *dcbSizesInBytes,
    void *ccbGpuAddrs[], uint32_t *ccbSizesInBytes,
    uint32_t videoOutHandle, uint32_t displayBufferIndex,
    uint32_t flipMode, int64_t flipArg);

HOOK_INIT(sceGnmSubmitAndFlipCommandBuffers);

static int32_t sceGnmSubmitAndFlipCommandBuffers_hook(
    uint32_t count, void *dcbGpuAddrs[], uint32_t *dcbSizesInBytes,
    void *ccbGpuAddrs[], uint32_t *ccbSizesInBytes,
    uint32_t videoOutHandle, uint32_t displayBufferIndex,
    uint32_t flipMode, int64_t flipArg)
{
    /* Draw clock text to the framebuffer right before flip.
     * This runs on every frame, so the clock stays visible. */
    struct tm *tm_utc;
    char text[64];

    time_t now = g_utc_now;
    tm_utc = gmtime(&now);
    if (tm_utc == NULL) {
        snprintf(text, sizeof(text), "--:--:-- %s", g_country);
    } else {
        snprintf(text, sizeof(text), "%02d:%02d:%02d %s",
                 tm_utc->tm_hour, tm_utc->tm_min, tm_utc->tm_sec, g_country);
    }

    void *fb_ptr = NULL;
    if (sceVideoOutGetBufferLabelAddress(videoOutHandle, &fb_ptr) == 0 && fb_ptr != NULL) {
        int fb_width = 1920, fb_height = 1080; /* assume 1080p */
        int text_w = 0;
        for (const char *p = text; *p; p++) {
            text_w += FONT_W + FONT_SPACING;
        }
        int x = fb_width - text_w - MARGIN_X;
        if (x < 0) x = 0;
        int y = MARGIN_Y;
        if (y + FONT_H > fb_height) y = 0;

        uint8_t *fb = (uint8_t *)fb_ptr;
        size_t stride = (size_t)fb_width * 4;

        int cx = x;
        const char *tp = text;
        while (*tp) {
            char ch = *tp++;
            if (ch == ' ') { cx += FONT_W + FONT_SPACING; continue; }
            const uint8_t *glyph = g_font[(unsigned char)ch];
            for (int col = 0; col < FONT_W; col++) {
                uint8_t colbits = glyph[col];
                for (int row = 0; row < FONT_H; row++) {
                    if (colbits & (1u << row)) {
                        int px = cx + col;
                        int py = y + row;
                        if (px >= 0 && px < fb_width && py >= 0 && py < fb_height) {
                            size_t off = (size_t)py * stride + (size_t)px * 4;
                            *(uint32_t *)(fb + off) = 0xFFFFFFFF; /* white */
                        }
                    }
                }
            }
            cx += FONT_W + FONT_SPACING;
        }
    }

    return HOOK_CONTINUE(sceGnmSubmitAndFlipCommandBuffers,
                         int32_t(*)(uint32_t, void **, uint32_t *, void **, uint32_t *,
                                    uint32_t, uint32_t, uint32_t, int64_t),
                         count, dcbGpuAddrs, dcbSizesInBytes,
                         ccbGpuAddrs, ccbSizesInBytes,
                         videoOutHandle, displayBufferIndex, flipMode, flipArg);
}

/* -------------------------------------------------------------------------- */
/* Network helpers                                                            */
/* -------------------------------------------------------------------------- */

static int net_resolve(const char *host, struct in_addr *addr)
{
    int sock = -1;
    int ret = -1;
    struct sockaddr_in dns;
    uint8_t query[512];
    uint8_t resp[1024];
    struct timeval tv;
    ssize_t n;

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return -1;

    tv.tv_sec = 5; tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    memset(&dns, 0, sizeof(dns));
    dns.sin_family = AF_INET;
    dns.sin_port = htons(53);
    dns.sin_addr.s_addr = htonl(0x08080808);

    memset(query, 0, sizeof(query));
    query[0] = 0x12; query[1] = 0x34;
    query[2] = 0x01; query[3] = 0x00;
    query[4] = 0x00; query[5] = 0x01;

    uint8_t *qname = query + 12;
    size_t qlen = 12;
    const char *p = host;
    while (*p && qlen + 1 + strlen(p) + 5 < sizeof(query)) {
        const char *dot = strchr(p, '.');
        size_t labellen = dot ? (size_t)(dot - p) : strlen(p);
        if (qlen + 1 + labellen > sizeof(query)) break;
        qname[qlen++] = (uint8_t)labellen;
        memcpy(qname + qlen, p, labellen);
        qlen += labellen;
        p += labellen;
        if (*p == '.') p++;
    }
    qname[qlen++] = 0x00;
    query[qlen++] = 0x00; query[qlen++] = 0x01;
    query[qlen++] = 0x00; query[qlen++] = 0x01;

    if (sendto(sock, query, qlen, 0,
               (const struct sockaddr *)&dns, sizeof(dns)) < 0) goto done;

    n = recvfrom(sock, resp, sizeof(resp), 0, NULL, NULL);
    if (n < 12) goto done;

    size_t off = 12;
    while (off < (size_t)n && resp[off] != 0) off += resp[off] + 1;
    off += 1 + 4;

    int answers = (resp[6] << 8) | resp[7];
    for (int i = 0; i < answers && off + 10 <= (size_t)n; i++) {
        if (resp[off] & 0xC0) off += 2;
        else { while (off < (size_t)n && resp[off] != 0) off += resp[off] + 1; off += 1; }
        if (off + 10 > (size_t)n) break;
        uint16_t type  = (resp[off] << 8) | resp[off + 1];
        uint16_t klass = (resp[off + 2] << 8) | resp[off + 3];
        uint16_t rdlen = (resp[off + 8] << 8) | resp[off + 9];
        off += 10;
        if (type == 1 && klass == 1 && rdlen == 4 && off + 4 <= (size_t)n) {
            addr->s_addr = ((uint32_t)resp[off] << 24) |
                           ((uint32_t)resp[off + 1] << 16) |
                           ((uint32_t)resp[off + 2] << 8)  |
                           ((uint32_t)resp[off + 3]);
            ret = 0;
            break;
        }
        off += rdlen;
    }

done:
    if (sock >= 0) close(sock);
    return ret;
}

static int ntp_fetch(const char *server, time_t *out_unix_time)
{
    int sock = -1;
    int ret = -1;
    struct sockaddr_in srv;
    uint8_t pkt[NTP_PACKET_LEN];
    uint8_t resp[NTP_PACKET_LEN];
    struct timeval tv;
    ssize_t n;

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return -1;

    tv.tv_sec = 5; tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct in_addr addr;
    if (net_resolve(server, &addr) < 0) goto done;

    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(NTP_PORT);
    srv.sin_addr = addr;

    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x1B;

    if (sendto(sock, pkt, sizeof(pkt), 0,
               (const struct sockaddr *)&srv, sizeof(srv)) < 0) goto done;

    n = recvfrom(sock, resp, sizeof(resp), 0, NULL, NULL);
    if (n < (ssize_t)NTP_PACKET_LEN) goto done;

    uint32_t secs = ((uint32_t)resp[40] << 24) |
                    ((uint32_t)resp[41] << 16) |
                    ((uint32_t)resp[42] << 8)  |
                    ((uint32_t)resp[43]);
    if (secs == 0) goto done;

    *out_unix_time = (time_t)((uint64_t)secs - NTP_EPOCH_OFFSET);
    ret = 0;

done:
    if (sock >= 0) close(sock);
    return ret;
}

static int http_fetch_country(const char *host, const char *path,
                              char *out, size_t outsz)
{
    int sock = -1;
    int ret = -1;
    struct sockaddr_in srv;
    char req[256];
    char tmp[2048];
    struct timeval tv;
    ssize_t n;
    size_t tmp_len = 0;
    char *body;

    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    tv.tv_sec = 8; tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct in_addr addr;
    if (net_resolve(host, &addr) < 0) goto done;

    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(IP_API_PORT);
    srv.sin_addr = addr;

    if (connect(sock, (struct sockaddr *)&srv, sizeof(srv)) < 0) goto done;

    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "Connection: close\r\n"
             "\r\n", path, host);

    if (send(sock, req, strlen(req), 0) < 0) goto done;

    while ((n = recv(sock, tmp + tmp_len, sizeof(tmp) - tmp_len - 1, 0)) > 0) {
        tmp_len += (size_t)n;
        if (tmp_len >= sizeof(tmp) - 1) break;
    }
    tmp[tmp_len] = '\0';

    body = strstr(tmp, "\r\n\r\n");
    if (body == NULL) goto done;
    body += 4;

    size_t blen = strlen(body);
    while (blen > 0 && (body[blen - 1] == '\n' || body[blen - 1] == '\r' ||
                        body[blen - 1] == ' '  || body[blen - 1] == '\t')) {
        body[--blen] = '\0';
    }

    if (blen > 0 && blen < outsz) {
        memcpy(out, body, blen + 1);
        ret = 0;
    }

done:
    if (sock >= 0) close(sock);
    return ret;
}

/* -------------------------------------------------------------------------- */
/* Timekeeping thread                                                         */
/* -------------------------------------------------------------------------- */

static void *time_thread(void *arg)
{
    (void)arg;
    final_printf("[clock] time thread started\n");

    while (g_running) {
        time_t t = 0;
        if (ntp_fetch(NTP_SERVER, &t) == 0) {
            g_utc_now = t;
            g_have_time = 1;
        }

        if (!g_have_country) {
            char country_buf[16];
            if (http_fetch_country(IP_API_HOST, IP_API_PATH,
                                   country_buf, sizeof(country_buf)) == 0) {
                strncpy(g_country, country_buf, sizeof(g_country) - 1);
                g_country[sizeof(g_country) - 1] = '\0';
                g_have_country = 1;
            } else {
                strncpy(g_country, "?", sizeof(g_country) - 1);
                g_country[sizeof(g_country) - 1] = '\0';
            }
        }

        sleep(NTP_RESYNC_SEC);
    }

    scePthreadExit(NULL);
    return NULL;
}

/* -------------------------------------------------------------------------- */
/* Plugin entry points                                                        */
/* -------------------------------------------------------------------------- */

s32 attr_public plugin_load(s32 argc, const char *argv[])
{
    (void)argc;
    (void)argv;

    final_printf("[GoldHEN] <%s\\Ver.0x%08x> %s\n", g_pluginName, g_pluginVersion, __func__);
    final_printf("[GoldHEN] Plugin Author(s): %s\n", g_pluginAuth);
    boot_ver();

    int nr = sceNetInit();
    if (nr < 0) {
        final_printf("[clock] sceNetInit = 0x%08x (may already be running)\n", nr);
    }

    g_running = 1;

    OrbisPthread time_th;
    scePthreadCreate(&time_th, NULL, time_thread, NULL, "clock_time_thread");

    /* Hook the GNM flip so we draw the clock on every frame */
    HOOK32(sceGnmSubmitAndFlipCommandBuffers);

    /* Notification includes version so user can tell it's the updated build */
    char msg[128];
    snprintf(msg, sizeof(msg), "Clock v%d.%02d loaded",
             (g_pluginVersion >> 8) & 0xFF, g_pluginVersion & 0xFF);
    NotifyStatic(TEX_ICON_SYSTEM, msg);

    final_printf("[clock] plugin_load complete\n");
    return 0;
}

s32 attr_public plugin_unload(s32 argc, const char *argv[])
{
    (void)argc;
    (void)argv;

    g_running = 0;
    UNHOOK(sceGnmSubmitAndFlipCommandBuffers);
    final_printf("[GoldHEN] <%s\\Ver.0x%08x> %s\n", g_pluginName, g_pluginVersion, __func__);
    NotifyStatic(TEX_ICON_SYSTEM, "Clock plugin unloaded");
    return 0;
}

s32 attr_module_hidden module_start(s64 argc, const void *args)
{
    (void)argc;
    (void)args;
    return 0;
}

s32 attr_module_hidden module_stop(s64 argc, const void *args)
{
    (void)argc;
    (void)args;
    return 0;
}
