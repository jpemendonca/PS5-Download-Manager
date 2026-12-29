#include "stream.h"
#include "http.h"
#include "log.h"
#include "pkg.h"
#include "torrent.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define CONNS_MAX    16
#define HEAD_MAX     8192
#define CHUNK        (256 * 1024)
#define STEP_MS      500
#define START_BYTES  (64LL << 20)   /* here in a row before the PS5 is told: the torrent is really moving */
#define TAIL_BYTES   65536          /* the installer reads the end of a package before its middle (PS5 14.23, 28 Dec) */
#define LOG_FIRST    60             /* requests logged one by one: how the installer starts */
#define LOG_EVERY    (1LL << 30)    /* then one line for each of these many bytes */
#define SLOW_MS      5000           /* and every request that waited this long */
#define WAITING_MS   30000

typedef struct {
    int fd;
    size_t have;                    /* bytes in head, the next request's too */
    long long at, since;            /* what it waits for, and since when */
    int said;
    char head[HEAD_MAX];
    char buf[CHUNK];
} conn_t;

typedef struct {
    const char *hash;
    int file;
} package_t;

static struct {
    int fd, port;
    volatile int running;
    pthread_t server, starter;
    pthread_mutex_t lock;
    int conns[CONNS_MAX];           /* their sockets, -1 for a free place */
    int requests;
    long long given, said;          /* bytes given, and how many at the last line about them */
} g = { .fd = -1, .lock = PTHREAD_MUTEX_INITIALIZER };

/* ---------- the package's bytes ---------- */

static int stopping(void *ctx)
{
    (void)ctx;
    return !g.running;
}

/* For pkg.c: all n bytes at off, or 0 */
static int package_bytes(void *ctx, long long off, void *buf, size_t n)
{
    const package_t *p = ctx;
    for (size_t done = 0; done < n;) {
        int k = tor_read(p->hash, p->file, off + (long long)done, (char *)buf + done, n - done, (long long)(n - done), stopping, NULL);
        if (k <= 0) return 0;
        done += (size_t)k;
    }
    return 1;
}

static int find_package(const char *hash, int file, tor_stream_t *s)
{
    for (int i = 0; tor_stream_at(i, s); i++)
        if (s->file == file && !strcmp(s->hash, hash)) return 1;
    return 0;
}

/* ---------- the server ---------- */

/* 1 when the other side hung up, or the payload is stopping */
static int hung_up(void *ctx)
{
    conn_t *c = ctx;
    struct pollfd p = { c->fd, POLLIN, 0 };
    char b;
    if (!g.running) return 1;
    if (!c->said && now_ms() - c->since > WAITING_MS) {
        c->said = 1;
        log_line("stream: the PS5 is waiting for byte %lld for %lld s", c->at, (now_ms() - c->since) / 1000);
    }
    return poll(&p, 1, 0) > 0 && recv(c->fd, &b, 1, MSG_PEEK | MSG_DONTWAIT) == 0;
}

/* Never blocks for long, so that stopping does not depend on who reads */
static int send_all(int fd, const char *p, size_t n)
{
    while (n > 0) {
        struct pollfd out = { fd, POLLOUT, 0 };
        int r = poll(&out, 1, STEP_MS);
        if (!g.running || (r < 0 && errno != EINTR)) return 0;
        if (r <= 0) continue;
        ssize_t w = send(fd, p, n, MSG_DONTWAIT);
        if (w < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (w <= 0) return 0;
        p += w;
        n -= (size_t)w;
    }
    return 1;
}

/* What a Range header asks of size bytes: 1 for a part, 0 for all of them, -1 for none that exist */
static int part_of(const char *v, long long size, long long *from, long long *to)
{
    char *end;
    *from = 0;
    *to = size - 1;
    if (strncmp(v, "bytes=", 6) != 0 || strchr(v, ',')) return 0;
    v += 6;
    if (*v == '-') {
        long long n = strtoll(v + 1, &end, 10);
        if (end == v + 1 || n <= 0) return -1;
        *from = n < size ? size - n : 0;
        return 1;
    }
    *from = strtoll(v, &end, 10);
    if (end == v || *end != '-') return 0;
    if (end[1]) {
        long long last = strtoll(end + 1, NULL, 10);
        if (last < *from) return -1;
        if (last < *to) *to = last;
    }
    return *from < size ? 1 : -1;
}

static int answer_none(conn_t *c, const char *status, const char *extra, int keep)
{
    char h[256];
    int n = snprintf(h, sizeof(h), "HTTP/1.1 %s\r\n%sContent-Length: 0\r\nConnection: %s\r\n\r\n", status, extra, keep ? "keep-alive" : "close");
    return send_all(c->fd, h, (size_t)n) && keep;
}

/* The first requests one by one, then only what was slow or cut, and how far it is */
static void log_request(int number, long long from, long long to, long long sent, long long waited, long long took)
{
    char progress[64] = "";
    pthread_mutex_lock(&g.lock);
    g.given += sent;
    int step = g.given - g.said >= LOG_EVERY;
    if (step) {
        g.said = g.given;
        snprintf(progress, sizeof(progress), ", %lld MB given in all", g.given >> 20);
    }
    pthread_mutex_unlock(&g.lock);
    int cut = sent < to - from + 1;
    if (number <= LOG_FIRST || step || cut || waited >= SLOW_MS)
        log_line("stream: request %d, bytes %lld to %lld: %s%lld given in %lld ms, %lld of them waiting for the torrent%s", number, from, to,
                 cut ? "cut, " : "", sent, took, waited, progress);
}

/* Answers one request. Returns 1 when the connection can take another. */
static int answer(conn_t *c, size_t head_len)
{
    char method[8], target[512], hash[80], value[128], h[384];
    int file, part = 0;
    long long from = 0, to;
    tor_stream_t s;
    if (sscanf(c->head, "%7s %511s", method, target) != 2) return 0;
    int head_only = !strcmp(method, "HEAD");
    int keep = !(http_header(c->head, head_len, "Connection", value, sizeof(value)) && !strcasecmp(value, "close"));
    if (!head_only && strcmp(method, "GET") != 0) return answer_none(c, "405 Method Not Allowed", "", 0);
    if (sscanf(target, "/%79[0-9a-f]/%d/", hash, &file) != 2 || !find_package(hash, file, &s) || s.over) {
        log_line("stream: asked for something that is not here");
        return answer_none(c, "404 Not Found", "", keep);
    }
    to = s.size - 1;
    if (http_header(c->head, head_len, "Range", value, sizeof(value))) part = part_of(value, s.size, &from, &to);
    if (part < 0) {
        snprintf(h, sizeof(h), "Content-Range: bytes */%lld\r\n", s.size);
        return answer_none(c, "416 Range Not Satisfiable", h, keep);
    }
    char range[96] = "";
    if (part) snprintf(range, sizeof(range), "Content-Range: bytes %lld-%lld/%lld\r\n", from, to, s.size);
    int n = snprintf(h, sizeof(h), "HTTP/1.1 %s\r\nContent-Type: application/octet-stream\r\nContent-Length: %lld\r\n%sAccept-Ranges: bytes\r\nConnection: %s\r\n\r\n",
                     part ? "206 Partial Content" : "200 OK", to - from + 1, range, keep ? "keep-alive" : "close");
    if (!send_all(c->fd, h, (size_t)n)) return 0;
    if (head_only) return keep;

    pthread_mutex_lock(&g.lock);
    int number = ++g.requests;
    pthread_mutex_unlock(&g.lock);
    long long start = now_ms(), waited = 0, at = from;
    while (at <= to) {
        long long left = to - at + 1;
        c->at = at;
        c->since = now_ms();
        c->said = 0;
        int k = tor_read(hash, file, at, c->buf, left < CHUNK ? (size_t)left : CHUNK, left, hung_up, c);
        waited += now_ms() - c->since;
        if (k <= 0 || !send_all(c->fd, c->buf, (size_t)k)) break;
        at += k;
    }
    log_request(number, from, to, at - from, waited, now_ms() - start);
    return at > to && keep;
}

/* The length of the next request's head, or 0 when there will be none */
static size_t next_head(conn_t *c)
{
    for (;;) {
        c->head[c->have] = 0;
        char *end = strstr(c->head, "\r\n\r\n");
        if (end) return (size_t)(end - c->head) + 4;
        struct pollfd p = { c->fd, POLLIN, 0 };
        int r = 0;
        while (g.running && (r = poll(&p, 1, STEP_MS)) == 0) continue;
        if (!g.running || r < 0 || c->have >= HEAD_MAX - 1) return 0;
        ssize_t k = read(c->fd, c->head + c->have, HEAD_MAX - 1 - c->have);
        if (k <= 0) return 0;
        c->have += (size_t)k;
    }
}

static void *serve(void *arg)
{
    int place = (int)(intptr_t)arg;
    conn_t *c = calloc(1, sizeof(*c));
    pthread_mutex_lock(&g.lock);
    int fd = g.conns[place];
    pthread_mutex_unlock(&g.lock);
    if (c) {
        size_t len;
        c->fd = fd;
        while ((len = next_head(c)) > 0 && answer(c, len)) {
            c->have -= len;
            memmove(c->head, c->head + len, c->have);
        }
    }
    free(c);
    pthread_mutex_lock(&g.lock);
    close(fd);
    g.conns[place] = -1;
    pthread_mutex_unlock(&g.lock);
    return NULL;
}

static void take(int fd)
{
    pthread_t t;
    int place = 0;
    pthread_mutex_lock(&g.lock);
    while (place < CONNS_MAX && g.conns[place] >= 0) place++;
    if (place < CONNS_MAX) g.conns[place] = fd;
    pthread_mutex_unlock(&g.lock);
    if (place < CONNS_MAX && thread_start(&t, serve, (void *)(intptr_t)place, "stream")) {
        pthread_detach(t);
        return;
    }
    log_line("stream: a connection was refused, too many at once");
    close(fd);
    if (place < CONNS_MAX) {
        pthread_mutex_lock(&g.lock);
        g.conns[place] = -1;
        pthread_mutex_unlock(&g.lock);
    }
}

static int open_listener(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in sin;
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons((uint16_t)g.port);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0 && listen(fd, CONNS_MAX) == 0) return fd;
    close(fd);
    return -1;
}

static void *server(void *arg)
{
    (void)arg;
    for (int said = 0; g.running;) {
        if (g.fd < 0) {
            /* A copy being replaced still holds the port, and rest mode closes the sockets (web.c) */
            g.fd = open_listener();
            if (g.fd < 0) {
                if (!said++) log_line("stream: port %d is not free yet (%s)", g.port, strerror(errno));
                sleep_ms(STEP_MS);
                continue;
            }
            log_line("stream: listening on 127.0.0.1:%d", g.port);
            said = 0;
        }
        struct pollfd p = { g.fd, POLLIN, 0 };
        int r = poll(&p, 1, STEP_MS), c = r > 0 ? accept(g.fd, NULL, NULL) : -1;
        if (c >= 0) {
            take(c);
        } else if (r != 0 && errno != EINTR && errno != EAGAIN && errno != ECONNABORTED) {
            log_line("stream: listening socket lost (%s)", strerror(errno));
            close(g.fd);
            g.fd = -1;
        }
    }
    if (g.fd >= 0) close(g.fd);
    g.fd = -1;
    return NULL;
}

/* ---------- giving packages to the installer ---------- */

static void hand_over(const tor_stream_t *s)
{
    static char tail[TAIL_BYTES];
    char url[PKG_URL_MAX], err[192] = "";
    package_t p = { s->hash, s->file };
    long long t0 = now_ms(), n = s->size < TAIL_BYTES ? s->size : TAIL_BYTES;
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/%s/%d/package.pkg", g.port, s->hash, s->file);
    int ok = package_bytes(&p, s->size - n, tail, (size_t)n);
    if (ok) log_line("stream: the start and the end of a package of %lld MB are here (%lld ms for the end)", s->size >> 20, now_ms() - t0);
    ok = ok && pkg_install_stream(s->path, url, s->size, package_bytes, &p, err, sizeof(err));
    /* Stopping, or the torrent was taken off the list: nothing is decided */
    if (!ok && (!g.running || !err[0])) return;
    tor_stream_handed(s->hash, ok ? "" : err);
}

/* A package that is not kept: the torrent has to know when the installation is over */
static void follow(const tor_stream_t *s)
{
    long long got, total;
    unsigned code;
    const char *state = pkg_progress(s->path, &got, &total, &code);
    if (strcmp(state, "waiting") != 0 && strcmp(state, "installing") != 0)
        tor_stream_ended(s->hash, !strcmp(state, "done") ? 1 : !strcmp(state, "failed") ? 0 : -1);
}

/* Queues extra packages (updates, DLC) once the streamed one is installed and the torrent finished downloading them;
 * when the streamed package was not kept, each extra package is removed once the PS5 confirms it is installed. */
static void follow_extras(const tor_stream_t *s)
{
    long long got, total;
    unsigned code;
    if (!s->over) {
        const char *st = pkg_progress(s->path, &got, &total, &code);
        if (strcmp(st, "done") != 0) return;
    }
    tor_extra_t e;
    for (int after = -1; g.running && tor_extra_next(s->hash, after, 0, &e); after = e.file) {
        const char *st = pkg_progress(e.path, &got, &total, &code);
        const char *name = strrchr(e.path, '/');
        name = name ? name + 1 : e.path;
        if (!e.queued) {
            if (!st[0]) {
                char err[192] = "";
                if (pkg_install(e.path, err, sizeof(err))) {
                    log_line("stream: queued extra package %s", name);
                    tor_extra_state(s->hash, e.file, e.keep ? TOR_EXTRA_DONE : TOR_EXTRA_QUEUED, 0);
                } else if (strstr(err, "list is full")) {
                    break;
                } else if (strstr(err, "already being installed")) {
                    tor_extra_state(s->hash, e.file, e.keep ? TOR_EXTRA_DONE : TOR_EXTRA_QUEUED, 0);
                } else {
                    log_line("stream: extra package %s not queued: %s", name, err);
                    tor_extra_state(s->hash, e.file, TOR_EXTRA_DONE, 0);
                }
            } else if (!strcmp(st, "done")) {
                tor_extra_state(s->hash, e.file, TOR_EXTRA_DONE, !e.keep);
            } else if (!strcmp(st, "waiting") || !strcmp(st, "installing")) {
                tor_extra_state(s->hash, e.file, e.keep ? TOR_EXTRA_DONE : TOR_EXTRA_QUEUED, 0);
            } else {
                tor_extra_state(s->hash, e.file, TOR_EXTRA_DONE, 0);
            }
        } else {
            if (!strcmp(st, "done")) {
                tor_extra_state(s->hash, e.file, TOR_EXTRA_DONE, 1);
            } else if (!st[0] || !strcmp(st, "failed") || !strcmp(st, "unknown")) {
                log_line("stream: extra package %s was not confirmed installed (%s), kept", name, st[0] ? st : "gone");
                tor_extra_state(s->hash, e.file, TOR_EXTRA_DONE, 0);
            }
        }
    }
}

static void *starter(void *arg)
{
    (void)arg;
    static tor_stream_t s;
    while (g.running) {
        for (int i = 0; g.running && g.fd >= 0 && tor_stream_at(i, &s); i++) {
            if (!s.over && !s.error[0]) {
                if (s.handed && !s.keep) follow(&s);
                if (!s.handed && s.going && s.ready >= (s.size < START_BYTES ? s.size : START_BYTES)) hand_over(&s);
            }
            if (s.handed && !s.error[0]) follow_extras(&s);
        }
        for (int i = 0; i < 1000 / 100 && g.running; i++) sleep_ms(100);
    }
    return NULL;
}

/* ---------- stream.h ---------- */

void stream_tick(int port)
{
    static int failed;
    tor_stream_t s;
    if (g.running || failed || !tor_stream_at(0, &s)) return;
    g.port = port;
    g.requests = 0;
    g.given = g.said = 0;
    for (int i = 0; i < CONNS_MAX; i++) g.conns[i] = -1;
    g.running = 1;
    if (thread_start(&g.server, server, NULL, "stream server")) {
        if (thread_start(&g.starter, starter, NULL, "stream starter")) return;
        g.running = 0;
        pthread_join(g.server, NULL);
    }
    g.running = 0;
    failed = 1;
    log_line("stream: did not start, packages are not installed while they arrive");
}

void stream_stop(void)
{
    if (!g.running) return;
    g.running = 0;
    pthread_join(g.server, NULL);
    pthread_join(g.starter, NULL);
    /* Each connection's thread sees it within STEP_MS and closes its own socket */
    for (int t = 0, open = 1; open && t < 50; t++) {
        open = 0;
        pthread_mutex_lock(&g.lock);
        for (int i = 0; i < CONNS_MAX; i++) open += g.conns[i] >= 0;
        pthread_mutex_unlock(&g.lock);
        if (open) sleep_ms(100);
    }
}

static void pkg_meta(const char *path, char *name, size_t nn, char *kind, size_t nk, char *ver, size_t nv)
{
    pkg_job_meta(path, name, nn, kind, nk, ver, nv);
    if (!name[0]) {
        const char *base = strrchr(path, '/');
        snprintf(name, nn, "%s", base ? base + 1 : path);
    }
}

void stream_json(jb_t *b)
{
    tor_stream_t s;
    tor_extra_t e;
    char name[128], kind[8], ver[16];
    jb_printf(b, "\"streams\":[");
    for (int i = 0; tor_stream_at(i, &s); i++) {
        long long got = 0, total = 0;
        unsigned code = 0;
        const char *state = s.error[0] ? "failed" : !s.handed && !s.over ? "waiting" : pkg_progress(s.path, &got, &total, &code);
        pkg_meta(s.path, name, sizeof(name), kind, sizeof(kind), ver, sizeof(ver));
        jb_printf(b, "%s{\"torrent\":%d,\"state\":\"%s\",\"ready\":%lld,\"start\":%lld,\"size\":%lld,\"got\":%lld,\"total\":%lld,\"code\":%lld,\"name\":",
                  i ? "," : "", s.id, state, s.ready, s.size < START_BYTES ? s.size : START_BYTES, s.size, got, total, (long long)code);
        jb_str(b, name);
        jb_printf(b, ",\"kind\":");
        jb_str(b, kind);
        jb_printf(b, ",\"version\":");
        jb_str(b, ver);
        jb_printf(b, ",\"extras\":[");
        int n = 0;
        for (int after = -1; tor_extra_next(s.hash, after, 1, &e); after = e.file) {
            long long egot = 0, etot = 0;
            unsigned ecode = 0;
            const char *st = pkg_progress(e.path, &egot, &etot, &ecode);
            const char *est = st[0] ? st : e.gone ? "done" : e.state == TOR_EXTRA_DONE ? "failed" : "pending";
            pkg_meta(e.path, name, sizeof(name), kind, sizeof(kind), ver, sizeof(ver));
            jb_printf(b, "%s{\"name\":", n++ ? "," : "");
            jb_str(b, name);
            jb_printf(b, ",\"kind\":");
            jb_str(b, kind);
            jb_printf(b, ",\"version\":");
            jb_str(b, ver);
            jb_printf(b, ",\"state\":\"%s\",\"got\":%lld,\"total\":%lld,\"code\":%lld}", est, egot, etot, (long long)ecode);
        }
        jb_printf(b, "],\"error\":");
        jb_str(b, s.error);
        jb_printf(b, "}");
    }
    jb_printf(b, "]");
}
