/*
 * goldhen_plugin_clock - Live UTC realtime clock in the top-right corner.
 *
 * Features:
 *   - Initialises the PS4 network stack (sceNetInit / libSceNet).
 *   - Resolves the console's country via an IP lookup (HTTP GET to ip-api.com).
 *   - Syncs UTC time from an NTP server (pool.ntp.org, UDP port 123).
 *   - Draws a live realtime clock (HH:MM:SS) plus country in the top-right
 *     corner of the screen using a bitmap font rendered directly to the
 *     libSceVideoOut framebuffer, refreshed every second.
 *
 * Build (from this directory):
 *   source /home/hp/proj/git/goldhen/env.sh
 *   make
 *
 * Install on PS4 (GoldHEN 2.3+):
 *   Copy bin/prx_final/goldhen_plugin_clock.prx to /data/GoldHEN/plugins/
 *   Add "/data/GoldHEN/plugins/goldhen_plugin_clock.prx" to
 *     /data/GoldHEN/plugins.ini
 *
 * Notes:
 *   - The framebuffer pixel format is assumed to be 32-bit RGBA8888. If the
 *     actual PS4 firmware uses a different layout, colours may appear wrong
 *     until the pixel format is queried from sceVideoOutGetBufferInformation.
 *   - Requires an active Internet connection on the PS4 (NTP + ip-api.com).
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
attr_public const char *g_pluginDesc = "Live UTC realtime clock (top-right) with IP-based country lookup via NTP";
attr_public const char *g_pluginAuth = "goldhen_plugin_clock";
attr_public u32 g_pluginVersion = 0x00000100; // 1.00

/* -------------------------------------------------------------------------- */
/* Configuration                                                              */
/* -------------------------------------------------------------------------- */

#define NTP_SERVER        "pool.ntp.org"
#define NTP_PORT           123
#define NTP_PACKET_LEN     48
#define NTP_EPOCH_OFFSET 2208988800ULL /* seconds between 1900 and 1970 */

#define IP_API_HOST   "ip-api.com"
#define IP_API_PORT      80
#define IP_API_PATH    "/country"

#define CLOCK_UPDATE_MS 1000
#define NTP_RESYNC_SEC  1800 /* 30 minutes */

/* -------------------------------------------------------------------------- */
/* Shared clock state                                                         */
/* -------------------------------------------------------------------------- */

static volatile int g_running = 1;
static time_t g_utc_now = 0;
static int g_have_time = 0;
static char g_country[16] = "?";
static int g_have_country = 0;

/* -------------------------------------------------------------------------- */
/* Network helpers                                                            */
/* -------------------------------------------------------------------------- */

static int net_init(void)
{
    int ret;

    ret = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
    if (ret != 0) {
        final_printf("[clock] load NET = 0x%08x\n", ret);
    }

    ret = sceNetInit();
    if (ret < 0) {
        final_printf("[clock] sceNetInit = 0x%08x\n", ret);
        return ret;
    }
    final_printf("[clock] network initialised\n");
    return 0;
}

static int net_resolve(const char *host, struct in_addr *addr)
{
    /* Self-contained minimal DNS resolver over UDP to 8.8.8.8:53.
     * The stub toolchain does not export gethostbyname, so we issue a
     * plain DNS A-record query and parse the response ourselves. */
    int sock = -1;
    int ret = -1;
    struct sockaddr_in dns;
    uint8_t query[512];
    uint8_t resp[1024];
    struct timeval tv;
    ssize_t n;

    sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) {
        final_printf("[clock] DNS: socket failed\n");
        return -1;
    }

    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    memset(&dns, 0, sizeof(dns));
    dns.sin_family = AF_INET;
    dns.sin_port = htons(53);
    dns.sin_addr.s_addr = htonl(0x08080808); /* 8.8.8.8 */

    /* Build DNS query header */
    memset(query, 0, sizeof(query));
    query[0] = 0x12; query[1] = 0x34;        /* transaction id */
    query[2] = 0x01; query[3] = 0x00;        /* flags: standard query, recursion desired */
    query[4] = 0x00; query[5] = 0x01;        /* QDCOUNT = 1 */
    /* ANCOUNT/NSCOUNT/ARCOUNT = 0 */

    /* Encode QNAME (length-prefixed labels) */
    uint8_t *qname = query + 12;
    const char *p = host;
    size_t qlen = 12;
    while (*p) {
        const char *label = p;
        const char *dot = strchr(label, '.');
        size_t labellen = dot ? (size_t)(dot - label) : strlen(label);
        if (qlen + 1 + labellen + 1 > sizeof(query)) break;
        qname[qlen++] = (uint8_t)labellen;
        memcpy(qname + qlen, label, labellen);
        qlen += labellen;
        p += labellen;
        if (*p == '.') p++;
    }
    qname[qlen++] = 0x00; /* root label */
    /* QTYPE = A (1), QCLASS = IN (1) */
    query[qlen++] = 0x00; query[qlen++] = 0x01;
    query[qlen++] = 0x00; query[qlen++] = 0x01;

    if (sendto(sock, query, qlen, 0, (const struct sockaddr *)&dns, sizeof(dns)) < 0) {
        final_printf("[clock] DNS: sendto failed\n");
        goto done;
    }

    n = recvfrom(sock, resp, sizeof(resp), 0, NULL, NULL);
    if (n < 12) {
        final_printf("[clock] DNS: recvfrom short (%zd)\n", n);
        goto done;
    }

    /* Skip header (12) + question section */
    size_t off = 12;
    /* skip qname */
    while (off < (size_t)n && resp[off] != 0) {
        off += resp[off] + 1;
    }
    off += 1; /* null terminator of qname */
    off += 4; /* qtype + qclass */

    /* Walk answer records looking for an A record (type 1, class 1, rdlength 4) */
    int answers = (resp[6] << 8) | resp[7];
    int found = 0;
    for (int i = 0; i < answers && off + 10 <= (size_t)n; i++) {
        /* NAME: either 2-byte pointer or length-prefixed labels */
        if (resp[off] & 0xC0) {
            off += 2; /* pointer */
        } else {
            while (off < (size_t)n && resp[off] != 0) off += resp[off] + 1;
            off += 1;
        }
        if (off + 10 > (size_t)n) break;
        uint16_t type   = (resp[off] << 8) | resp[off + 1];
        uint16_t klass  = (resp[off + 2] << 8) | resp[off + 3];
        /* off+4..7 = ttl */
        uint16_t rdlen  = (resp[off + 8] << 8) | resp[off + 9];
        off += 10;
        if (type == 1 && klass == 1 && rdlen == 4 && off + 4 <= (size_t)n) {
            addr->s_addr = (uint32_t)resp[off] << 24 |
                           (uint32_t)resp[off + 1] << 16 |
                           (uint32_t)resp[off + 2] << 8  |
                           (uint32_t)resp[off + 3];
            found = 1;
            break;
        }
        off += rdlen;
    }

    if (found) {
        ret = 0;
        uint32_t ip = ntohl(addr->s_addr);
        final_printf("[clock] DNS resolved %s -> %u.%u.%u.%u\n", host,
                     (unsigned)((ip >> 24) & 0xFF), (unsigned)((ip >> 16) & 0xFF),
                     (unsigned)((ip >> 8) & 0xFF), (unsigned)(ip & 0xFF));
    } else {
        final_printf("[clock] DNS: no A record for %s\n", host);
    }

done:
    if (sock >= 0) close(sock);
    return ret;
}

/* -------------------------------------------------------------------------- */
/* NTP client                                                                 */
/* -------------------------------------------------------------------------- */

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
    if (sock < 0) {
        final_printf("[clock] NTP: socket failed\n");
        return -1;
    }

    tv.tv_sec = 5;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct in_addr addr;
    if (net_resolve(server, &addr) < 0) {
        goto done;
    }

    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(NTP_PORT);
    srv.sin_addr = addr;

    /* Build NTP request: LI=0, VN=3, MODE=3 (client) */
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 0x1B;

    ret = sendto(sock, pkt, sizeof(pkt), 0,
                 (const struct sockaddr *)&srv, sizeof(srv));
    if (ret < 0) {
        final_printf("[clock] NTP: sendto failed\n");
        goto done;
    }

    n = recvfrom(sock, resp, sizeof(resp), 0, NULL, NULL);
    if (n < (ssize_t)NTP_PACKET_LEN) {
        final_printf("[clock] NTP: recvfrom short (%zd)\n", n);
        goto done;
    }

    /* Transmit timestamp is at bytes 40..47 (big-endy, seconds.fraction).
     * We only need the integer seconds part (bytes 40..43). */
    uint32_t secs = ((uint32_t)resp[40] << 24) |
                    ((uint32_t)resp[41] << 16) |
                    ((uint32_t)resp[42] << 8)  |
                    ((uint32_t)resp[43]);
    if (secs == 0) {
        final_printf("[clock] NTP: zero transmit timestamp\n");
        goto done;
    }

    *out_unix_time = (time_t)((uint64_t)secs - NTP_EPOCH_OFFSET);
    ret = 0;
    final_printf("[clock] NTP synced: unix=%ld\n", (long)*out_unix_time);

done:
    if (sock >= 0) close(sock);
    return ret;
}

/* -------------------------------------------------------------------------- */
/* IP lookup -> country (HTTP GET /country)                                   */
/* -------------------------------------------------------------------------- */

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
    if (sock < 0) {
        final_printf("[clock] country: socket failed\n");
        return -1;
    }

    tv.tv_sec = 8;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct in_addr addr;
    if (net_resolve(host, &addr) < 0) {
        goto done;
    }

    memset(&srv, 0, sizeof(srv));
    srv.sin_family = AF_INET;
    srv.sin_port = htons(IP_API_PORT);
    srv.sin_addr = addr;

    if (connect(sock, (struct sockaddr *)&srv, sizeof(srv)) < 0) {
        final_printf("[clock] country: connect failed\n");
        goto done;
    }

    snprintf(req, sizeof(req),
             "GET %s HTTP/1.1\r\n"
             "Host: %s\r\n"
             "Connection: close\r\n"
             "\r\n", path, host);

    if (send(sock, req, strlen(req), 0) < 0) {
        final_printf("[clock] country: send failed\n");
        goto done;
    }

    while ((n = recv(sock, tmp + tmp_len, sizeof(tmp) - tmp_len - 1, 0)) > 0) {
        tmp_len += (size_t)n;
        if (tmp_len >= sizeof(tmp) - 1) break;
    }
    tmp[tmp_len] = '\0';

    body = strstr(tmp, "\r\n\r\n");
    if (body == NULL) {
        final_printf("[clock] country: no body separator\n");
        goto done;
    }
    body += 4;

    /* Trim trailing CRLF/whitespace */
    size_t blen = strlen(body);
    while (blen > 0 && (body[blen - 1] == '\n' || body[blen - 1] == '\r' ||
                        body[blen - 1] == ' '  || body[blen - 1] == '\t')) {
        body[--blen] = '\0';
    }

    if (blen > 0 && blen < outsz) {
        memcpy(out, body, blen + 1);
        ret = 0;
        final_printf("[clock] country: %s\n", out);
    } else {
        final_printf("[clock] country: empty body\n");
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
        } else {
            final_printf("[clock] NTP fetch failed, retrying\n");
        }

        if (!g_have_country) {
            char country_buf[16];
            if (http_fetch_country(IP_API_HOST, IP_API_PATH,
                                   country_buf, sizeof(country_buf)) == 0) {
                strncpy(g_country, country_buf, sizeof(g_country) - 1);
                g_country[sizeof(g_country) - 1] = '\0';
                g_have_country = 1;
            } else {
                final_printf("[clock] country lookup failed, retrying\n");
                strncpy(g_country, "?", sizeof(g_country) - 1);
                g_country[sizeof(g_country) - 1] = '\0';
            }
        }

        sleep(NTP_RESYNC_SEC);
    }

    final_printf("[clock] time thread exiting\n");
    scePthreadExit(NULL);
    return NULL;
}

/* -------------------------------------------------------------------------- */
/* Bitmap font (5x7, columns stored LSB = top row)                            */
/* -------------------------------------------------------------------------- */

#define FONT_W 5
#define FONT_H 7
#define FONT_SPACING 1

/* glyph[ascii][5 columns]; each column byte: bit0 = top row. */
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

static void fb_put_pixel(void *fb_addr, int fb_width, int fb_height,
                         int fb_stride, int bpp, int x, int y, uint32_t color)
{
    if (fb_addr == NULL) return;
    if (x < 0 || x >= fb_width || y < 0 || y >= fb_height) return;
    uint8_t *fb = (uint8_t *)fb_addr;
    size_t off = (size_t)y * (size_t)fb_stride + (size_t)x * (size_t)bpp;
    if (bpp == 4) {
        *(uint32_t *)(fb + off) = color;
    }
}

static void draw_char(void *fb_addr, int fb_width, int fb_height,
                      int fb_stride, int bpp, int x, int y, char ch, uint32_t color)
{
    const uint8_t *glyph = g_font[(unsigned char)ch];
    for (int col = 0; col < FONT_W; col++) {
        uint8_t colbits = glyph[col];
        for (int row = 0; row < FONT_H; row++) {
            if (colbits & (1u << row)) {
                fb_put_pixel(fb_addr, fb_width, fb_height, fb_stride, bpp,
                             x + col, y + row, color);
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* On-screen rendering (VideoOut + bitmap font)                               */
/* -------------------------------------------------------------------------- */

typedef struct {
    int           vo_handle;
    int           vo_ok;
    void         *fb_addr;
    int           fb_width;
    int           fb_height;
    int           fb_stride;
    int           fb_bpp;
} render_ctx_t;

static render_ctx_t g_rc;

static void render_init(render_ctx_t *rc)
{
    int ret;
    OrbisUserServiceInitializeParams usr_param;
    OrbisUserServiceUserId user_id = 0;

    memset(rc, 0, sizeof(*rc));

    /* UserService to obtain the initial user id (needed by VideoOutOpen). */
    ret = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_USER_SERVICE);
    if (ret != 0) {
        final_printf("[clock] load USER_SERVICE = 0x%08x\n", ret);
    }
    usr_param.priority = ORBIS_KERNEL_PRIO_FIFO_LOWEST;
    if (sceUserServiceInitialize(&usr_param) >= 0) {
        if (sceUserServiceGetInitialUser(&user_id) < 0) {
            user_id = 0;
        }
    }

    ret = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_VIDEO_OUT);
    if (ret != 0) {
        final_printf("[clock] load VIDEO_OUT = 0x%08x\n", ret);
    }

    rc->vo_handle = sceVideoOutOpen(user_id, 0, 0, NULL);
    if (rc->vo_handle < 0) {
        final_printf("[clock] sceVideoOutOpen = 0x%08x (framebuffer disabled)\n",
                     rc->vo_handle);
        rc->vo_handle = -1;
        return;
    }

    OrbisVideoOutResolutionStatus res_status;
    if (sceVideoOutGetResolutionStatus(rc->vo_handle, &res_status) == 0) {
        rc->fb_width  = res_status.width;
        rc->fb_height = res_status.height;
        rc->vo_ok = 1;
        final_printf("[clock] video out %dx%d\n", rc->fb_width, rc->fb_height);
    }

    void *fb_ptr = NULL;
    if (sceVideoOutGetBufferLabelAddress(rc->vo_handle, &fb_ptr) == 0) {
        rc->fb_addr = fb_ptr;
        rc->fb_stride = rc->fb_width * 4; /* assume RGBA8888 */
        rc->fb_bpp = 4;
    }

    final_printf("[clock] render_init done (vo_ok=%d fb=%p stride=%d)\n",
                 rc->vo_ok, rc->fb_addr, rc->fb_stride);
}

static void render_term(render_ctx_t *rc)
{
    if (rc->vo_handle >= 0) {
        sceVideoOutClose(rc->vo_handle);
        rc->vo_handle = -1;
    }
}

static void render_text(render_ctx_t *rc, const char *text, int x, int y,
                        uint32_t color)
{
    if (!rc->vo_ok || rc->fb_addr == NULL || text == NULL) {
        return;
    }
    int cx = x;
    while (*text) {
        char ch = *text++;
        if (ch == ' ') {
            cx += FONT_W + FONT_SPACING;
            continue;
        }
        draw_char(rc->fb_addr, rc->fb_width, rc->fb_height,
                  rc->fb_stride, rc->fb_bpp, cx, y, ch, color);
        cx += FONT_W + FONT_SPACING;
    }
}

static void render_clock(render_ctx_t *rc)
{
    struct tm *tm_utc;
    char text[64];

    tm_utc = gmtime(&g_utc_now);
    if (tm_utc == NULL) {
        snprintf(text, sizeof(text), "--:--:-- %s", g_country);
    } else {
        snprintf(text, sizeof(text), "%02d:%02d:%02d %s",
                 tm_utc->tm_hour, tm_utc->tm_min, tm_utc->tm_sec, g_country);
    }

    /* Top-right corner: right-align the text with a small margin. */
    int text_w = 0;
    for (const char *p = text; *p; p++) {
        text_w += (*p == ' ') ? (FONT_W + FONT_SPACING) : (FONT_W + FONT_SPACING);
    }
    int x = rc->fb_width - text_w - 8;
    int y = 8;

    render_text(rc, text, x, y, 0xFFFFFFFF); /* white */

    /* Always log too, so the clock is visible even if the framebuffer is off. */
    final_printf("[clock] %s\n", text);
}

/* -------------------------------------------------------------------------- */
/* Render / update thread                                                     */
/* -------------------------------------------------------------------------- */

static void *render_thread(void *arg)
{
    (void)arg;
    render_init(&g_rc);

    char last_text[64] = {0};

    while (g_running) {
        struct tm *tm_utc;
        char text[64];

        tm_utc = gmtime(&g_utc_now);
        if (tm_utc == NULL) {
            snprintf(text, sizeof(text), "--:--:-- %s", g_country);
        } else {
            snprintf(text, sizeof(text), "%02d:%02d:%02d %s",
                     tm_utc->tm_hour, tm_utc->tm_min, tm_utc->tm_sec, g_country);
        }

        if (strcmp(text, last_text) != 0) {
            render_clock(&g_rc);
            strncpy(last_text, text, sizeof(last_text) - 1);
            last_text[sizeof(last_text) - 1] = '\0';
        }

        usleep(CLOCK_UPDATE_MS * 1000);
    }

    render_term(&g_rc);
    final_printf("[clock] render thread exiting\n");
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

    if (net_init() < 0) {
        final_printf("[clock] warning: network init had issues, continuing\n");
    }

    g_running = 1;

    OrbisPthread time_th, render_th;
    scePthreadCreate(&time_th, NULL, time_thread, NULL, STRINGIFY(time_thread));
    scePthreadCreate(&render_th, NULL, render_thread, NULL, STRINGIFY(render_thread));

    NotifyStatic(TEX_ICON_SYSTEM, "Clock plugin loaded");
    return 0;
}

s32 attr_public plugin_unload(s32 argc, const char *argv[])
{
    (void)argc;
    (void)argv;

    g_running = 0;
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
