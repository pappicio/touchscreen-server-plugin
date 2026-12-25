/*
 * A small VNC server for the touchscreen, spoken over a WebSocket.
 *
 * Written from the public specifications, without code of any VNC program:
 *   RFC 6143  The Remote Framebuffer Protocol (RFB 3.8, Raw and ZRLE encodings)
 *   RFC 6455  The WebSocket Protocol
 *   RFC 3174  SHA-1, for the WebSocket handshake
 *
 * The viewer asks for an update when it has drawn the one before (RFC 6143, 1).
 * The screen is looked at in tiles of 64x64; the ones that differ from what this
 * viewer has are sent as ZRLE rectangles.  The panel is mounted turned: viewers
 * get it upright, so view x = panel height - 1 - panel y, view y = panel x.
 */
#define _GNU_SOURCE
#include "rfb.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "zlib.h"

#define TILE 64            /* ZRLE's own tile size (RFC 6143, 7.7.6) */
#define LOOK_MS 100        /* at least between two looks at the screen */
#define IDLE_PARTS 4       /* rest four times as long as the work took: 20% of a core */
#define HOLD_MS 100        /* a tap lasts at least this long, */
#define APART_MS 60        /* with this much before the next: the screens look every 30 ms */
#define TOUCHES 64         /* that can wait for that */
#define LIGHT_MS 500       /* between two looks at the backlight */
#define FINGER_MS 4000     /* a finger nobody confirms is lifted */
#define PING_MS 20000
#define GONE_MS 60000      /* not a word for this long */
#define ENC_RAW 0
#ifndef LIGHT_DIR
#define LIGHT_DIR "/sys/class/backlight"
#endif
#define ENC_ZRLE 16
#define ENC_LIGHT 0x4F435331 /* ours: "asleep" and "awake" as ServerCutText */

enum stage { VERSION, SECURITY, INIT, RUNNING };

struct buf {
    unsigned char *p;
    size_t len, cap;
};

struct viewer {
    int sock;
    volatile sig_atomic_t *stop;
    enum stage stage;

    unsigned char ws[2048]; /* what came, still in WebSocket frames */
    size_t ws_len;
    unsigned char msg[4096]; /* the RFB bytes taken out of them */
    size_t msg_len;
    uint32_t skip; /* bytes of clipboard text to ignore */
    int64_t heard;

    int wants, zrle;
    int at_r, at_g, at_b; /* which byte of a pixel each colour is */

    int fb, pw, ph, line; /* the panel, and bytes per line */
    int cols, bands;
    uint64_t *sums; /* of each tile as the viewer has it; 0: it has none */
    unsigned char *band;
    struct buf out, tile;
    z_stream z;

    int touch;
    int down;         /* as the viewer says */
    int64_t touched;
    int pressed;      /* as the screen was told */
    int64_t changed;  /* when that was */
    struct { int down, x, y; } queue[TOUCHES];
    int queued;

    int tell_light, light; /* light: 1 on, 0 off, -1 not told yet */
    int64_t light_looked;
};

static int64_t ms_now(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static uint32_t left_turn(uint32_t v, int n)
{
    return v << n | v >> (32 - n);
}

/* ---------------- growing buffers ---------------- */

static unsigned char *room(struct buf *b, size_t more)
{
    if (b->len + more > b->cap) {
        size_t cap = b->len + more + 8192;
        unsigned char *p = realloc(b->p, cap);
        if (!p)
            return NULL;
        b->p = p;
        b->cap = cap;
    }
    return b->p + b->len;
}

static void be16(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

static void be32(unsigned char *p, uint32_t v)
{
    be16(p, v >> 16);
    be16(p + 2, v & 0xFFFF);
}

/* ---------------- WebSocket (RFC 6455) ---------------- */

/* SHA-1 of a text of at most 119 bytes: two blocks. */
static void sha1_short(const char *text, unsigned char out[20])
{
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    unsigned char m[128] = {0};
    size_t len = strlen(text), size = len < 56 ? 64 : 128, at;
    int i;

    memcpy(m, text, len);
    m[len] = 0x80;
    be16(m + size - 2, (unsigned)(len * 8));
    for (at = 0; at < size; at += 64) {
        uint32_t w[80], a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (i = 0; i < 80; i++) {
            const unsigned char *p = m + at + 4 * i;
            uint32_t f, t;
            w[i] = i < 16 ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
                          : left_turn(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
            if (i < 20)
                f = ((b & c) | (~b & d)) + 0x5A827999;
            else if (i < 40)
                f = (b ^ c ^ d) + 0x6ED9EBA1;
            else if (i < 60)
                f = ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDC;
            else
                f = (b ^ c ^ d) + 0xCA62C1D6;
            t = left_turn(a, 5) + f + e + w[i];
            e = d;
            d = c;
            c = left_turn(b, 30);
            b = a;
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    for (i = 0; i < 5; i++)
        be32(out + 4 * i, h[i]);
}

static void base64_20(const unsigned char in[20], char out[29])
{
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    unsigned bits = 0, have = 0;
    int i, o = 0;

    for (i = 0; i < 20; i++) {
        bits = bits << 8 | in[i];
        for (have += 8; have >= 6; have -= 6)
            out[o++] = digits[bits >> (have - 6) & 63];
    }
    out[o++] = digits[bits << (6 - have) & 63];
    out[o++] = '=';
    out[o] = 0;
}

static int http_header(const char *req, const char *name, char *out, size_t size)
{
    size_t name_len = strlen(name), len;
    const char *p = req;

    while ((p = strchr(p, '\n'))) {
        p++;
        if (strncasecmp(p, name, name_len) || p[name_len] != ':')
            continue;
        p += name_len + 1;
        p += strspn(p, " \t");
        len = strcspn(p, "\r\n");
        while (len && strchr(" \t", p[len - 1]))
            len--;
        if (len >= size)
            return -1;
        memcpy(out, p, len);
        out[len] = 0;
        return 0;
    }
    return -1;
}

int rfb_same_origin(const char *req)
{
    char origin[300], host[256], *p;

    if (http_header(req, "Origin", origin, sizeof(origin)))
        return strcasestr(req, "\norigin:") == NULL;
    return !http_header(req, "Host", host, sizeof(host)) && (p = strstr(origin, "://")) && !strcasecmp(p + 3, host);
}

static int send_all(struct viewer *v, const unsigned char *p, size_t len)
{
    while (len) {
        ssize_t n = send(v->sock, p, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR && !*v->stop)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int ws_send(struct viewer *v, int op, const void *data, size_t len)
{
    unsigned char head[10] = {(unsigned char)(0x80 | op)};
    size_t n = 2;

    if (len < 126) {
        head[1] = (unsigned char)len;
    } else if (len < 65536) {
        head[1] = 126;
        be16(head + 2, (unsigned)len);
        n = 4;
    } else {
        head[1] = 127;
        be32(head + 6, (uint32_t)len);
        n = 10;
    }
    return send_all(v, head, n) || send_all(v, data, len) ? -1 : 0;
}

/* ---------------- touch ---------------- */

static int touch_send(struct viewer *v, const int (*list)[3], int n)
{
    struct { /* struct input_event of the printer's 32 bit kernel */
        int32_t sec, usec;
        uint16_t type, code;
        int32_t value;
    } e[8];
    ssize_t size = (ssize_t)((size_t)n * sizeof(e[0]));
    int i;

    memset(e, 0, sizeof(e));
    for (i = 0; i < n; i++) {
        e[i].type = (uint16_t)list[i][0];
        e[i].code = (uint16_t)list[i][1];
        e[i].value = list[i][2];
    }
    return write(v->touch, e, (size_t)size) == size ? 0 : -1;
}

/* What waits, as soon as the screen can have seen what was before: a tap whose
 * down and up come together (a slow network) would not be seen at all. */
static int touch_pump(struct viewer *v)
{
    while (v->queued) {
        int down = v->queue[0].down, x = v->queue[0].x, y = v->queue[0].y;
        int64_t now = ms_now(CLOCK_MONOTONIC);
        if (down != v->pressed) {
            if (now - v->changed < (v->pressed ? HOLD_MS : APART_MS))
                return 0;
            v->changed = now;
        }
        if (down) {
            int px = y < v->pw ? y : v->pw - 1, py = x < v->ph ? v->ph - 1 - x : 0, was = v->pressed;
            /* the events are the ones of /tap and /swipe */
            const int list[][3] = {{1, 330, 1}, {3, 53, px}, {3, 54, py}, {3, 48, 20}, {3, 50, 20}, {3, 57, 0}, {0, 2, 0}, {0, 0, 0}};
            if (touch_send(v, list + was, 8 - was))
                return -1;
        } else if (v->pressed) {
            static const int list[][3] = {{1, 330, 0}, {0, 2, 0}, {0, 0, 0}};
            if (touch_send(v, list, 3))
                return -1;
        }
        v->pressed = down;
        memmove(v->queue, v->queue + 1, (size_t)--v->queued * sizeof(v->queue[0]));
    }
    return 0;
}

/* How long until touch_pump has something to do. */
static int64_t touch_wait(const struct viewer *v)
{
    if (!v->queued)
        return 1000;
    return v->changed + (v->pressed ? HOLD_MS : APART_MS) - ms_now(CLOCK_MONOTONIC);
}

static int touch_put(struct viewer *v, int down, int x, int y)
{
    int n = v->queued;

    if (down && n > 1 && v->queue[n - 1].down && v->queue[n - 2].down)
        n--; /* a move on top of a move: only the last place counts */
    if (n >= TOUCHES - down) /* the last place is for lifting */
        return 0;
    v->queue[n].down = down;
    v->queue[n].x = x;
    v->queue[n].y = y;
    v->queued = n + 1;
    return touch_pump(v);
}

static int touch_up(struct viewer *v)
{
    if (!v->down)
        return 0;
    v->down = 0;
    return touch_put(v, 0, 0, 0);
}

/* At a place of the view. */
static int touch_down(struct viewer *v, int x, int y)
{
    v->down = 1;
    v->touched = ms_now(CLOCK_MONOTONIC);
    return touch_put(v, 1, x, y);
}

/* The viewer goes: what waits is done, and the finger lifted. */
static void touch_end(struct viewer *v)
{
    touch_up(v);
    while (v->queued) {
        int64_t ms = touch_wait(v);
        if (ms > 0)
            usleep((useconds_t)ms * 1000);
        if (touch_pump(v))
            return;
    }
}

/* ---------------- backlight ---------------- */

/* 0 when it is off: the screen sleeps, and the next touch only wakes it. */
static int backlight(void)
{
    static char path[300];
    char text[16];
    int on = 1;
    FILE *f;

    if (!*path) {
        DIR *d = opendir(LIGHT_DIR);
        struct dirent *e;
        while (d && (e = readdir(d)))
            if (*e->d_name != '.')
                snprintf(path, sizeof(path), LIGHT_DIR "/%.200s/brightness", e->d_name);
        if (d)
            closedir(d);
    }
    if (*path && (f = fopen(path, "r"))) {
        if (fgets(text, sizeof(text), f))
            on = atoi(text) != 0;
        fclose(f);
    }
    return on;
}

/* Tells the viewer when that changes. */
static int light(struct viewer *v)
{
    unsigned char m[8 + 6] = {3};
    int64_t now = ms_now(CLOCK_MONOTONIC);
    int on;

    if (!v->tell_light || now - v->light_looked < LIGHT_MS)
        return 0;
    v->light_looked = now;
    if ((on = backlight()) == v->light)
        return 0;
    v->light = on;
    m[7] = on ? 5 : 6;
    memcpy(m + 8, on ? "awake" : "asleep", m[7]);
    return ws_send(v, 2, m, (size_t)8 + m[7]);
}

/* ---------------- what the viewer says (RFC 6143, 7.1 to 7.5) ---------------- */

static int server_init(struct viewer *v)
{
    static const char name[] = "Creator 5";
    unsigned char m[24 + sizeof(name) - 1] = {0};

    be16(m, (unsigned)v->ph);
    be16(m + 2, (unsigned)v->pw);
    m[4] = 32; /* bits per pixel */
    m[5] = 24; /* depth */
    m[7] = 1;  /* true colour */
    be16(m + 8, 255);
    be16(m + 10, 255);
    be16(m + 12, 255);
    m[14] = 16; /* red, green and blue shift */
    m[15] = 8;
    m[16] = 0;
    be32(m + 20, sizeof(name) - 1);
    memcpy(m + 24, name, sizeof(name) - 1);
    return ws_send(v, 2, m, sizeof(m));
}

static int pixel_format(struct viewer *v, const unsigned char *f)
{
    static const unsigned char max[] = {0, 255, 0, 255, 0, 255};
    int r = f[10], g = f[11], b = f[12];

    if (f[0] != 32 || f[1] != 24 || f[2] || !f[3] || memcmp(f + 4, max, 6) || r % 8 || g % 8 || b % 8 || r > 16 ||
        g > 16 || b > 16 || r == g || g == b || r == b) {
        fprintf(stderr, "viewer wants a pixel format other than 24 bit colour\n");
        return -1;
    }
    v->at_r = r / 8;
    v->at_g = g / 8;
    v->at_b = b / 8;
    memset(v->sums, 0, (size_t)(v->cols * v->bands) * sizeof(*v->sums));
    return 0;
}

/* Handles the first message in m: how long it was, 0 when more has to come, -1. */
static int one_message(struct viewer *v, const unsigned char *m, size_t len)
{
    static const unsigned char none_only[] = {1, 1}, fine[4] = {0};
    size_t i, n;

    switch (v->stage) {
    case VERSION:
        if (len < 12)
            return 0;
        if (memcmp(m, "RFB 003.008\n", 12))
            return -1;
        v->stage = SECURITY;
        return ws_send(v, 2, none_only, 2) ? -1 : 12;
    case SECURITY:
        if (!len)
            return 0;
        v->stage = INIT;
        return m[0] != 1 || ws_send(v, 2, fine, 4) ? -1 : 1;
    case INIT:
        if (!len)
            return 0;
        v->stage = RUNNING;
        return server_init(v) ? -1 : 1;
    default:
        break;
    }
    if (!len)
        return 0;
    switch (m[0]) {
    case 0: /* SetPixelFormat */
        return len < 20 ? 0 : pixel_format(v, m + 4) ? -1 : 20;
    case 2: /* SetEncodings */
        if (len < 4 || len < (n = 4 + 4 * (size_t)(m[2] << 8 | m[3])))
            return len >= 4 && (m[2] << 8 | m[3]) > 1000 ? -1 : 0;
        v->zrle = 0;
        v->tell_light = 0;
        for (i = 4; i < n; i += 4) {
            uint32_t e = (uint32_t)m[i] << 24 | (uint32_t)m[i + 1] << 16 | (uint32_t)m[i + 2] << 8 | m[i + 3];
            v->zrle |= e == ENC_ZRLE;
            v->tell_light |= e == ENC_LIGHT;
        }
        v->light = -1;
        return (int)n;
    case 3: /* FramebufferUpdateRequest */
        if (len < 10)
            return 0;
        if (!m[1]) /* not incremental: it has nothing */
            memset(v->sums, 0, (size_t)(v->cols * v->bands) * sizeof(*v->sums));
        v->wants = 1;
        return 10;
    case 4: /* KeyEvent: there is no keyboard */
        return len < 8 ? 0 : 8;
    case 5: /* PointerEvent: left or right button is the finger */
        if (len < 6)
            return 0;
        return (m[1] & 5 ? touch_down(v, m[2] << 8 | m[3], m[4] << 8 | m[5]) : touch_up(v)) ? -1 : 6;
    case 6: /* ClientCutText */
        if (len < 8)
            return 0;
        v->skip = (uint32_t)m[4] << 24 | (uint32_t)m[5] << 16 | (uint32_t)m[6] << 8 | m[7];
        return v->skip > 1 << 20 ? -1 : 8;
    }
    return -1;
}

static int messages(struct viewer *v)
{
    size_t at = 0;
    int n = 0;

    for (;;) {
        size_t drop = v->msg_len - at < v->skip ? v->msg_len - at : v->skip;
        v->skip -= (uint32_t)drop;
        at += drop;
        if (v->skip || (n = one_message(v, v->msg + at, v->msg_len - at)) <= 0)
            break;
        at += (size_t)n;
    }
    v->msg_len -= at;
    memmove(v->msg, v->msg + at, v->msg_len);
    return n < 0 || v->msg_len == sizeof(v->msg) ? -1 : 0;
}

/* Takes the whole frames out of v->ws. */
static int frames(struct viewer *v)
{
    for (;;) {
        unsigned char *f = v->ws, *data;
        size_t head = 6, len, i;
        int op;

        if (v->ws_len < 2)
            return 0;
        op = f[0] & 15;
        len = f[1] & 127;
        if (!(f[1] & 128) || len == 127)
            return -1; /* not masked, or far too long */
        if (len == 126) {
            if (v->ws_len < 4)
                return 0;
            head = 8;
            len = (size_t)(f[2] << 8 | f[3]);
        }
        if (head + len > sizeof(v->ws))
            return -1;
        if (v->ws_len < head + len)
            return 0;
        data = f + head;
        for (i = 0; i < len; i++)
            data[i] ^= data[(int)(i & 3) - 4];
        if (op == 8) {
            ws_send(v, 8, data, len < 2 ? 0 : 2);
            return -1;
        }
        if (op == 9 && ws_send(v, 10, data, len > 125 ? 125 : len))
            return -1;
        if (op == 2 || op == 0) {
            if (v->msg_len + len > sizeof(v->msg))
                return -1;
            memcpy(v->msg + v->msg_len, data, len);
            v->msg_len += len;
            if (messages(v))
                return -1;
        }
        v->ws_len -= head + len;
        memmove(f, f + head + len, v->ws_len);
    }
}

/* Waits up to ms for the viewer to say something, and does it. -1: it is gone. */
static int hear(struct viewer *v, int64_t ms)
{
    struct pollfd p = {.fd = v->sock, .events = POLLIN};
    int r = poll(&p, 1, ms < 0 ? 0 : (int)ms);
    ssize_t n;

    if (*v->stop || (r < 0 && errno != EINTR))
        return -1;
    if (r <= 0)
        return 0;
    n = recv(v->sock, v->ws + v->ws_len, sizeof(v->ws) - v->ws_len, MSG_DONTWAIT);
    if (n < 0)
        return errno == EINTR || errno == EAGAIN ? 0 : -1;
    if (!n)
        return -1;
    v->ws_len += (size_t)n;
    v->heard = ms_now(CLOCK_MONOTONIC);
    return frames(v);
}

/* ---------------- ZRLE (RFC 6143, 7.7.5 and 7.7.6) ---------------- */

static unsigned char *put_colour(const struct viewer *v, unsigned char *o, uint32_t c)
{
    o[v->at_r] = (unsigned char)(c >> 16);
    o[v->at_g] = (unsigned char)(c >> 8);
    o[v->at_b] = (unsigned char)c;
    return o + 3;
}

/* The place of colour c in the palette, added when new; -1 when it is full (127). */
static int colour_index(uint32_t *pal, int *count, unsigned char hash[256], uint32_t c)
{
    unsigned h = (c * 0x9E3779B1u) >> 24;

    while (hash[h]) {
        if (pal[hash[h] - 1] == c)
            return hash[h] - 1;
        h = (h + 1) & 255;
    }
    if (*count == 127)
        return -1;
    pal[*count] = c;
    hash[h] = (unsigned char)++*count;
    return *count - 1;
}

static unsigned char *put_run(unsigned char *o, int run)
{
    for (run--; run >= 255; run -= 255)
        *o++ = 255;
    *o++ = (unsigned char)run;
    return o;
}

/* Writes one tile in whichever form is the shortest; o has room for the worst. */
static unsigned char *zrle_tile(const struct viewer *v, unsigned char *o, const uint32_t *px, int w, int h)
{
    uint32_t pal[127];
    unsigned char hash[256] = {0};
    int n = w * h, count = 0, full = 0, bits, i, x, y;
    size_t plain = 0, indexed = 0, raw = (size_t)n * 3, packed = (size_t)-1, best;

    for (i = 0; i < n;) {
        int run = 1, len;
        while (i + run < n && px[i + run] == px[i])
            run++;
        len = (run - 1) / 255 + 1;
        plain += 3 + (size_t)len;
        indexed += run == 1 ? 1 : 1 + (size_t)len;
        if (!full && colour_index(pal, &count, hash, px[i]) < 0)
            full = 1;
        i += run;
    }
    if (count == 1 && !full) {
        *o++ = 1;
        return put_colour(v, o, pal[0]);
    }
    indexed = full ? (size_t)-1 : indexed + 3 * (size_t)count;
    bits = count <= 2 ? 1 : count <= 4 ? 2 : 4;
    if (!full && count <= 16)
        packed = 3 * (size_t)count + (size_t)((w * bits + 7) / 8 * h);
    best = plain < raw ? plain : raw;
    best = indexed < best ? indexed : best;
    best = packed < best ? packed : best;

    if (best == packed || best == indexed) {
        *o++ = (unsigned char)(best == packed ? count : 128 + count);
        for (i = 0; i < count; i++)
            o = put_colour(v, o, pal[i]);
    }
    if (best == packed) {
        for (y = 0; y < h; y++) {
            unsigned acc = 0;
            int have = 0;
            for (x = 0; x < w; x++) {
                acc = acc << bits | (unsigned)colour_index(pal, &count, hash, *px++);
                if ((have += bits) == 8) {
                    *o++ = (unsigned char)acc;
                    acc = 0;
                    have = 0;
                }
            }
            if (have)
                *o++ = (unsigned char)(acc << (8 - have));
        }
    } else if (best == raw) {
        *o++ = 0;
        for (i = 0; i < n; i++)
            o = put_colour(v, o, px[i]);
    } else {
        if (best != indexed)
            *o++ = 128;
        for (i = 0; i < n;) {
            int run = 1;
            while (i + run < n && px[i + run] == px[i])
                run++;
            if (best == indexed) {
                *o++ = (unsigned char)(colour_index(pal, &count, hash, px[i]) | (run > 1 ? 128 : 0));
                if (run > 1)
                    o = put_run(o, run);
            } else {
                o = put_run(put_colour(v, o, px[i]), run);
            }
            i += run;
        }
    }
    return o;
}

/* ---------------- the screen ---------------- */

static int screen_info(int fd, uint32_t info[40])
{
    memset(info, 0, 160);
#ifdef FB_TEST_DIMS /* build-time test hook: no real framebuffer */
    (void)fd;
    info[0] = info[2] = FB_TEST_W;
    info[1] = FB_TEST_H;
    info[5] = FB_TEST_PAN;
    info[6] = 32;
    return 0;
#else
    return ioctl(fd, 0x4600 /* FBIOGET_VSCREENINFO */, info) < 0 ? -1 : 0;
#endif
}

/* Turns a tile of the band upright. dx: its first panel column. */
static void upright(const struct viewer *v, int dx, int w, int h, uint32_t *to)
{
    int x, y; /* of the view: w is taken from panel rows, h from panel columns */

    for (y = 0; y < h; y++) {
        const unsigned char *from = v->band + (size_t)(w - 1) * (size_t)v->line + (size_t)(dx + y) * 4;
        for (x = 0; x < w; x++, from -= v->line)
            *to++ = *(const uint32_t *)(const void *)from & 0xFFFFFF;
    }
}

static uint64_t tile_sum(const struct viewer *v, int dx, int rows, int cols)
{
    uint32_t a = 1, b = 2;
    int x, y;

    for (y = 0; y < rows; y++) {
        const uint32_t *p = (const uint32_t *)(const void *)(v->band + (size_t)y * (size_t)v->line) + dx;
        for (x = 0; x < cols; x++) {
            uint32_t c = p[x] & 0xFFFFFF;
            a = left_turn(a ^ c, 11) * 0x9E3779B1u;
            b = left_turn(b + c, 19) * 0x85EBCA77u;
        }
    }
    return ((uint64_t)a << 32 | b) | 1; /* never 0 */
}

/* Adds one rectangle (a column of tiles of the view) to v->out. */
static int add_rect(struct viewer *v, int py, int rows, int dx, int cols)
{
    uint32_t px[TILE * TILE];
    unsigned char *p = room(&v->out, 16);
    size_t head = v->out.len;
    int y;

    if (!p)
        return -1;
    be16(p, (unsigned)(v->ph - py - rows));
    be16(p + 2, (unsigned)dx);
    be16(p + 4, (unsigned)rows);
    be16(p + 6, (unsigned)cols);
    be32(p + 8, v->zrle ? ENC_ZRLE : ENC_RAW);
    v->out.len += v->zrle ? 16 : 12;
    v->tile.len = 0;
    for (y = 0; y < cols; y += TILE) {
        int h = cols - y < TILE ? cols - y : TILE, i;
        upright(v, dx + y, rows, h, px);
        if (v->zrle) {
            if (!(p = room(&v->tile, 1 + 4 * TILE * TILE)))
                return -1;
            v->tile.len = (size_t)(zrle_tile(v, p, px, rows, h) - v->tile.p);
        } else {
            if (!(p = room(&v->out, (size_t)(rows * h) * 4)))
                return -1;
            for (i = 0; i < rows * h; i++, p += 4) {
                p[3] = 0;
                put_colour(v, p, px[i]);
            }
            v->out.len += (size_t)(rows * h) * 4;
        }
    }
    if (!v->zrle)
        return 0;
    /* one zlib stream for the whole connection, flushed after each rectangle */
    v->z.next_in = v->tile.p;
    v->z.avail_in = (uInt)v->tile.len;
    do {
        if (!(p = room(&v->out, 4096)))
            return -1;
        v->z.next_out = p;
        v->z.avail_out = 4096;
        if (deflate(&v->z, Z_SYNC_FLUSH) == Z_STREAM_ERROR)
            return -1;
        v->out.len += 4096 - v->z.avail_out;
    } while (!v->z.avail_out);
    be32(v->out.p + head + 12, (uint32_t)(v->out.len - head - 16));
    return 0;
}

static int read_band(struct viewer *v, off_t at, size_t size)
{
    size_t have = 0;

    while (have < size) {
        ssize_t n = pread(v->fb, v->band + have, size - have, at + (off_t)have);
        if (n > 0)
            have += (size_t)n;
        else if (!n || errno != EINTR || *v->stop)
            return -1;
    }
    return 0;
}

/* Puts a FramebufferUpdate with what changed in v->out: how many rectangles, or -1. */
static int look(struct viewer *v)
{
    uint32_t info[40];
    int band, rects = 0;

    v->out.len = 0;
    if (!room(&v->out, 4) || screen_info(v->fb, info) || (int)info[0] != v->pw || (int)info[1] != v->ph)
        return -1;
    v->out.len = 4;
    for (band = 0; band < v->bands; band++) {
        int py = band * TILE, rows = v->ph - py < TILE ? v->ph - py : TILE, i, first = -1;
        if (read_band(v, (off_t)(info[5] + (uint32_t)py) * v->line, (size_t)rows * (size_t)v->line))
            return -1;
        for (i = 0; i <= v->cols; i++) {
            int dx = i * TILE, differs = 0;
            if (i < v->cols) {
                uint64_t sum = tile_sum(v, dx, rows, v->pw - dx < TILE ? v->pw - dx : TILE);
                differs = sum != v->sums[band * v->cols + i];
                v->sums[band * v->cols + i] = sum;
            }
            if (differs && first < 0)
                first = dx;
            if (!differs && first >= 0) {
                if (add_rect(v, py, rows, first, (dx < v->pw ? dx : v->pw) - first))
                    return -1;
                rects++;
                first = -1;
            }
        }
    }
    v->out.p[0] = v->out.p[1] = 0; /* FramebufferUpdate */
    be16(v->out.p + 2, (unsigned)rects);
    return rects;
}

static int open_screen(struct viewer *v)
{
    uint32_t info[40];

    if (screen_info(v->fb, info) || !info[0] || !info[1] || info[0] > 4096 || info[1] > 4096 || info[2] < info[0] ||
        info[2] > 8192 || info[6] != 32)
        return -1;
    v->pw = (int)info[0];
    v->ph = (int)info[1];
    v->line = (int)info[2] * 4;
    v->cols = (v->pw + TILE - 1) / TILE;
    v->bands = (v->ph + TILE - 1) / TILE;
    v->sums = calloc((size_t)(v->cols * v->bands), sizeof(*v->sums));
    v->band = malloc((size_t)v->line * TILE);
    return v->sums && v->band && deflateInit(&v->z, 1) == Z_OK ? 0 : -1;
}

/* ---------------- one viewer ---------------- */

static void serve(struct viewer *v)
{
    int64_t now = ms_now(CLOCK_MONOTONIC), pinged = now, next = now;

    v->heard = now;
    if (ws_send(v, 2, "RFB 003.008\n", 12))
        return;
    for (;;) {
        int64_t cpu, wait;
        int ready, rects;

        now = ms_now(CLOCK_MONOTONIC);
        ready = v->stage == RUNNING && v->wants;
        wait = ready ? next - now : v->tell_light ? LIGHT_MS : 1000;
        if (touch_wait(v) < wait)
            wait = touch_wait(v);
        if (hear(v, wait) || touch_pump(v) || light(v))
            return;
        now = ms_now(CLOCK_MONOTONIC);
        if (now - v->heard > GONE_MS || (v->down && now - v->touched > FINGER_MS && touch_up(v)))
            return;
        if (now - pinged > PING_MS) {
            pinged = now;
            if (ws_send(v, 9, "", 0))
                return;
        }
        if (v->stage != RUNNING || !v->wants || now < next)
            continue;
        cpu = ms_now(CLOCK_PROCESS_CPUTIME_ID);
        if ((rects = look(v)) < 0)
            return;
        if (rects) {
            v->wants = 0;
            if (ws_send(v, 2, v->out.p, v->out.len))
                return;
            if (v->out.cap > 65536) { /* it held a whole picture */
                free(v->out.p);
                memset(&v->out, 0, sizeof(v->out));
            }
        }
        cpu = (ms_now(CLOCK_PROCESS_CPUTIME_ID) - cpu) * IDLE_PARTS;
        next = ms_now(CLOCK_MONOTONIC) + (cpu > LOOK_MS ? cpu : LOOK_MS);
    }
}

void rfb_serve(int sock, const char *req, const char *fb_dev, const char *touch_dev, volatile sig_atomic_t *stop)
{
    static struct viewer v;
    struct timeval limit = {30, 0};
    char key[64], text[120], proto[100] = "", accept[29], answer[256];
    unsigned char sum[20];
    int one = 1, n;

    if (http_header(req, "Sec-WebSocket-Key", key, sizeof(key)))
        return;
    snprintf(text, sizeof(text), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    sha1_short(text, sum);
    base64_20(sum, accept);
    http_header(req, "Sec-WebSocket-Protocol", proto, sizeof(proto));

    v.sock = sock;
    v.stop = stop;
    v.at_r = 2; /* as server_init says, until the viewer asks for another order */
    v.at_g = 1;
    v.at_b = 0;
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    v.fb = open(fb_dev, O_RDONLY);
    v.touch = open(touch_dev, O_WRONLY);
    if (v.fb < 0 || v.touch < 0 || open_screen(&v)) {
        n = snprintf(answer, sizeof(answer), "HTTP/1.0 500 Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        fprintf(stderr, "live view: %s or %s cannot be used\n", fb_dev, touch_dev);
        send_all(&v, (unsigned char *)answer, (size_t)n);
        return;
    }
    n = snprintf(answer, sizeof(answer),
                 "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                 "Sec-WebSocket-Accept: %s\r\n%s\r\n",
                 accept, strstr(proto, "binary") ? "Sec-WebSocket-Protocol: binary\r\n" : "");
    if (nice(19) == -1) { /* fine as it is */
    }
    if (!send_all(&v, (unsigned char *)answer, (size_t)n))
        serve(&v);
    touch_end(&v);
    /* the process ends here: the kernel takes everything back */
}
