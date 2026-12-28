/*
 * goldhen_plugin_clock - Live UTC realtime clock (PS4 GoldHEN plugin).
 *
 * SAFE build: no direct framebuffer/VideoOut memory access (which caused
 * CE-38700-8 crashes). The clock is written to the kernel log every second
 * (visible via debug/log tools) and announced with a system notification on
 * load. NTP time sync and IP-based country lookup are done defensively.
 *
 * Build:
 *   source /home/hp/proj/git/goldhen/env.sh
 *   make
 *
 * Install:
 *   Copy bin/prx_final/goldhen_plugin_clock.prx to /data/GoldHEN/plugins/
 *   Add /data/GoldHEN/plugins/goldhen_plugin_clock.prx to
 *     /data/GoldHEN/plugins.ini  (see [default] section)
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
attr_public const char *g_pluginDesc = "Live UTC realtime clock with NTP sync and IP-based country lookup (safe build)";
attr_public const char *g_pluginAuth = "goldhen_plugin_clock";
attr_public u32 g_pluginVersion = 0x00000100; // 1.00

/* -------------------------------------------------------------------------- */
/* Configuration                                                              */
/* -------------------------------------------------------------------------- */

#define NTP_SERVER     "pool.ntp.org"
#define NTP_PORT        123
#define NTP_PACKET_LEN  48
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
/* Network helpers (defensive, no crashes on failure)                         */
/* -------------------------------------------------------------------------- */

static int net_resolve(const char *host, struct in_addr *addr)
{
    /* Self-contained minimal DNS A-record query over UDP to 8.8.8.8:53.
     * The stub toolchain does not export gethostbyname, so we do DNS
     * ourselves. Any failure is non-fatal. */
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

    /* DNS query header */
    memset(query, 0, sizeof(query));
    query[0] = 0x12; query[1] = 0x34;        /* transaction id */
    query[2] = 0x01; query[3] = 0x00;        /* flags: std query, recursion desired */
    query[4] = 0x00; query[5] = 0x01;        /* QDCOUNT = 1 */

    /* Encode QNAME */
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
    query[qlen++] = 0x00; query[qlen++] = 0x01; /* QTYPE = A */
    query[qlen++] = 0x00; query[qlen++] = 0x01; /* QCLASS = IN */

    if (sendto(sock, query, qlen, 0,
               (const struct sockaddr *)&dns, sizeof(dns)) < 0) {
        final_printf("[clock] DNS: sendto failed\n");
        goto done;
    }

    n = recvfrom(sock, resp, sizeof(resp), 0, NULL, NULL);
    if (n < 12) {
        final_printf("[clock] DNS: recv short (%zd)\n", n);
        goto done;
    }

    /* Skip header + question */
    size_t off = 12;
    while (off < (size_t)n && resp[off] != 0) off += resp[off] + 1;
    off += 1 + 4; /* null + qtype + qclass */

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
            uint32_t ip = ntohl(addr->s_addr);
            final_printf("[clock] DNS %s -> %u.%u.%u.%u\n", host,
                         (unsigned)((ip >> 24) & 0xFF), (unsigned)((ip >> 16) & 0xFF),
                         (unsigned)((ip >> 8) & 0xFF), (unsigned)(ip & 0xFF));
            break;
        }
        off += rdlen;
    }

    if (ret < 0) final_printf("[clock] DNS: no A record for %s\n", host);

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
    pkt[0] = 0x1B; /* LI=0, VN=3, MODE=3 (client) */

    if (sendto(sock, pkt, sizeof(pkt), 0,
               (const struct sockaddr *)&srv, sizeof(srv)) < 0) {
        final_printf("[clock] NTP: sendto failed\n");
        goto done;
    }

    n = recvfrom(sock, resp, sizeof(resp), 0, NULL, NULL);
    if (n < (ssize_t)NTP_PACKET_LEN) {
        final_printf("[clock] NTP: recv short (%zd)\n", n);
        goto done;
    }

    /* Transmit timestamp: seconds at bytes 40..43 (big-endian) */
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

    tv.tv_sec = 8; tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct in_addr addr;
    if (net_resolve(host, &addr) < 0) goto done;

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
        final_printf("[clock] country: no body\n");
        goto done;
    }
    body += 4;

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
/* Render / update thread (kernel log only - no framebuffer access)           */
/* -------------------------------------------------------------------------- */

static void *render_thread(void *arg)
{
    (void)arg;
    final_printf("[clock] render thread started\n");

    char last_text[64] = {0};

    while (g_running) {
        struct tm *tm_utc;
        char text[64];

        time_t now = g_utc_now;
        tm_utc = gmtime(&now);
        if (tm_utc != NULL) {
            snprintf(text, sizeof(text),
                     "UTC %02d:%02d:%02d  %s",
                     tm_utc->tm_hour, tm_utc->tm_min, tm_utc->tm_sec, g_country);
        } else {
            snprintf(text, sizeof(text),
                     "UTC --:--:--  %s", g_country);
        }

        if (strcmp(text, last_text) != 0) {
            /* Safe on-screen output: kernel log only. No framebuffer writes. */
            final_printf("[clock] %s\n", text);
            strncpy(last_text, text, sizeof(last_text) - 1);
            last_text[sizeof(last_text) - 1] = '\0';
        }

        usleep(CLOCK_UPDATE_MS * 1000);
    }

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

    /* Network: attempt init but never fail hard. The PS4 may already have
     * the network stack running; sceNetInit returning an error is fine. */
    int nr = sceNetInit();
    if (nr < 0) {
        final_printf("[clock] sceNetInit = 0x%08x (may already be running)\n", nr);
    } else {
        final_printf("[clock] network initialised\n");
    }

    g_running = 1;

    OrbisPthread time_th, render_th;
    int tr1 = scePthreadCreate(&time_th, NULL, time_thread, NULL,
                               "clock_time_thread");
    int tr2 = scePthreadCreate(&render_th, NULL, render_thread, NULL,
                               "clock_render_thread");
    if (tr1 != 0 || tr2 != 0) {
        final_printf("[clock] pthread create: t1=%d t2=%d\n", tr1, tr2);
    }

    /* One-time startup notification (safe, non-crashing) */
    char msg[128];
    snprintf(msg, sizeof(msg), "Clock plugin loaded v%u", g_pluginVersion);
    NotifyStatic(TEX_ICON_SYSTEM, msg);

    final_printf("[clock] plugin_load complete\n");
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
