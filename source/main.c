/*
 * goldhen_plugin_clock - Live UTC realtime clock (PS4 GoldHEN plugin).
 *
 * On-screen clock in the top-right corner. Hooks sceVideoOutRegisterBuffers to
 * learn where the game's display buffers are, then a draw thread writes into
 * the buffer being scanned out, right after each vblank.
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
#include <orbis/SystemService.h>
#include <orbis/Pad.h>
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
attr_public const char *g_pluginDesc = "Live local realtime clock with NTP sync (top-right overlay)";
attr_public const char *g_pluginAuth = "goldhen_plugin_clock";
attr_public u32 g_pluginVersion = 0x00000105; // 1.05 (R1+L1 toggle)

/* -------------------------------------------------------------------------- */
/* Configuration                                                              */
/* -------------------------------------------------------------------------- */

#define NTP_SERVER     "pool.ntp.org"
#define NTP_PORT        123
#define NTP_PACKET_LEN  48
#define NTP_EPOCH_OFFSET 2208988800ULL

#define RETRY_SEC        10
#define NTP_RESYNC_SEC  1800

#define MARGIN_X 24
#define MARGIN_Y 24
#define MAX_BUFFERS 16

/* The PS4 kernel is FreeBSD: force its socket option values. */
#undef SOL_SOCKET
#undef SO_RCVTIMEO
#undef SO_SNDTIMEO
#define SOL_SOCKET  0xffff
#define SO_SNDTIMEO 0x1005
#define SO_RCVTIMEO 0x1006

/* -------------------------------------------------------------------------- */
/* Shared clock state                                                         */
/* -------------------------------------------------------------------------- */

static volatile int g_running = 1;
static volatile int g_clock_visible = 0; /* default off; R1+L1 toggles */
static volatile int g_prev_r1l1 = 0;
static volatile int64_t g_time_offset = 0; /* UTC minus process uptime, seconds */
static volatile int64_t g_tz_offset_sec = 0; /* system timezone offset, seconds */
static volatile int g_have_time = 0;

static OrbisPthread g_time_th;
static OrbisPthread g_draw_th;
static OrbisPthread g_pad_th;
static int g_time_started = 0;
static int g_draw_started = 0;
static int g_pad_started = 0;

/* Display buffers captured from the game (guarded by g_lock) */
static OrbisPthreadMutex g_lock;
static void *g_buf[MAX_BUFFERS];
static int g_buf_group[MAX_BUFFERS];
static OrbisVideoOutBufferAttribute g_attr;
static int g_video_handle = -1;

/* -------------------------------------------------------------------------- */
/* Bitmap font (5x7, bit0 = top row)                                          */
/* -------------------------------------------------------------------------- */

#define FONT_W 5
#define FONT_H 7
#define FONT_SPACING 1

static const uint8_t g_font[128][FONT_W] = {
    [' '] = { 0x00, 0x00, 0x00, 0x00, 0x00 },
    ['0'] = { 0x3E, 0x51, 0x49, 0x45, 0x3E },
    ['1'] = { 0x00, 0x42, 0x7F, 0x40, 0x00 },
    ['2'] = { 0x42, 0x61, 0x51, 0x49, 0x46 },
    ['3'] = { 0x21, 0x41, 0x45, 0x4B, 0x31 },
    ['4'] = { 0x18, 0x14, 0x12, 0x7F, 0x10 },
    ['5'] = { 0x27, 0x45, 0x45, 0x45, 0x39 },
    ['6'] = { 0x3C, 0x4A, 0x49, 0x49, 0x30 },
    ['7'] = { 0x01, 0x71, 0x09, 0x05, 0x03 },
    ['8'] = { 0x36, 0x49, 0x49, 0x49, 0x36 },
    ['9'] = { 0x06, 0x49, 0x49, 0x29, 0x1E },
    [':'] = { 0x00, 0x36, 0x36, 0x00, 0x00 },
    ['-'] = { 0x08, 0x08, 0x08, 0x08, 0x08 },
    ['?'] = { 0x02, 0x01, 0x51, 0x09, 0x06 },
    ['A'] = { 0x7E, 0x11, 0x11, 0x11, 0x7E },
    ['B'] = { 0x7F, 0x49, 0x49, 0x49, 0x36 },
    ['C'] = { 0x3E, 0x41, 0x41, 0x41, 0x22 },
    ['D'] = { 0x7F, 0x41, 0x41, 0x22, 0x1C },
    ['E'] = { 0x7F, 0x49, 0x49, 0x49, 0x41 },
    ['F'] = { 0x7F, 0x09, 0x09, 0x09, 0x01 },
    ['G'] = { 0x3E, 0x41, 0x49, 0x49, 0x7A },
    ['H'] = { 0x7F, 0x08, 0x08, 0x08, 0x7F },
    ['I'] = { 0x00, 0x41, 0x7F, 0x41, 0x00 },
    ['J'] = { 0x20, 0x40, 0x41, 0x3F, 0x01 },
    ['K'] = { 0x7F, 0x08, 0x14, 0x22, 0x41 },
    ['L'] = { 0x7F, 0x40, 0x40, 0x40, 0x40 },
    ['M'] = { 0x7F, 0x02, 0x0C, 0x02, 0x7F },
    ['N'] = { 0x7F, 0x04, 0x08, 0x10, 0x7F },
    ['O'] = { 0x3E, 0x41, 0x41, 0x41, 0x3E },
    ['P'] = { 0x7F, 0x09, 0x09, 0x09, 0x06 },
    ['Q'] = { 0x3E, 0x41, 0x51, 0x21, 0x5E },
    ['R'] = { 0x7F, 0x09, 0x19, 0x29, 0x46 },
    ['S'] = { 0x46, 0x49, 0x49, 0x49, 0x31 },
    ['T'] = { 0x01, 0x01, 0x7F, 0x01, 0x01 },
    ['U'] = { 0x3F, 0x40, 0x40, 0x40, 0x3F },
    ['V'] = { 0x1F, 0x20, 0x40, 0x20, 0x1F },
    ['W'] = { 0x3F, 0x40, 0x38, 0x40, 0x3F },
    ['X'] = { 0x63, 0x14, 0x08, 0x14, 0x63 },
    ['Y'] = { 0x07, 0x08, 0x70, 0x08, 0x07 },
    ['Z'] = { 0x61, 0x51, 0x49, 0x45, 0x43 },
};

/* -------------------------------------------------------------------------- */
/* Drawing                                                                    */
/* -------------------------------------------------------------------------- */

/* Byte offset of pixel (x, y) in the base-PS4 tiled display layout
 * (Display2DThin, 32bpp: 8 pipes, 16 banks, 128x64 macro tile).
 * Math follows shadPS4's host_shaders/tiling.comp. */
static size_t tiled_offset(uint32_t x, uint32_t y, uint32_t pitch)
{
    uint32_t pixel = (x & 1) | (x & 2) | ((y & 1) << 2) | ((x & 4) << 1) |
                     ((y & 2) << 3) | ((y & 4) << 3);
    uint32_t total = ((y / 64) * (pitch / 128) + x / 128) * 256 + pixel * 4;

    uint32_t tx = x / 8, ty = y / 8;
    uint32_t pipe = ((tx ^ ty ^ (tx >> 1)) & 1) |
                    ((((tx >> 1) ^ (ty >> 1)) & 1) << 1) |
                    ((((tx >> 2) ^ (ty >> 2)) & 1) << 2);

    uint32_t bx = x / 64;
    uint32_t bank = ((bx ^ (ty >> 3)) & 1) |
                    ((((bx >> 1) ^ (ty >> 2) ^ (ty >> 3)) & 1) << 1) |
                    ((((bx >> 2) ^ (ty >> 1)) & 1) << 2) |
                    ((((bx >> 3) ^ ty) & 1) << 3);

    return (size_t)(total & 0xFF) | ((size_t)pipe << 8) | ((size_t)bank << 11) |
           ((size_t)(total >> 8) << 15);
}

static uint32_t buffer_pitch(const OrbisVideoOutBufferAttribute *a)
{
    uint32_t pitch = a->pixelPitch ? a->pixelPitch : a->width;
    if (a->tmode == ORBIS_VIDEO_OUT_TILING_MODE_TILE) pitch = (pitch + 127) & ~127u;
    return pitch;
}

static int text_scale(uint32_t width)
{
    return width >= 640 ? (int)(width / 640) : 1;
}

/* Makes sure the CPU may write the rows we draw on. Without this, a buffer
 * mapped GPU-only would crash the game on the first pixel. */
static int make_writable(void *buf, const OrbisVideoOutBufferAttribute *a)
{
    uint32_t rows = MARGIN_Y + (FONT_H + 2) * text_scale(a->width);
    rows = (rows + 63) & ~63u;

    uintptr_t addr = (uintptr_t)buf;
    uintptr_t last = addr + (size_t)buffer_pitch(a) * rows * 4;

    while (addr < last) {
        void *start = NULL, *end = NULL;
        int32_t prot = 0;
        if (sceKernelQueryMemoryProtection((void *)addr, &start, &end, &prot) != 0)
            return -1;
        uintptr_t stop = (uintptr_t)end < last ? (uintptr_t)end : last;
        if (stop <= addr) return -1;
        if (!(prot & 0x02)) {
            uintptr_t page = addr & ~(uintptr_t)0x3FFF;
            if (sceKernelMprotect((void *)page, stop - page, prot | 0x02) != 0)
                return -1;
        }
        addr = stop;
    }
    return 0;
}

static void draw_clock(void *buf, const OrbisVideoOutBufferAttribute *a)
{
    if (!g_clock_visible) return;

    char text[64];
    if (g_have_time) {
        time_t now = (time_t)(g_time_offset + (int64_t)(sceKernelGetProcessTime() / 1000000));
        now += g_tz_offset_sec; /* apply system timezone offset */
        int total_seconds = (int)(now % 86400);
        if (total_seconds < 0) total_seconds += 86400;
        snprintf(text, sizeof(text), "%02d:%02d:%02d",
                 total_seconds / 3600, (total_seconds / 60) % 60, total_seconds % 60);
    } else {
        snprintf(text, sizeof(text), "--:--:--");
    }

    int scale = text_scale(a->width);
    int cell = FONT_W + FONT_SPACING;
    int box_w = ((int)strlen(text) * cell + 1) * scale;
    int box_h = (FONT_H + 2) * scale;
    int x0 = (int)a->width - box_w - MARGIN_X;
    if (x0 < 0 || MARGIN_Y + box_h > (int)a->height) return;

    uint32_t pitch = buffer_pitch(a);
    for (int by = 0; by < box_h; by++) {
        for (int bx = 0; bx < box_w; bx++) {
            /* position inside the text, in font pixels (1px border) */
            int fx = bx / scale - 1;
            int fy = by / scale - 1;
            uint32_t color = 0xC0000000; /* black in 8 and 10 bit formats */
            if (fx >= 0 && fy >= 0 && fy < FONT_H && fx % cell < FONT_W &&
                fx / cell < (int)strlen(text)) {
                unsigned char ch = (unsigned char)text[fx / cell];
                if (ch < 128 && (g_font[ch][fx % cell] & (1u << fy)))
                    color = 0xFFFFFFFF; /* white */
            }
            uint32_t px = (uint32_t)(x0 + bx), py = (uint32_t)(MARGIN_Y + by);
            size_t off = a->tmode == ORBIS_VIDEO_OUT_TILING_MODE_LINEAR
                             ? ((size_t)py * pitch + px) * 4
                             : tiled_offset(px, py, pitch);
            *(volatile uint32_t *)((uint8_t *)buf + off) = color;
        }
    }
    __asm__ volatile("sfence" ::: "memory"); /* flush write-combined memory */
}

/* -------------------------------------------------------------------------- */
/* VideoOut hooks                                                             */
/* -------------------------------------------------------------------------- */

HOOK_INIT(sceVideoOutRegisterBuffers);
HOOK_INIT(sceVideoOutUnregisterBuffers);

static int32_t sceVideoOutRegisterBuffers_hook(
    int32_t handle, int32_t startIndex, void *const *addresses,
    int32_t bufferNum, const OrbisVideoOutBufferAttribute *attribute)
{
    int32_t ret = HOOK_CONTINUE(sceVideoOutRegisterBuffers,
        int32_t(*)(int32_t, int32_t, void *const *, int32_t,
                   const OrbisVideoOutBufferAttribute *),
        handle, startIndex, addresses, bufferNum, attribute);

    /* ret is the buffer group index; ignore failures and small side screens */
    if (ret < 0 || !addresses || !attribute || attribute->width < 1280)
        return ret;

    uint32_t format = (uint32_t)attribute->format;
    const char *problem = NULL;
    if ((format >> 24) != 0x80 && (format >> 24) != 0x88)
        problem = "Clock: unsupported pixel format 0x%08x";
    else if (attribute->tmode == ORBIS_VIDEO_OUT_TILING_MODE_TILE &&
             sceKernelIsNeoMode())
        problem = "Clock: PS4 Pro mode tiling not supported (format 0x%08x)";

    int failed = 0;
    scePthreadMutexLock(&g_lock);
    g_video_handle = handle;
    g_attr = *attribute;
    for (int i = 0; i < bufferNum; i++) {
        int idx = startIndex + i;
        if (idx < 0 || idx >= MAX_BUFFERS) continue;
        g_buf[idx] = NULL;
        g_buf_group[idx] = ret;
        if (problem) continue;
        if (make_writable(addresses[i], attribute) == 0) g_buf[idx] = addresses[i];
        else failed = 1;
    }
    scePthreadMutexUnlock(&g_lock);

    if (problem) Notify(TEX_ICON_SYSTEM, problem, format);
    else if (failed) Notify(TEX_ICON_SYSTEM, "Clock: cannot write to video buffer");
    else Notify(TEX_ICON_SYSTEM, "Clock: got video buffers %ux%u %s",
                attribute->width, attribute->height,
                attribute->tmode ? "linear" : "tiled");
    return ret;
}

static int32_t sceVideoOutUnregisterBuffers_hook(int32_t handle, int32_t group)
{
    scePthreadMutexLock(&g_lock);
    if (handle == g_video_handle) {
        for (int i = 0; i < MAX_BUFFERS; i++)
            if (g_buf_group[i] == group) g_buf[i] = NULL;
    }
    scePthreadMutexUnlock(&g_lock);

    return HOOK_CONTINUE(sceVideoOutUnregisterBuffers,
        int32_t(*)(int32_t, int32_t), handle, group);
}

static void *draw_thread(void *arg)
{
    (void)arg;
    int announced = 0, warned = 0;
    uint64_t began = sceKernelGetProcessTime();

    while (g_running) {
        int handle = g_video_handle;
        if (handle < 0) {
            if (!warned && sceKernelGetProcessTime() - began > 30000000ULL) {
                Notify(TEX_ICON_SYSTEM, "Clock: game registered no video buffers");
                warned = 1;
            }
            sceKernelUsleep(100000);
            continue;
        }

        /* OpenOrbis declares this without a prototype, hence the cast */
        if (((int32_t(*)(int32_t))sceVideoOutWaitVblank)(handle) != 0)
            sceKernelUsleep(16000);

        OrbisVideoOutFlipStatus status;
        memset(&status, 0, sizeof(status));
        if (sceVideoOutGetFlipStatus(handle, &status) != 0) continue;

        int drew = 0;
        scePthreadMutexLock(&g_lock);
        int cur = status.currentBuffer;
        if (cur >= 0 && cur < MAX_BUFFERS && g_buf[cur]) {
            draw_clock(g_buf[cur], &g_attr);
            drew = 1;
        }
        scePthreadMutexUnlock(&g_lock);

        if (drew && !announced) {
            Notify(TEX_ICON_SYSTEM, "Clock: rendering started");
            announced = 1;
        }
    }

    scePthreadExit(NULL);
    return NULL;
}

/* -------------------------------------------------------------------------- */
/* Pad input thread (R1+L1 toggles clock visibility)                          */
/* -------------------------------------------------------------------------- */

static int32_t pad_open_handle(void)
{
    int32_t padHandle = 0;
    int32_t userID = 0;
    OrbisUserServiceInitializeParams param;
    param.priority = ORBIS_KERNEL_PRIO_FIFO_LOWEST;
    if (sceUserServiceInitialize(&param) < 0) return 0;
    if (sceUserServiceGetInitialUser(&userID) < 0) return 0;
    padHandle = scePadOpen(userID, 0, 0, 0);
    if (padHandle == ORBIS_PAD_ERROR_ALREADY_OPENED)
        padHandle = scePadGetHandle(userID, 0, 0);
    if (padHandle < 0) padHandle = 0;
    return padHandle;
}

static void *pad_thread(void *arg)
{
    (void)arg;
    final_printf("[clock] pad thread started\n");

    if (scePadInit() < 0) {
        final_printf("[clock] scePadInit failed\n");
        scePthreadExit(NULL);
        return NULL;
    }

    int32_t padHandle = pad_open_handle();
    if (padHandle <= 0) {
        final_printf("[clock] could not open pad handle\n");
        scePthreadExit(NULL);
        return NULL;
    }

    OrbisPadData pData;
    while (g_running) {
        int32_t ret = scePadReadState(padHandle, &pData);
        if (ret == 0 && pData.connected) {
            int r1l1 = (pData.buttons & ORBIS_PAD_BUTTON_R1) &&
                       (pData.buttons & ORBIS_PAD_BUTTON_L1);
            if (r1l1 && !g_prev_r1l1) {
                /* Rising edge: toggle */
                g_clock_visible = !g_clock_visible;
                final_printf("[clock] R1+L1: clock %s\n",
                             g_clock_visible ? "ON" : "OFF");
                NotifyStatic(TEX_ICON_SYSTEM,
                             g_clock_visible ? "Clock ON" : "Clock OFF");
            }
            g_prev_r1l1 = r1l1;
        }
        sceKernelUsleep(50000); /* 50 ms poll */
    }

    scePthreadExit(NULL);
    return NULL;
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

    uint8_t *qname = query;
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
            memcpy(&addr->s_addr, resp + off, 4); /* already network order */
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

/* -------------------------------------------------------------------------- */
/* Timekeeping thread                                                         */
/* -------------------------------------------------------------------------- */

static void *time_thread(void *arg)
{
    (void)arg;
    final_printf("[clock] time thread started\n");
    int warned = 0;

    while (g_running) {
        time_t t = 0;
        int ok = ntp_fetch(NTP_SERVER, &t) == 0;
        if (ok) {
            g_time_offset = (int64_t)t - (int64_t)(sceKernelGetProcessTime() / 1000000);
            if (!g_have_time) {
                Notify(TEX_ICON_SYSTEM, "Clock: fetched time %02d:%02d:%02d UTC",
                       (int)((t / 3600) % 24), (int)((t / 60) % 60), (int)(t % 60));
            }
            g_have_time = 1;
        } else if (!g_have_time && !warned) {
            Notify(TEX_ICON_SYSTEM, "Clock: time fetch failed, retrying");
            warned = 1;
        }

        /* short naps so unload does not wait for the whole interval */
        int wait = g_have_time ? NTP_RESYNC_SEC : RETRY_SEC;
        for (int i = 0; i < wait * 5 && g_running; i++)
            sceKernelUsleep(200000);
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

    /* Load SystemService to read the console's timezone offset */
    int sr = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
    if (sr != 0) {
        final_printf("[clock] load SYSTEM_SERVICE = 0x%08x\n", sr);
    } else {
        int32_t tz_min = 0;
        if (sceSystemServiceParamGetInt(ORBIS_SYSTEM_SERVICE_PARAM_ID_TIME_ZONE, &tz_min) == 0) {
            g_tz_offset_sec = (int64_t)tz_min * 60;
            final_printf("[clock] timezone offset: %d min (%lld sec)\n",
                         tz_min, (long long)g_tz_offset_sec);
        } else {
            final_printf("[clock] could not read timezone offset, using UTC\n");
        }
    }

    /* Load Pad sysmodule for R1+L1 toggle */
    int pr = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_PAD);
    if (pr != 0) {
        final_printf("[clock] load PAD = 0x%08x\n", pr);
    }

    g_running = 1;

    scePthreadMutexInit(&g_lock, NULL, "clock_lock");

    /* Hook first: games register their buffers early in startup */
    HOOK32(sceVideoOutRegisterBuffers);
    HOOK32(sceVideoOutUnregisterBuffers);

    /* Notification includes version so user can tell it's the updated build */
    char msg[128];
    snprintf(msg, sizeof(msg), "Clock v%d.%02d loaded",
             (g_pluginVersion >> 8) & 0xFF, g_pluginVersion & 0xFF);
    NotifyStatic(TEX_ICON_SYSTEM, msg);

    g_time_started = scePthreadCreate(&g_time_th, NULL, time_thread, NULL,
                                      "clock_time_thread") == 0;
    g_draw_started = scePthreadCreate(&g_draw_th, NULL, draw_thread, NULL,
                                      "clock_draw_thread") == 0;
    g_pad_started = scePthreadCreate(&g_pad_th, NULL, pad_thread, NULL,
                                     "clock_pad_thread") == 0;
    if (!g_time_started || !g_draw_started || !g_pad_started)
        NotifyStatic(TEX_ICON_SYSTEM, "Clock: failed to start threads");

    final_printf("[clock] plugin_load complete\n");
    return 0;
}

s32 attr_public plugin_unload(s32 argc, const char *argv[])
{
    (void)argc;
    (void)argv;

    g_running = 0;
    if (g_draw_started) scePthreadJoin(g_draw_th, NULL);
    if (g_time_started) scePthreadJoin(g_time_th, NULL);
    if (g_pad_started) scePthreadJoin(g_pad_th, NULL);
    UNHOOK(sceVideoOutRegisterBuffers);
    UNHOOK(sceVideoOutUnregisterBuffers);
    scePthreadMutexDestroy(&g_lock);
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
