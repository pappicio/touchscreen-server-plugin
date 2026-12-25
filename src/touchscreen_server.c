/*
 * OpenCreator Touchscreen Server (Creator 5).
 *
 * C port of scripts/touchscreen-server.py: same HTTP interface on port 8085
 * (live framebuffer + tap/swipe injected into the touch device),
 * no resident Python interpreter.  libc and zlib only.
 *
 *   GET /            web page (page.html)
 *   GET /ws          VNC (RFB 3.8) over a WebSocket, for the page (rfb.c)
 *   GET /s.bmp       framebuffer snapshot (streamed, no big buffer in RAM)
 *   GET /tap?x=&y=
 *   GET /longpress?x=&y=[&ms=1000]
 *   GET /swipe?x1=&y1=&x2=&y2=&ms=
 *
 * Each connection is handled in a short-lived forked child.
 * Build: see ../Makefile  ->  scripts/touchscreen-server
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "rfb.h"

#ifndef PID_FILE
#define PID_FILE "/tmp/oc-touchscreen-server.pid"
#endif
#ifndef FB_DEV
#define FB_DEV "/dev/fb0"
#endif
#ifndef TOUCH_DEV
#define TOUCH_DEV "/dev/input/event2"
#endif
#ifndef PORT
#define PORT 8085
#endif

#define FBIOGET_VSCREENINFO_ 0x4600
#define MAX_CHILDREN 16
#define MAX_LIVE 4 /* browsers on the live page: each may use its share of the CPU */

static volatile sig_atomic_t stop_flag = 0;
static volatile pid_t child[MAX_CHILDREN];
static volatile char *live; /* shared: live[i] is set by child i when it serves the live page */
static int slot;            /* which child this is */

/* page.html, put in the program as it is */
__asm__(".pushsection .rodata\n"
        ".globl page_start\npage_start:\n.incbin \"src/page.html\"\n"
        ".globl page_end\npage_end:\n.byte 0\n"
        ".popsection\n");
extern const char page_start[], page_end[];

/* ---------------- helpers ---------------- */

static int send_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;

    while (len) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static void respond(int fd, int code, const char *reason, const char *ctype, const void *body, size_t len)
{
    char hdr[192];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.0 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n", code,
                     reason, ctype, len);
    if (send_all(fd, hdr, (size_t)n) == 0 && len)
        send_all(fd, body, len);
}

static void put32(unsigned char *p, uint32_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
    p[2] = (v >> 16) & 0xff;
    p[3] = (v >> 24) & 0xff;
}

static void put16(unsigned char *p, uint16_t v)
{
    p[0] = v & 0xff;
    p[1] = (v >> 8) & 0xff;
}

/* Returns 0 and the integer value of key in the query string, or -1. */
static int qint(const char *query, const char *key, long *out)
{
    size_t kl = strlen(key);
    const char *p = query;

    while (p && *p) {
        if (strncmp(p, key, kl) == 0 && p[kl] == '=') {
            char *end;
            long v = strtol(p + kl + 1, &end, 10);
            if (end == p + kl + 1 || (*end && *end != '&'))
                return -1;
            *out = v;
            return 0;
        }
        p = strchr(p, '&');
        if (p)
            p++;
    }
    return -1;
}

/* ---------------- framebuffer snapshot ---------------- */

static int snap(int client)
{
    uint32_t v[40];
    unsigned char hdr[54], buf[32768];
    uint32_t w, h, total, done = 0;
    char http[160];
    int fd, n;

    fd = open(FB_DEV, O_RDONLY);
    if (fd < 0)
        return -1;
    memset(v, 0, sizeof(v));
#ifdef FB_TEST_DIMS /* build-time test hook: no real framebuffer */
    v[0] = FB_TEST_W;
    v[1] = FB_TEST_H;
    v[2] = FB_TEST_W;
#else
    if (ioctl(fd, FBIOGET_VSCREENINFO_, v) < 0) {
        close(fd);
        return -1;
    }
#endif
    w = v[0];
    h = v[1];
    if (w == 0 || h == 0 || w > 4096 || h > 4096) {
        close(fd);
        return -1;
    }
    total = w * h * 4;
    if (lseek(fd, (off_t)v[5] * v[2] * 4, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }

    /* BMP header: BITMAPFILEHEADER + BITMAPINFOHEADER, top-down 32 bpp */
    memset(hdr, 0, sizeof(hdr));
    hdr[0] = 'B';
    hdr[1] = 'M';
    put32(hdr + 2, 54 + total);
    put32(hdr + 10, 54);
    put32(hdr + 14, 40);
    put32(hdr + 18, w);
    put32(hdr + 22, (uint32_t)(-(int32_t)h));
    put16(hdr + 26, 1);
    put16(hdr + 28, 32);
    put32(hdr + 34, total);
    put32(hdr + 38, 2835);
    put32(hdr + 42, 2835);

    n = snprintf(http, sizeof(http),
                 "HTTP/1.0 200 OK\r\nContent-Type: image/bmp\r\nContent-Length: %u\r\nConnection: close\r\n\r\n",
                 54 + total);
    if (send_all(client, http, (size_t)n) != 0 || send_all(client, hdr, sizeof(hdr)) != 0) {
        close(fd);
        return 0;
    }

    while (done < total) {
        size_t want = total - done < sizeof(buf) ? total - done : sizeof(buf);
        ssize_t r = read(fd, buf, want);
        size_t i;

        if (r <= 0)
            break;
        for (i = 3; i < (size_t)r; i += 4) /* force alpha opaque */
            buf[i] = 0xff;
        if (send_all(client, buf, (size_t)r) != 0)
            break;
        done += (uint32_t)r;
    }
    close(fd);
    return 0;
}

/* ---------------- touch injection ---------------- */

struct ev32 { /* 32-bit struct input_event, as the Python version wrote it */
    int32_t sec, usec;
    uint16_t type, code;
    int32_t value;
};

static void ev(int fd, uint16_t type, uint16_t code, int32_t value)
{
    struct ev32 e = {0, 0, type, code, value};
    ssize_t r = write(fd, &e, sizeof(e));
    (void)r;
}

static void pos(int fd, long bx, long by)
{
    if (bx < 0)
        bx = 0;
    if (bx > 799)
        bx = 799;
    if (by < 0)
        by = 0;
    if (by > 479)
        by = 479;
    ev(fd, 3, 53, (int32_t)by);
    ev(fd, 3, 54, (int32_t)(800 - bx));
    ev(fd, 3, 48, 20);
    ev(fd, 3, 50, 20);
    ev(fd, 3, 57, 0);
    ev(fd, 0, 2, 0);
    ev(fd, 0, 0, 0);
}

static int touch(const long (*pts)[2], int n, long ms)
{
    int fd = open(TOUCH_DEV, O_WRONLY);
    int i;

    if (fd < 0)
        return -1;
    ev(fd, 1, 330, 1);
    pos(fd, pts[0][0], pts[0][1]);
    for (i = 1; i < n; i++) {
        usleep((useconds_t)(ms * 1000 / (n - 1)));
        pos(fd, pts[i][0], pts[i][1]);
    }
    if (n == 1) /* tap or long press: finger down and still for ms */
        usleep((useconds_t)(ms * 1000));
    ev(fd, 1, 330, 0);
    ev(fd, 0, 2, 0);
    ev(fd, 0, 0, 0);
    close(fd);
    return 0;
}

static long floordiv(long a, long b)
{
    long q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0)))
        q--;
    return q;
}

static int do_swipe(long x1, long y1, long x2, long y2, long ms)
{
    long pts[13][2];
    int k;

    for (k = 0; k <= 12; k++) {
        pts[k][0] = x1 + floordiv((x2 - x1) * k, 12);
        pts[k][1] = y1 + floordiv((y2 - y1) * k, 12);
    }
    return touch((const long (*)[2])pts, 13, ms);
}

/* ---------------- HTTP ---------------- */

static void handle(int c)
{
    char req[4096], full[4096], *path, *q, *sp;
    size_t len = 0;
    struct timeval tv = {5, 0};

    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    while (len < sizeof(req) - 1) {
        ssize_t r = recv(c, req + len, sizeof(req) - 1 - len, 0);
        if (r <= 0)
            return;
        len += (size_t)r;
        req[len] = '\0';
        if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n"))
            break;
    }
    req[len] = '\0';

    if (strncmp(req, "GET ", 4) != 0) {
        respond(c, 501, "Not Implemented", "text/plain", "unsupported", 11);
        return;
    }
    memcpy(full, req, len + 1);
    path = req + 4;
    sp = strpbrk(path, " \r\n");
    if (sp)
        *sp = '\0';
    q = strchr(path, '?');
    if (q)
        *q++ = '\0';
    else
        q = path + strlen(path);

    if (strcmp(path, "/tap") == 0) {
        long x, y, pt[1][2];
        if (qint(q, "x", &x) || qint(q, "y", &y)) {
            respond(c, 400, "Bad Request", "text/plain", "bad", 3);
            return;
        }
        pt[0][0] = x;
        pt[0][1] = y;
        if (touch((const long (*)[2])pt, 1, 80) != 0)
            respond(c, 500, "Error", "text/plain", "touch", 5);
        else
            respond(c, 200, "OK", "text/plain", "ok", 2);
    } else if (strcmp(path, "/longpress") == 0) {
        long x, y, ms = 1000, pt[1][2];
        if (qint(q, "x", &x) || qint(q, "y", &y)) {
            respond(c, 400, "Bad Request", "text/plain", "bad", 3);
            return;
        }
        if (qint(q, "ms", &ms) || ms < 200 || ms > 5000)
            ms = 1000;
        pt[0][0] = x;
        pt[0][1] = y;
        if (touch((const long (*)[2])pt, 1, ms) != 0)
            respond(c, 500, "Error", "text/plain", "touch", 5);
        else
            respond(c, 200, "OK", "text/plain", "ok", 2);
    } else if (strcmp(path, "/swipe") == 0) {
        long x1, y1, x2, y2, ms;
        if (qint(q, "x1", &x1) || qint(q, "y1", &y1) || qint(q, "x2", &x2) || qint(q, "y2", &y2) ||
            qint(q, "ms", &ms)) {
            respond(c, 400, "Bad Request", "text/plain", "bad", 3);
            return;
        }
        if (ms < 0)
            ms = 0;
        if (ms > 5000)
            ms = 5000;
        if (do_swipe(x1, y1, x2, y2, ms) != 0)
            respond(c, 500, "Error", "text/plain", "touch", 5);
        else
            respond(c, 200, "OK", "text/plain", "ok", 2);
    } else if (strcmp(path, "/s.bmp") == 0) {
        if (snap(c) != 0)
            respond(c, 500, "Error", "text/plain", "fb", 2);
    } else if (strcmp(path, "/ws") == 0) {
        int i, n = 0;
        if (!rfb_same_origin(full)) {
            respond(c, 403, "Forbidden", "text/plain", "origin", 6);
            return;
        }
        live[slot] = 1;
        for (i = 0; i < MAX_CHILDREN; i++)
            n += live[i];
        if (n > MAX_LIVE) {
            respond(c, 503, "Busy", "text/plain", "too many", 8);
            return;
        }
        rfb_serve(c, full, FB_DEV, TOUCH_DEV, &stop_flag);
    } else {
        respond(c, 200, "OK", "text/html; charset=utf-8", page_start, (size_t)(page_end - page_start));
    }
}

/* ---------------- main ---------------- */

static void on_stop(int sig)
{
    (void)sig;
    stop_flag = 1;
}

static void on_chld(int sig)
{
    int saved = errno;
    (void)sig;
    pid_t pid;
    int i;
    while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
        for (i = 0; i < MAX_CHILDREN; i++)
            if (child[i] == pid) {
                child[i] = 0;
                live[i] = 0;
            }
    errno = saved;
}

static void cleanup_pid(void)
{
    char buf[32];
    FILE *f = fopen(PID_FILE, "r");

    if (!f)
        return;
    if (fgets(buf, sizeof(buf), f) && strtol(buf, NULL, 10) == (long)getpid()) {
        fclose(f);
        unlink(PID_FILE);
        return;
    }
    fclose(f);
}

int main(void)
{
    struct sigaction sa;
    struct sockaddr_in addr;
    sigset_t ours, before;
    int srv, i, one = 1;
    FILE *f;

    live = mmap(NULL, MAX_CHILDREN, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (live == MAP_FAILED) {
        perror("mmap");
        return 1;
    }

    f = fopen(PID_FILE, "w");
    if (f) {
        fprintf(f, "%d", (int)getpid());
        fclose(f);
    }

    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = on_stop;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sa.sa_handler = on_chld;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    /* signals only come in while ppoll() waits, so none is missed */
    sigemptyset(&ours);
    sigaddset(&ours, SIGCHLD);
    sigaddset(&ours, SIGTERM);
    sigaddset(&ours, SIGINT);
    sigprocmask(SIG_BLOCK, &ours, &before);

    srv = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (srv < 0) {
        perror("socket");
        cleanup_pid();
        return 1;
    }
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(PORT);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(srv, 16) < 0) {
        perror("bind/listen");
        cleanup_pid();
        return 1;
    }

    while (!stop_flag) {
        struct pollfd wait = {.fd = srv, .events = POLLIN};
        int c;
        pid_t pid;

        if (ppoll(&wait, 1, NULL, &before) <= 0)
            continue; /* a signal: look at stop_flag */
        c = accept(srv, NULL, NULL);

        if (c < 0)
            continue;

        for (slot = 0; slot < MAX_CHILDREN && child[slot]; slot++)
            ;
        if (slot == MAX_CHILDREN) {
            close(c);
            continue;
        }
        pid = fork();
        if (pid == 0) {
            prctl(PR_SET_PDEATHSIG, SIGTERM); /* do not outlive the server */
            close(srv);
            signal(SIGCHLD, SIG_DFL);
            sigprocmask(SIG_SETMASK, &before, NULL);
            handle(c);
            close(c);
            _exit(0);
        }
        if (pid > 0)
            child[slot] = pid;
        close(c);
    }

    close(srv);
    for (i = 0; i < MAX_CHILDREN; i++) /* they lift their finger and go */
        if (child[i])
            kill(child[i], SIGTERM);
    cleanup_pid();
    return 0;
}
