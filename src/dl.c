#include "dl.h"
#include "fs.h"
#include "history.h"
#include "http.h"
#include "log.h"
#include "resolve.h"
#include "settings.h"
#include "torbox.h"
#include "ui_text.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_DL        64
#define MAX_SEG       256                   /* room to split with 64 connections */
#define MIN_SPLIT     (1024LL * 1024)       /* a split leaves at least this much to each side */
/* Bytes gathered before each write: writing every small read capped a PS5 downloader near 8 MB/s,
 * 1 MiB writes reached 137 MB/s (ps5-patchdl issue 17, PS5 13.60, Oct) */
#define BUF_SIZE      (1024 * 1024)
/* Where a file is written in order, each connection takes the next chunk and holds it in memory until
 * everything before it is on disk. A write past the end of an exFAT file first fills the gap with zeros:
 * the last of 32 segments made the drive zero most of the file while every connection waited
 * (issue 7, USB drive, Dec). */
#define CHUNK         (4 * 1024 * 1024)
#define HOLE_WAIT_MS  5000                  /* how long a part nobody works on may hold the others back */
#define MAX_TRIES     6                     /* failures in a row before a connection gives up */
#define MAX_ROUNDS    2                     /* rounds of connections with no progress before failing */
#define SPACE_MARGIN  (16LL * 1024 * 1024)
#define PAGE_MSG      "the link opens a web page, not a file"
#define DEFAULT_CONNS     32
#define AUTO_START_CONNS  8
#define AUTO_TB_MAX       4
#define AUTO_EVAL_MS      20000             /* 20 s useful-speed evaluation interval */
#define AUTO_SETTLE_MS    5000              /* warmup after changing worker count */
#define AUTO_COOLDOWN_MS     120000         /* base wait before probing higher again */
#define AUTO_COOLDOWN_MAX_MS 900000         /* max wait (15 min) after repeated flat probes */
#define HEDGE_MIN_MS         4000           /* min wait before hedging a stuck head chunk */
#define HEDGE_MAX_MS         12000          /* max wait before hedging a stuck head chunk */
#define HEDGE_DEFAULT_MS     6000           /* wait before first chunk timing sample exists */
#define AUTO_GAIN_PCT     112               /* +12% useful speed needed to accept/continue scaling up */
#define AUTO_PROBE_DROP   90                /* < 90% of best while probing reverts immediately */
#define AUTO_STEADY_DROP  80                /* < 80% of best in steady state triggers strike */
#define AUTO_DROP_STRIKES 2                 /* consecutive steady drop windows before reducing */
#define AUTO_FAST_MS      1000              /* fast reaction window for refused connections */
#define MAX_REFRESH       3                 /* new links asked for in a run without progress */
#define OPTS_MSG          "the cookie and the other headers must be one line each"

static const int k_auto_steps[] = { 1, 2, 4, 8, 16, 32, 64 };
#define AUTO_STEPS_COUNT ((int)(sizeof(k_auto_steps) / sizeof(k_auto_steps[0])))

enum { ST_QUEUED, ST_RUNNING, ST_PAUSED, ST_DONE, ST_FAILED };
static const char *const k_state[] = { "queued", "running", "paused", "done", "failed" };
enum { STOP_NONE, STOP_PAUSE, STOP_CANCEL, STOP_SHUTDOWN, STOP_FATAL };

typedef struct {
    long long start, pos, end;  /* end is inclusive, -1 while the size is unknown */
    int owner;                  /* the worker on it, -1 for none */
} seg_t;

typedef struct dl dl_t;

typedef struct {
    char *buf;
    int si;
    long long off, len, ready;
    int is_hedge, superseded;
} block_t;

typedef struct {
    pthread_t thread;
    int count, draining;
    long long head_off, head_since;
    int hedge_si, hedge_worker;
    long long hedge_off, hedge_len;
    long long chunk_ms_ema;
    long long hedges_started, hedges_won;
    int hedge_ms_override;
    block_t blocks[DL_MAX_CONNS];
} window_t;

typedef struct {
    dl_t *d;
    int idx;
    pthread_t th;
    int started, joinable;
    volatile int finished, retire;
    http_conn_t *conn;          /* under g_lock, so it can be aborted */
    char name[8];
} worker_t;

typedef struct {
    int enabled, target, cap;
    int best_conns, probing, prev_conns;
    int drop_strikes, flat_probes, settling;
    double best_speed;
    long long changed_at, cooldown_until;
    long long win_t, win_done, win_recv;
    long long win_writes, win_write_ms, win_wait_ms, win_idle_ms;
    long long win_refused, win_errs, last_refused;
    int eval_ms, settle_ms, cooldown_ms, cooldown_max_ms;
} auto_t;

struct dl {
    int used, id;
    char url[HTTP_URL_MAX];
    char link[HTTP_URL_MAX];    /* the file's link: url, or what its site's page leads to */
    char final_url[HTTP_URL_MAX];
    char dir[FS_PATH_MAX];
    char name[256];
    http_opts_t opts;           /* never logged nor shown; forgotten when the file is complete */
    int conns, auto_conns, insecure;
    int auto_cap, target_conns;
    int state;
    char error[192];
    int cert_error;
    int page_error;             /* the link gave a web page, not a file */
    int open;                   /* the user just gave this link: if it is a page, it is opened */
    int looked;                 /* a queued link was already looked at */
    long long size;
    int ranges;
    char etag[128], lastmod[64];
    seg_t seg[MAX_SEG];
    int nseg;
    int invalid_part;
    long long wait_ms, write_ms, writes, idle_ms, idle_since;
    long long errs;
    long long done;
    long long recv;             /* bytes received, written or not, for the speed */
    /* while it runs */
    int active, accepted, refused;
    double speed, avg;
    volatile int stop;
    char werr[192];
    int fd;
    int in_order;               /* the drive has no sparse files: write from start to end */
    long long written;          /* in order: the file is written up to here */
    long long chunk;            /* in order: what a connection takes at a time */
    window_t *window;
    worker_t w[DL_MAX_CONNS];
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_space = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_ready = PTHREAD_COND_INITIALIZER;
/* Group waiters by file offset so one USB write need not wake all 64 workers.
 * Timed waits still handle stops and abandoned gaps. */
static pthread_cond_t g_turn[] = {
    PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER,
    PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER
};

static pthread_cond_t *turn_for(const dl_t *d, long long offset)
{
    return &g_turn[(offset / d->chunk) % (sizeof(g_turn) / sizeof(g_turn[0]))];
}
static dl_t g_dl[MAX_DL];
static int g_next_id = 1;
static char g_state_dir[FS_PATH_MAX];
static int g_dirty;
static volatile int g_running;
static pthread_t g_sched;
static pthread_t g_runner;
static int g_runner_busy, g_runner_joinable;
static dl_t *g_runner_dl;
static pthread_t g_look;
static int g_look_busy, g_look_joinable;
static int (*g_open_page)(int id);

/* ---------------------------------------------------------------- helpers */

static dl_t *find(int id)
{
    for (int i = 0; i < MAX_DL; i++)
        if (g_dl[i].used && g_dl[i].id == id) return &g_dl[i];
    return NULL;
}

static void part_path(const dl_t *d, char *out, size_t n, const char *ext)
{
    snprintf(out, n, "%s/%s%s", d->dir, d->name, ext);
}

static int exists(const char *path)
{
    struct stat st;
    return lstat(path, &st) == 0;
}

static int inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (n > 1 && dir[n - 1] == '/') n--;
    return strncmp(path, dir, n) == 0 && (path[n] == 0 || path[n] == '/');
}

static void host_of(const char *url, char *out, size_t n)
{
    const char *s = strstr(url, "://");
    s = s ? s + 3 : url;
    snprintf(out, n, "%.*s", (int)strcspn(s, "/?#"), s);
}

static int is_torbox_host(const char *url)
{
    char host[256];
    if (!url || !url[0]) return 0;
    host_of(url, host, sizeof(host));
    char *colon = strchr(host, ':');
    if (colon) *colon = 0;
    size_t n = strlen(host);
    const char *tb = "torbox.app";
    size_t m = strlen(tb);
    if (n == m && !strcasecmp(host, tb)) return 1;
    return n > m && host[n - m - 1] == '.' && !strcasecmp(host + n - m, tb);
}

static int auto_step_up(int cur)
{
    for (int i = 0; i < AUTO_STEPS_COUNT; i++)
        if (k_auto_steps[i] > cur) return k_auto_steps[i];
    return cur;
}

static int auto_step_down(int cur)
{
    for (int i = AUTO_STEPS_COUNT - 1; i >= 0; i--)
        if (k_auto_steps[i] < cur) return k_auto_steps[i];
    return 1;
}

static int auto_step_floor(int cap)
{
    if (cap < 1) return 1;
    if (cap < AUTO_START_CONNS) return cap;
    for (int i = AUTO_STEPS_COUNT - 1; i >= 0; i--)
        if (k_auto_steps[i] <= cap) return k_auto_steps[i];
    return 1;
}

static long long total_idle_locked(const dl_t *d, long long now)
{
    long long idle = d->idle_ms;
    if (d->idle_since && now > d->idle_since) idle += now - d->idle_since;
    return idle;
}

static void gb(long long bytes, char *out, size_t n)
{
    snprintf(out, n, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
}

static int write_file(const char *path, const char *data, size_t len)
{
    char tmp[FS_PATH_MAX + 8];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return 0;
    int ok = write(fd, data, len) == (ssize_t)len;
    if (close(fd) != 0) ok = 0;
    if (ok && rename(tmp, path) != 0) ok = 0;
    if (!ok) unlink(tmp);
    return ok;
}

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = n >= 0 && n < 4 * 1024 * 1024 ? malloc((size_t)n + 1) : NULL;
    if (buf) {
        size_t got = fread(buf, 1, (size_t)n, f);
        buf[got] = 0;
    }
    fclose(f);
    return buf;
}

/* The download's line in the history */
static void record(const dl_t *d, int done)
{
    char path[FS_PATH_MAX + 300], host[256];
    host_of(d->url, host, sizeof(host));
    part_path(d, path, sizeof(path), "");
    history_add(d->id, d->name[0] ? d->name : host, path, d->size, done);
}

/* ---------------------------------------------------------------- saved state */

static const struct { const char *key; size_t at, size; } k_opt[] = {
    { "cookie", offsetof(http_opts_t, cookie), sizeof(((http_opts_t *)0)->cookie) },
    { "auth", offsetof(http_opts_t, auth), sizeof(((http_opts_t *)0)->auth) },
    { "referer", offsetof(http_opts_t, referer), sizeof(((http_opts_t *)0)->referer) },
    { "agent", offsetof(http_opts_t, agent), sizeof(((http_opts_t *)0)->agent) },
};

static char *opt_of(dl_t *d, int k)
{
    return (char *)&d->opts + k_opt[k].at;
}

/* queue.json: the list. Called with g_lock held. */
static void save_queue_locked(void)
{
    jb_t b;
    char path[FS_PATH_MAX + 16];
    jb_init(&b);
    jb_printf(&b, "{\"next_id\":%d,\"downloads\":[", g_next_id);
    int first = 1;
    for (int i = 0; i < MAX_DL; i++) {
        dl_t *d = &g_dl[i];
        if (!d->used) continue;
        int st = d->state == ST_RUNNING ? ST_QUEUED : d->state;
        jb_printf(&b, "%s{\"id\":%d,\"url\":", first ? "" : ",", d->id);
        jb_str(&b, d->url);
        jb_printf(&b, ",\"dir\":");
        jb_str(&b, d->dir);
        jb_printf(&b, ",\"name\":");
        jb_str(&b, d->name);
        jb_printf(&b, ",\"conns\":%d,\"auto_conns\":%d,\"insecure\":%d,\"state\":\"%s\",\"size\":%lld,\"done\":%lld,\"error\":",
                  d->conns, d->auto_conns, d->insecure, k_state[st], d->size, d->done);
        jb_str(&b, d->error);
        for (int k = 0; k < 4; k++) {
            if (!opt_of(d, k)[0]) continue;
            jb_printf(&b, ",\"%s\":", k_opt[k].key);
            jb_str(&b, opt_of(d, k));
        }
        jb_printf(&b, ",\"cert_error\":%d,\"page_error\":%d}", d->cert_error, d->page_error);
        first = 0;
    }
    jb_printf(&b, "]}\n");
    snprintf(path, sizeof(path), "%s/queue.json", g_state_dir);
    if (!b.failed && !write_file(path, b.buf, b.len)) log_line("dl: queue.json not written (%s)", strerror(errno));
    jb_free(&b);
    g_dirty = 0;
}

/* <name>.part.json: what is done. Built under g_lock, written outside it. */
static void save_part(dl_t *d)
{
    jb_t b;
    char path[FS_PATH_MAX + 300];
    jb_init(&b);
    pthread_mutex_lock(&g_lock);
    jb_printf(&b, "{\"size\":%lld,\"ranges\":%d,\"etag\":", d->size, d->ranges);
    jb_str(&b, d->etag);
    jb_printf(&b, ",\"lastmod\":");
    jb_str(&b, d->lastmod);
    jb_printf(&b, ",\"segs\":[");
    for (int i = 0; i < d->nseg; i++)
        jb_printf(&b, "%s[%lld,%lld,%lld]", i ? "," : "", d->seg[i].start, d->seg[i].pos, d->seg[i].end);
    jb_printf(&b, "]}\n");
    part_path(d, path, sizeof(path), ".part.json");
    pthread_mutex_unlock(&g_lock);
    if (!b.failed) write_file(path, b.buf, b.len);
    jb_free(&b);
}

static void load_part(dl_t *d)
{
    char path[FS_PATH_MAX + 300];
    part_path(d, path, sizeof(path), ".part.json");
    char *s = read_file(path);
    if (!s) return;
    d->size = json_num(s, "size", -1);
    d->ranges = json_bool(s, "ranges", 0);
    json_str(s, "etag", d->etag, sizeof(d->etag));
    json_str(s, "lastmod", d->lastmod, sizeof(d->lastmod));
    const char *arr = json_get(s, "segs"), *item, *p = arr;
    d->nseg = 0;
    d->done = 0;
    long long remaining = 0;
    while (p && *p != ']' && d->nseg < MAX_SEG && (p = json_next(p, &item)) != NULL) {
        long long v[3];
        const char *q = item + 1;
        int k = 0;
        for (; k < 3; k++) {
            char *end;
            v[k] = strtoll(q, &end, 10);
            if (end == q || *end != (k == 2 ? ']' : ',')) break;
            q = end + 1;
        }
        if (*item != '[' || k < 3 || q != p || v[0] < 0 || v[1] < v[0] || v[2] < 0 || v[2] >= d->size ||
            v[0] > v[2] || v[1] > v[2] + 1) {
            d->invalid_part = 1;
            break;
        }
        for (int i = 0; i < d->nseg; i++)
            if (v[0] <= d->seg[i].end && v[2] >= d->seg[i].start) d->invalid_part = 1;
        seg_t *sg = &d->seg[d->nseg++];
        sg->start = v[0];
        sg->pos = v[1];
        sg->end = v[2];
        sg->owner = -1;
        long long left = sg->end - sg->pos + 1;
        if (left > d->size - remaining) d->invalid_part = 1;
        else remaining += left;
    }
    if (!d->nseg || !p || *p != ']') d->invalid_part = 1;
    if (!d->invalid_part) d->done = d->size - remaining;
    free(s);
}

static void load_queue(void)
{
    char path[FS_PATH_MAX + 16];
    memset(g_dl, 0, sizeof(g_dl));
    for (int i = 0; i < MAX_DL; i++) g_dl[i].fd = -1;
    snprintf(path, sizeof(path), "%s/queue.json", g_state_dir);
    char *s = read_file(path);
    if (!s) return;
    g_next_id = (int)json_num(s, "next_id", 1);
    const char *p = json_get(s, "downloads"), *item;
    int n = 0;
    while (p && n < MAX_DL && (p = json_next(p, &item)) != NULL) {
        dl_t *d = &g_dl[n];
        char st[16];
        memset(d, 0, sizeof(*d));
        d->id = (int)json_num(item, "id", 0);
        if (d->id <= 0 || !json_str(item, "url", d->url, sizeof(d->url)) || !json_str(item, "dir", d->dir, sizeof(d->dir)))
            continue;
        json_str(item, "name", d->name, sizeof(d->name));
        d->auto_conns = json_bool(item, "auto_conns", 0);
        d->conns = (int)json_num(item, "conns", d->auto_conns ? AUTO_START_CONNS : DEFAULT_CONNS);
        if (d->conns <= 0) d->conns = d->auto_conns ? AUTO_START_CONNS : DEFAULT_CONNS;
        if (d->conns > DL_MAX_CONNS) d->conns = DL_MAX_CONNS;
        d->insecure = json_bool(item, "insecure", 0);
        d->size = json_num(item, "size", -1);
        d->done = json_num(item, "done", 0);
        json_str(item, "error", d->error, sizeof(d->error));
        d->cert_error = json_bool(item, "cert_error", 0);
        d->page_error = json_bool(item, "page_error", 0);
        for (int k = 0; k < 4; k++) json_str(item, k_opt[k].key, opt_of(d, k), k_opt[k].size);
        json_str(item, "state", st, sizeof(st));
        d->state = ST_QUEUED;
        for (int k = 0; k < 5; k++)
            if (!strcmp(st, k_state[k])) d->state = k == ST_RUNNING ? ST_QUEUED : k;
        if (d->state != ST_DONE && d->name[0]) load_part(d);
        d->fd = -1;
        d->used = 1;
        if (d->state == ST_DONE) record(d, 1);  /* finished before there was a history */
        if (d->id >= g_next_id) g_next_id = d->id + 1;
        n++;
    }
    free(s);
    log_line("dl: %d download(s) in the queue", n);
}

/* ---------------------------------------------------------------- workers */

/* A segment for worker idx: one nobody works on, or the second half of the largest one left.
 * Returns its index or -1. Called with g_lock held. */
static int acquire_chunk_locked(dl_t *d, int idx);

static int acquire_locked(dl_t *d, int idx)
{
    if (d->in_order && d->ranges && d->size > 0) return acquire_chunk_locked(d, idx);
    for (int i = 0; i < d->nseg; i++) {
        seg_t *s = &d->seg[i];
        if (s->owner < 0 && (s->end < 0 || s->pos <= s->end)) {
            s->owner = idx;
            return i;
        }
    }
    if (!d->ranges || d->nseg >= MAX_SEG) return -1;
    int best = -1;
    long long best_left = 0;
    for (int i = 0; i < d->nseg; i++) {
        seg_t *s = &d->seg[i];
        if (s->owner < 0 || s->end < 0) continue;
        long long left = s->end - s->pos + 1;
        if (left > best_left) {
            best_left = left;
            best = i;
        }
    }
    if (best < 0 || best_left < 2 * MIN_SPLIT) return -1;
    seg_t *old = &d->seg[best], *s = &d->seg[d->nseg];
    long long mid = old->pos + best_left / 2;
    s->start = s->pos = mid;
    s->end = old->end;
    s->owner = idx;
    old->end = mid - 1;
    return d->nseg++;
}

/* In order: the first chunk of what nobody works on, lowest first. A finished segment's slot is reused,
 * so the list stays short: a 126 GB file is 32000 chunks, and with the slots full one connection took all
 * that was left (PS5, 20 Dec). Called with g_lock held. */
static int acquire_chunk_locked(dl_t *d, int idx)
{
    int lo = -1, slot = -1;
    for (int i = 0; i < d->nseg; i++) {
        seg_t *s = &d->seg[i];
        if (s->owner >= 0) continue;
        if (s->pos > s->end) {
            if (slot < 0) slot = i;
        } else if (lo < 0 || s->pos < d->seg[lo].pos) {
            lo = i;
        }
    }
    if (lo < 0) return -1;
    seg_t *s = &d->seg[lo];
    if (s->end - s->pos + 1 <= d->chunk || (slot < 0 && d->nseg >= MAX_SEG)) {
        s->owner = idx;
        return lo;
    }
    if (slot < 0) slot = d->nseg++;
    seg_t *c = &d->seg[slot];
    c->start = c->pos = s->pos;
    c->end = s->pos + d->chunk - 1;
    c->owner = idx;
    s->start = s->pos = s->pos + d->chunk;
    return slot;
}

/* In order: waits until everything before at is on disk. Returns 1 then, 0 when the download stops first,
 * and -1 when a part before at has had nobody on it for a while (its connection gave up) and the caller is
 * the nearest connection above it: the caller leaves its own chunk and takes that part, or every connection
 * would wait for it. Only the nearest, and only after a while, so that one hole does not make every waiting
 * connection throw its chunk away. */
static int wait_turn(dl_t *d, long long at)
{
    long long hole_since = 0;
    pthread_mutex_lock(&g_lock);
    while (d->in_order && at > d->written && !d->stop) {
        int hole = -1;
        for (int i = 0; i < d->nseg; i++) {
            const seg_t *s = &d->seg[i];
            if (s->owner < 0 && s->pos <= s->end && s->pos < at && (hole < 0 || s->pos < d->seg[hole].pos)) hole = i;
        }
        if (hole >= 0) {
            int nearest = 1;
            for (int i = 0; i < d->nseg; i++) {
                const seg_t *s = &d->seg[i];
                if (s->owner >= 0 && s->pos <= s->end && s->pos > d->seg[hole].pos && s->pos < at) nearest = 0;
            }
            long long now = now_ms();
            if (!hole_since) hole_since = now;
            if (nearest && now - hole_since >= HOLE_WAIT_MS) {
                pthread_mutex_unlock(&g_lock);
                return -1;
            }
        } else {
            hole_since = 0;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(turn_for(d, at), &g_lock, &ts);
    }
    int go = !d->stop;
    pthread_mutex_unlock(&g_lock);
    return go;
}

static void release(dl_t *d, int si)
{
    pthread_mutex_lock(&g_lock);
    if (si >= 0) d->seg[si].owner = -1;
    pthread_mutex_unlock(&g_lock);
}

static void set_werr(dl_t *d, const char *msg)
{
    pthread_mutex_lock(&g_lock);
    snprintf(d->werr, sizeof(d->werr), "%s", msg);
    pthread_mutex_unlock(&g_lock);
}

/* Waits sec seconds, or less when the download is stopped. */
static void backoff(dl_t *d, int sec)
{
    for (int i = 0; i < sec * 10 && !d->stop; i++) sleep_ms(100);
}

static int write_at(dl_t *d, const char *buf, long long len, long long off)
{
    long long w = 0;
#ifndef __PROSPERO__
    if (getenv("PS5DM_WRITE_MS")) sleep_ms(atoi(getenv("PS5DM_WRITE_MS")));  /* host tests: a slow drive */
#endif
    while (w < len) {
        ssize_t k = pwrite(d->fd, buf + w, (size_t)(len - w), (off_t)(off + w));
        if (k <= 0) {
            char msg[192];
            snprintf(msg, sizeof(msg), "cannot write the file: %s", errno == ENOSPC ? "drive full" : strerror(errno));
            pthread_mutex_lock(&g_lock);
            snprintf(d->error, sizeof(d->error), "%s", msg);
            d->stop = STOP_FATAL;
            pthread_mutex_unlock(&g_lock);
            log_line("dl %d: %s", d->id, msg);
            return 0;
        }
        w += k;
    }
    return 1;
}

/* The speed limit: all connections take turns on one clock. Each waits until the bytes it read have
 * been paid for. */
#define LIMIT_READ (64 * 1024)

static long long g_reserved;  /* what torrents keep of it */

void dl_set_reserved(long long bytes)
{
    __atomic_store_n(&g_reserved, bytes, __ATOMIC_RELAXED);
}

static void pace(dl_t *d, long long bytes)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static long long free_at, for_limit;   /* microseconds */
    long long limit = settings_limit();
    if (limit <= 0) return;
    long long now = now_ms() * 1000;
    pthread_mutex_lock(&lock);
    if (free_at < now || for_limit != limit) free_at = now;
    for_limit = limit;
    long long reserved = __atomic_load_n(&g_reserved, __ATOMIC_RELAXED);
    free_at += bytes * 1000000 / (reserved < limit ? limit - reserved : limit);
    long long wait = free_at - now;
    pthread_mutex_unlock(&lock);
    while (wait > 0 && !d->stop && settings_limit() == limit) {
        sleep_ms(wait < 100000 ? (int)(wait / 1000) + 1 : 100);
        wait -= 100000;
    }
}

/* Downloads one segment (or a hedged head chunk when hedge_b != NULL) until it is done,
 * the server refuses or it fails too often. Returns 1 when the worker may continue, 0 to stop. */
static int work_segment(worker_t *w, http_sess_t *sess, int si, char *buf, size_t size, long long *queued, block_t *hedge_b,
                        long long h_pos, long long h_end)
{
    dl_t *d = w->d;
    int fails = 0, use_original = 0;
    for (;;) {
        if (d->stop) return 0;
        long long pos, end;
        if (hedge_b) {
            pthread_mutex_lock(&g_lock);
            int drop = hedge_b->superseded || d->done != h_pos;
            pthread_mutex_unlock(&g_lock);
            if (drop) return 1;
            pos = h_pos;
            end = h_end;
        } else {
            pthread_mutex_lock(&g_lock);
            pos = d->seg[si].pos;
            end = d->seg[si].end;
            pthread_mutex_unlock(&g_lock);
            if (end >= 0 && pos > end) return 1;
        }

        http_info_t info;
        int ignored_range = 0;
        const char *url = use_original ? d->link : d->final_url;
        http_conn_t *c = http_get_reuse(sess, url, d->ranges ? pos : -1, d->ranges ? end : -1, d->insecure, &d->opts, d->url,
                                        &info, NULL, 0);
        if (c && info.page) {
            /* It was a file when the download started: a link that works once, or has expired */
            http_close_reuse(c, 0);
            c = NULL;
            ignored_range = 1;
            d->page_error = 1;
            snprintf(info.error, sizeof(info.error), "%s", PAGE_MSG);
        }
        if (c && d->ranges && (info.status != 206 || info.range_start != pos)) {
            http_close_reuse(c, 0);
            c = NULL;
            ignored_range = 1;
            snprintf(info.error, sizeof(info.error), "the server ignored the range (HTTP %d)", info.status);
        }
        if (!c) {
            if (hedge_b) {
                pthread_mutex_lock(&g_lock);
                int drop = hedge_b->superseded || d->done != h_pos;
                pthread_mutex_unlock(&g_lock);
                if (drop || d->stop) return !d->stop;
                /* A hedge only gets one shot: don't hold a free worker retrying the slow head */
                return 1;
            }
            /* A signed redirect target can expire: go through the pasted link again */
            if (info.status == 403 && !use_original && strcmp(d->link, d->final_url)) {
                use_original = 1;
                continue;
            }
            int limit = ignored_range || info.status == 403 || info.status == 429 || info.status == 503 ||
                        info.status == 509;
            pthread_mutex_lock(&g_lock);
            int others = d->active;
            pthread_mutex_unlock(&g_lock);
            if (limit && others > 0) {
                pthread_mutex_lock(&g_lock);
                d->refused++;
                snprintf(d->werr, sizeof(d->werr), "%s", info.error);
                if (d->seg[si].owner == w->idx) d->seg[si].owner = -1;
                pthread_mutex_unlock(&g_lock);
                log_line("dl %d: connection %d refused (%s); going on with %d", d->id, w->idx + 1, info.error, others);
                return 0;
            }
            pthread_mutex_lock(&g_lock);
            d->errs++;
            pthread_mutex_unlock(&g_lock);
            if (w->retire) {
                release(d, si);
                return 0;
            }
            set_werr(d, info.error);
            if (++fails >= MAX_TRIES) {
                log_line("dl %d: connection %d gave up after %d tries: %s", d->id, w->idx + 1, fails, info.error);
                release(d, si);
                return 0;
            }
            log_line("dl %d: connection %d try %d failed: %s", d->id, w->idx + 1, fails, info.error);
            backoff(d, fails < 5 ? 1 << fails : 30);
            continue;
        }

        pthread_mutex_lock(&g_lock);
        w->conn = c;
        d->active++;
        if (d->active > d->accepted) d->accepted = d->active;
        pthread_mutex_unlock(&g_lock);

        /* Reads gather in buf and are written in one go when it is full, when the segment ends
         * and when the connection stops. The segment's pos (what the state file calls done) moves
         * only when bytes are on disk. */
        long long got = 0, at = pos;
        size_t fill = 0;
        int ended = 0, broken = 0, seg_done = 0, give_way = 0, superseded = 0, eof_ok = 0;
        while (!seg_done) {
            if (d->stop) break;
            if (d->window) {
                pthread_mutex_lock(&g_lock);
                for (int bi = 0; bi < d->window->count; bi++) {
                    if (d->window->blocks[bi].buf == buf && d->window->blocks[bi].superseded) {
                        superseded = 1;
                        break;
                    }
                }
                pthread_mutex_unlock(&g_lock);
                if (superseded) break;
            }
            size_t room = size - fill;
            if (d->window && end >= 0 && at + (long long)fill + (long long)room - 1 > end)
                room = (size_t)(end - (at + (long long)fill) + 1);
            if (settings_limit() > 0 && room > LIMIT_READ) room = LIMIT_READ;
            int n = d->stop ? 0 : http_read(c, buf + fill, room);
            if (n > 0) {
                fill += (size_t)n;
                pace(d, n);
                pthread_mutex_lock(&g_lock);
                d->recv += n;
                pthread_mutex_unlock(&g_lock);
            }
            if (n == 0 && !d->stop) {
                ended = 1;
                eof_ok = 1;
            }
            if (n < 0) broken = 1;
            int win_full = d->window && end >= 0 && at + (long long)fill - 1 >= end;
            if (fill == size || win_full || n <= 0) {
                long long e;
                if (hedge_b) {
                    e = end;
                } else {
                    pthread_mutex_lock(&g_lock);
                    e = d->seg[si].end;
                    pthread_mutex_unlock(&g_lock);
                }
                long long k = (long long)fill;
                if (e >= 0 && at + k - 1 > e) k = e - at + 1;  /* split off while reading */
                if (k > 0 && d->window) {
                    if (!eof_ok && e >= 0 && at + k - 1 == e && info.length == e - pos + 1 && !d->stop) {
                        char eof_b;
                        eof_ok = http_read(c, &eof_b, 1) == 0;
                    }
                    *queued = k;
                    break;
                }
                if (k > 0) {
                    long long start = now_ms();
                    int turn = d->in_order ? wait_turn(d, at) : 1;
                    long long ready = now_ms();
                    give_way = turn < 0;
                    if (turn <= 0 || !write_at(d, buf, k, at)) break;
                    long long finished = now_ms();
                    pthread_mutex_lock(&g_lock);
                    d->wait_ms += ready - start;
                    d->write_ms += finished - ready;
                    d->writes++;
                    d->seg[si].pos = at + k;
                    d->done += k;
                    if (d->in_order && at + k > d->written) {
                        d->written = at + k;
                        pthread_cond_broadcast(turn_for(d, d->written));
                    }
                    pthread_mutex_unlock(&g_lock);
                    got += k;
                    if (w->retire) {
                        give_way = 1;
                        at += (long long)fill;
                        fill = 0;
                        break;
                    }
                }
                at += (long long)fill;
                fill = 0;
                if (e >= 0 && at > e) seg_done = 1;
            }
            if (n <= 0) break;
        }

        pthread_mutex_lock(&g_lock);
        w->conn = NULL;
        d->active--;
        long long p = hedge_b ? (at + *queued) : d->seg[si].pos;
        long long e = hedge_b ? end : d->seg[si].end;
        if (!hedge_b && ended && e < 0) {
            /* No size from the server: the end of the body is the end of the file */
            d->seg[si].end = p - 1;
            d->size = p;
            e = p - 1;
        }
        pthread_mutex_unlock(&g_lock);
        int reusable = eof_ok && !d->stop && !w->retire && !superseded && (d->window ? *queued > 0 : (e >= 0 && p > e));
        http_close_reuse(c, reusable);
        if (d->stop) return 0;
        if (superseded) return 1;
        if (*queued) return 1;
        if (e >= 0 && p > e) return 1;
        if (give_way) return 1;  /* the worker lets the chunk go */
        if (hedge_b) return 1;

        pthread_mutex_lock(&g_lock);
        d->errs++;
        pthread_mutex_unlock(&g_lock);
        if (w->retire) {
            release(d, si);
            return 0;
        }
        if (got > 0) fails = 0;
        if (!d->ranges) {
            /* Without ranges a cut connection starts over */
            pthread_mutex_lock(&g_lock);
            d->done -= d->seg[si].pos - d->seg[si].start;
            d->seg[si].pos = d->seg[si].start;
            pthread_mutex_unlock(&g_lock);
        }
        char msg[96];
        snprintf(msg, sizeof(msg), "the connection %s", broken ? "failed while reading" : "was closed early");
        set_werr(d, msg);
        if (++fails >= MAX_TRIES) {
            log_line("dl %d: connection %d gave up: %s", d->id, w->idx + 1, msg);
            release(d, si);
            return 0;
        }
        backoff(d, 1);
    }
}

static int window_target(const dl_t *d, int workers)
{
    int capacity = workers + (workers < 16 ? workers : 16);
    if (capacity > DL_MAX_CONNS) capacity = DL_MAX_CONNS;
    if (d->size > 0 && d->done < d->size) {
        long long chunks = (d->size - d->done - 1) / d->chunk + 1;
        if (chunks < capacity) capacity = (int)chunks;
    }
    return capacity;
}

static int head_unclaimed_locked(const dl_t *d)
{
    for (int i = 0; i < d->nseg; i++) {
        const seg_t *s = &d->seg[i];
        if (s->owner < 0 && s->pos <= s->end && s->pos == d->done) return 1;
    }
    return 0;
}

static long long hedge_delay_ms(const window_t *q)
{
    if (q->hedge_ms_override > 0) return q->hedge_ms_override;
    if (q->chunk_ms_ema <= 0) return HEDGE_DEFAULT_MS;
    long long wait = q->chunk_ms_ema * 3;
    if (wait < HEDGE_MIN_MS) wait = HEDGE_MIN_MS;
    if (wait > HEDGE_MAX_MS) wait = HEDGE_MAX_MS;
    return wait;
}

/* Races a stuck head chunk when a free buffer is available so one slow socket cannot stall the whole queue. */
static block_t *try_hedge_locked(dl_t *d, worker_t *w)
{
    window_t *q = d->window;
    if (!q || d->stop || w->retire || q->hedge_si >= 0) return NULL;
    long long now = now_ms();
    for (int i = 0; i < q->count; i++) {
        if (q->blocks[i].len > 0 && q->blocks[i].off == d->done) {
            q->head_off = d->done;
            q->head_since = 0;
            return NULL;
        }
    }
    if (q->head_off != d->done || q->head_since == 0) {
        q->head_off = d->done;
        q->head_since = now;
        return NULL;
    }
    if (now - q->head_since < hedge_delay_ms(q)) return NULL;
    int head_si = -1;
    for (int i = 0; i < d->nseg; i++) {
        const seg_t *s = &d->seg[i];
        if (s->owner >= 0 && s->owner != w->idx && s->pos <= s->end && s->pos == d->done) {
            head_si = i;
            break;
        }
    }
    if (head_si < 0) return NULL;
    int free_i = -1;
    for (int i = 0; i < q->count; i++) {
        if (q->blocks[i].si < 0) {
            free_i = i;
            break;
        }
    }
    if (free_i < 0) return NULL;
    block_t *b = &q->blocks[free_i];
    b->si = head_si;
    b->off = d->seg[head_si].pos;
    b->len = 0;
    b->ready = 0;
    b->is_hedge = 1;
    b->superseded = 0;
    q->hedge_si = head_si;
    q->hedge_worker = w->idx;
    q->hedge_off = b->off;
    q->hedge_len = d->seg[head_si].end - b->off + 1;
    q->hedges_started++;
    return b;
}

/* Reserve a buffer and the lowest unclaimed offset together. A full window cannot strand the first
 * missing chunk behind later network requests, and an unclaimed head bypasses auto shrink limits. */
static block_t *reserve_block(dl_t *d, worker_t *w)
{
    window_t *q = d->window;
    while (!d->stop && !w->retire) {
        block_t *hb = try_hedge_locked(d, w);
        if (hb) return hb;
        int max_blocks = d->auto_conns ? window_target(d, d->target_conns) : q->count;
        if (max_blocks > q->count) max_blocks = q->count;
        if (max_blocks < 2 && q->count >= 2) max_blocks = 2;
        int used = 0, free_i = -1;
        for (int i = 0; i < q->count; i++) {
            if (q->blocks[i].si >= 0) used++;
            else if (free_i < 0) free_i = i;
        }
        int head_free = head_unclaimed_locked(d);
        /* Keep one spare buffer when possible to rescue/hedge a stalled head chunk */
        int normal_max = max_blocks >= 10 ? max_blocks - 1 : max_blocks;
        if (free_i >= 0 && (head_free || used < normal_max)) {
            int si = acquire_chunk_locked(d, w->idx);
            if (si < 0) return NULL;
            block_t *b = &q->blocks[free_i];
            b->si = si;
            b->off = d->seg[si].pos;
            b->len = 0;
            b->ready = 0;
            b->is_hedge = 0;
            b->superseded = 0;
            return b;
        }
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200 * 1000 * 1000;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&g_space, &g_lock, &ts);
    }
    return NULL;
}

/* Only this thread advances the persisted prefix. A block stays reserved
 * during pwrite, but network workers can fill any other free buffer. */
static void *writer_main(void *arg)
{
    dl_t *d = arg;
    window_t *q = d->window;
    log_thread_name("writer");
    pthread_mutex_lock(&g_lock);
    while (!d->stop) {
        block_t *b = NULL;
        for (int i = 0; i < q->count; i++) {
            block_t *next = &q->blocks[i];
            if (next->len && next->off == d->done && !next->superseded) {
                b = next;
                break;
            }
        }
        if (!b) {
            if (q->draining) break;
            if (q->head_off != d->done || q->head_since == 0) {
                q->head_off = d->done;
                q->head_since = now_ms();
            }
            d->idle_since = now_ms();
            pthread_cond_wait(&g_ready, &g_lock);
            d->idle_ms += now_ms() - d->idle_since;
            d->idle_since = 0;
            continue;
        }
        long long at = d->done;
        long long b_len = b->len;
        long long b_ready = b->ready;
        int b_si = b->si;
        pthread_mutex_unlock(&g_lock);
        long long start = now_ms();
        int ok = write_at(d, b->buf, b_len, at);
        long long finish = now_ms();
        pthread_mutex_lock(&g_lock);
        if (!ok) break;
        seg_t *s = &d->seg[b_si];
        s->pos += b_len;
        s->owner = -1;
        d->done = d->written = s->pos;
        d->wait_ms += start - b_ready;
        d->write_ms += finish - start;
        d->writes++;
        if (q->hedge_si == b_si && q->hedge_off == at) {
            q->hedge_si = -1;
            q->hedge_worker = -1;
        }
        for (int i = 0; i < q->count; i++) {
            if (&q->blocks[i] != b && q->blocks[i].si == b_si && q->blocks[i].off == at)
                q->blocks[i].superseded = 1;
        }
        b->si = -1;
        b->off = -1;
        b->len = 0;
        b->is_hedge = 0;
        b->superseded = 0;
        q->head_off = d->done;
        q->head_since = 0;
        pthread_cond_broadcast(&g_space);
    }
    pthread_cond_broadcast(&g_space);
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void close_window(dl_t *d)
{
    window_t *q = d->window;
    if (!q) return;
    pthread_mutex_lock(&g_lock);
    q->draining = 1;
    pthread_cond_signal(&g_ready);
    pthread_mutex_unlock(&g_lock);
    pthread_join(q->thread, NULL);
    if (q->hedges_started > 0)
        log_line("dl %d: %lld head hedge(s) started, %lld won", d->id, q->hedges_started, q->hedges_won);
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < q->count; i++)
        if (q->blocks[i].si >= 0 && !q->blocks[i].is_hedge && !q->blocks[i].superseded)
            d->seg[q->blocks[i].si].owner = -1;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < q->count; i++) free(q->blocks[i].buf);
    free(q);
    d->window = NULL;
}

static void open_window(dl_t *d, int workers)
{
    if (!d->in_order || !d->ranges || d->size <= 0 || workers < 2) return;
    int capacity = window_target(d, workers);
    if (capacity < 2) return;
    window_t *q = calloc(1, sizeof(*q));
    if (!q) return;
    q->hedge_si = -1;
    q->hedge_worker = -1;
#ifndef __PROSPERO__
    if (getenv("PS5DM_HEDGE_MS")) q->hedge_ms_override = atoi(getenv("PS5DM_HEDGE_MS"));
#endif
    for (int i = 0; i < capacity; i++) {
        q->blocks[i].buf = malloc((size_t)d->chunk);
        if (!q->blocks[i].buf) break;
        q->blocks[i].si = -1;
        q->blocks[i].off = -1;
        q->count++;
    }
    d->window = q;
    if (q->count >= 2 && thread_start(&q->thread, writer_main, d, "writer")) {
        log_line("dl %d: sequential writer, %d buffers of %lld bytes", d->id, q->count, d->chunk);
        return;
    }
    d->window = NULL;
    for (int i = 0; i < q->count; i++) free(q->blocks[i].buf);
    free(q);
    log_line("dl %d: using synchronous writes", d->id);
}

/* Grows the sequential window to match a higher worker target; returns the supported worker limit. */
static int grow_window(dl_t *d, int workers)
{
    window_t *q = d->window;
    if (!q) return workers;
    int want = window_target(d, workers);
    for (;;) {
        pthread_mutex_lock(&g_lock);
        int cur = q->count;
        pthread_mutex_unlock(&g_lock);
        if (cur >= want || d->stop) return workers;
        char *buf = malloc((size_t)d->chunk);
        if (!buf) {
            log_line("dl %d: window growth stopped at %d buffers (out of memory)", d->id, cur);
            return cur < workers ? cur : workers;
        }
        pthread_mutex_lock(&g_lock);
        if (q == d->window && !d->stop && q->count < want && q->count < DL_MAX_CONNS) {
            q->blocks[q->count].buf = buf;
            q->blocks[q->count].si = -1;
            q->blocks[q->count].off = -1;
            q->blocks[q->count].len = 0;
            q->blocks[q->count].ready = 0;
            q->blocks[q->count].is_hedge = 0;
            q->blocks[q->count].superseded = 0;
            q->count++;
            pthread_cond_signal(&g_space);
            buf = NULL;
        }
        pthread_mutex_unlock(&g_lock);
        if (buf) free(buf);
    }
}

/* Frees contiguous idle tail buffers above the reduced worker target's window. */
static void shrink_window(dl_t *d, int workers)
{
    window_t *q = d->window;
    if (!q) return;
    char *to_free[DL_MAX_CONNS];
    int nfree = 0;
    int want = window_target(d, workers);
    if (want < 2) want = 2;
    pthread_mutex_lock(&g_lock);
    while (q->count > want && q->blocks[q->count - 1].si == -1 && q->blocks[q->count - 1].len == 0) {
        q->count--;
        to_free[nfree++] = q->blocks[q->count].buf;
        q->blocks[q->count].buf = NULL;
    }
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < nfree; i++) free(to_free[i]);
}

static int slot_owns_seg_locked(const dl_t *d, int idx)
{
    for (int i = 0; i < d->nseg; i++)
        if (d->seg[i].owner == idx) return 1;
    return 0;
}

static void *worker_main(void *arg);

static int worker_owns_head_locked(const dl_t *d, int idx)
{
    for (int i = 0; i < d->nseg; i++)
        if (d->seg[i].owner == idx && d->seg[i].pos == d->done) return 1;
    return 0;
}

/* Reaps finished workers and adjusts live worker count to target without tearing down the round. */
static void scale_workers(dl_t *d, int target)
{
    if (target < 1) target = 1;
    if (target > DL_MAX_CONNS) target = DL_MAX_CONNS;
    for (int i = 0; i < DL_MAX_CONNS; i++) {
        worker_t *w = &d->w[i];
        if (w->joinable && __atomic_load_n(&w->finished, __ATOMIC_ACQUIRE)) {
            pthread_join(w->th, NULL);
            pthread_mutex_lock(&g_lock);
            w->joinable = w->started = 0;
            w->retire = 0;
            pthread_mutex_unlock(&g_lock);
        }
    }
    int live = 0, shrunk = 0;
    for (int i = 0; i < DL_MAX_CONNS; i++)
        if (d->w[i].joinable && !__atomic_load_n(&d->w[i].finished, __ATOMIC_ACQUIRE) && !d->w[i].retire) live++;

    if (target > live && d->window) {
        int fit = grow_window(d, target);
        if (fit < target) {
            target = fit;
            pthread_mutex_lock(&g_lock);
            if (d->auto_conns && fit < d->auto_cap) d->auto_cap = fit;
            pthread_mutex_unlock(&g_lock);
        }
    }
    pthread_mutex_lock(&g_lock);
    d->target_conns = target;
    pthread_cond_broadcast(&g_space);
    pthread_mutex_unlock(&g_lock);

    while (live > target) {
        int picked = -1;
        pthread_mutex_lock(&g_lock);
        for (int pass = 0; pass < 2 && picked < 0; pass++) {
            for (int i = DL_MAX_CONNS - 1; i >= 0; i--) {
                worker_t *w = &d->w[i];
                if (!w->joinable || __atomic_load_n(&w->finished, __ATOMIC_ACQUIRE) || w->retire) continue;
                /* First pass avoids retiring the worker currently fetching the head chunk */
                if (pass == 0 && d->in_order && worker_owns_head_locked(d, i)) continue;
                picked = i;
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);
        if (picked < 0) break;
        d->w[picked].retire = 1;
        live--;
        shrunk = 1;
    }
    if (shrunk) {
        pthread_mutex_lock(&g_lock);
        pthread_cond_broadcast(&g_space);
        pthread_cond_signal(&g_ready);
        pthread_mutex_unlock(&g_lock);
        shrink_window(d, target);
    }
    while (live < target && !d->stop) {
        int slot = -1;
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < DL_MAX_CONNS; i++) {
            if (!d->w[i].joinable && !slot_owns_seg_locked(d, i)) {
                slot = i;
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);
        if (slot < 0) break;
        worker_t *w = &d->w[slot];
        memset(w, 0, sizeof(*w));
        w->d = d;
        w->idx = slot;
        snprintf(w->name, sizeof(w->name), "dl%d.%d", d->id % 100, slot + 1);
        w->started = w->joinable = thread_start(&w->th, worker_main, w, w->name);
        if (!w->started) {
            w->finished = 1;
            break;
        }
        live++;
    }
}

static void *worker_main(void *arg)
{
    worker_t *w = arg;
    dl_t *d = w->d;
    log_thread_name(w->name);
    size_t size = d->in_order ? (size_t)d->chunk : BUF_SIZE;
    char *buf = d->window ? NULL : malloc(size);
    http_sess_t *sess = http_sess_new();
    if (!d->window && !buf) log_line("dl %d: connection %d has no memory for its buffer", d->id, w->idx + 1);
    while ((buf || d->window) && !d->stop && !w->retire) {
        pthread_mutex_lock(&g_lock);
        block_t *b = d->window ? reserve_block(d, w) : NULL;
        int si = d->window ? (b ? b->si : -1) : acquire_locked(d, w->idx);
        int is_hedge = b ? b->is_hedge : 0;
        long long h_pos = b ? b->off : 0;
        long long h_end = (b && is_hedge) ? (b->off + d->window->hedge_len - 1) : -1;
        if (si < 0 && d->window) pthread_cond_broadcast(&g_space);
        pthread_mutex_unlock(&g_lock);
        if (si < 0) break;
        long long queued = 0, t0 = now_ms();
        int ok = work_segment(w, sess, si, b ? b->buf : buf, size, &queued, is_hedge ? b : NULL, h_pos, h_end);
        long long elapsed = now_ms() - t0;
        if (b) {
            pthread_mutex_lock(&g_lock);
            window_t *q = d->window;
            if (is_hedge) {
                if (q && q->hedge_worker == w->idx) {
                    q->hedge_si = -1;
                    q->hedge_worker = -1;
                }
                if (ok && queued > 0 && !b->superseded && !d->stop && d->done == b->off && d->seg[si].pos == b->off) {
                    b->ready = now_ms();
                    b->len = queued;
                    if (q) q->hedges_won++;
                    /* Abort the slow original fetch so it stops wasting bandwidth */
                    if (q) {
                        for (int i = 0; i < q->count; i++) {
                            if (&q->blocks[i] != b && q->blocks[i].si == si && q->blocks[i].off == b->off)
                                q->blocks[i].superseded = 1;
                        }
                    }
                    int orig = d->seg[si].owner;
                    if (orig >= 0 && orig != w->idx && d->w[orig].conn) http_abort(d->w[orig].conn);
                    pthread_cond_signal(&g_ready);
                } else {
                    b->si = -1;
                    b->off = -1;
                    b->len = 0;
                    b->is_hedge = 0;
                    b->superseded = 0;
                    pthread_cond_broadcast(&g_space);
                }
            } else if (b->superseded) {
                /* A hedge already won this exact chunk: keep going without treating it as an error */
                b->si = -1;
                b->off = -1;
                b->len = 0;
                b->is_hedge = 0;
                b->superseded = 0;
                pthread_cond_broadcast(&g_space);
                ok = 1;
            } else if (ok && queued > 0) {
                if (q && elapsed > 0)
                    q->chunk_ms_ema = q->chunk_ms_ema > 0 ? (q->chunk_ms_ema * 3 + elapsed) / 4 : elapsed;
                b->ready = now_ms();
                b->len = queued;
                if (q && q->hedge_si == si && q->hedge_off == b->off) {
                    int hw = q->hedge_worker;
                    q->hedge_si = -1;
                    q->hedge_worker = -1;
                    for (int i = 0; i < q->count; i++) {
                        if (&q->blocks[i] != b && q->blocks[i].is_hedge && q->blocks[i].si == si && q->blocks[i].off == b->off)
                            q->blocks[i].superseded = 1;
                    }
                    if (hw >= 0 && hw != w->idx && d->w[hw].conn) http_abort(d->w[hw].conn);
                }
                pthread_cond_signal(&g_ready);
            } else {
                if (d->seg[si].owner == w->idx) d->seg[si].owner = -1;
                b->si = -1;
                b->off = -1;
                b->len = 0;
                b->is_hedge = 0;
                b->superseded = 0;
                pthread_cond_broadcast(&g_space);
            }
            pthread_mutex_unlock(&g_lock);
        } else if (ok) release(d, si);
        if (!ok || w->retire) break;
    }
    http_sess_free(sess);
    free(buf);
    __atomic_store_n(&w->finished, 1, __ATOMIC_RELEASE);
    return NULL;
}

/* ---------------------------------------------------------------- one download */

static int complete_locked(const dl_t *d)
{
    if (d->nseg == 0) return 0;
    for (int i = 0; i < d->nseg; i++)
        if (d->seg[i].end < 0 || d->seg[i].pos <= d->seg[i].end) return 0;
    return 1;
}

/* name gets what to call it. Returns 1 when its page is to be opened. */
static int fail_locked(dl_t *d, const char *msg, int cert, char *name, size_t n)
{
    int open = d->open && d->page_error && g_open_page;
    d->state = ST_FAILED;
    snprintf(d->error, sizeof(d->error), "%s", msg);
    d->cert_error = cert;
    d->speed = 0;
    d->open = 0;
    if (d->name[0]) snprintf(name, n, "%s", d->name);
    else host_of(d->url, name, n);
    g_dirty = 1;
    return open;
}

/* Outside the lock: opening the page asks for the download's link */
static void tell_failed(int id, const char *msg, const char *name, int open)
{
    log_line("dl %d: failed: %s", id, msg);
    if (!open || !g_open_page(id)) notify_ps5(ui_text(UI_DL_FAILED), name);
}

static void fail(dl_t *d, const char *msg, int cert)
{
    char name[256];
    pthread_mutex_lock(&g_lock);
    int id = d->id, open = fail_locked(d, msg, cert, name, sizeof(name));
    pthread_mutex_unlock(&g_lock);
    tell_failed(id, msg, name, open);
}

/* A name for the file that is free in its folder and among the other downloads there */
static void pick_name(dl_t *d, const char *wanted)
{
    char clean[256], cand[256], path[FS_PATH_MAX + 300];
    fs_clean_name(wanted, clean, sizeof(clean));
    const char *dot = strrchr(clean, '.');
    size_t stem = dot && dot != clean ? (size_t)(dot - clean) : strlen(clean);
    for (int i = 0; i < 10000; i++) {
        if (i == 0) snprintf(cand, sizeof(cand), "%s", clean);
        else snprintf(cand, sizeof(cand), "%.*s (%d)%s", (int)stem, clean, i, clean + stem);
        int taken = 0;
        snprintf(path, sizeof(path), "%s/%s", d->dir, cand);
        if (exists(path)) taken = 1;
        snprintf(path, sizeof(path), "%s/%s.part", d->dir, cand);
        if (exists(path)) taken = 1;
        pthread_mutex_lock(&g_lock);
        for (int k = 0; k < MAX_DL && !taken; k++)
            if (g_dl[k].used && &g_dl[k] != d && g_dl[k].state != ST_DONE && !strcmp(g_dl[k].dir, d->dir) &&
                !strcmp(g_dl[k].name, cand))
                taken = 1;
        /* Saved with the name at once: a PS5 turned off before the next save found its .part as
         * another file's and started over as "name (1)" (PS5, 17 Dec) */
        if (!taken) {
            snprintf(d->name, sizeof(d->name), "%s", cand);
            g_dirty = 1;
        }
        pthread_mutex_unlock(&g_lock);
        if (!taken) return;
    }
}

static void delete_files(const char *dir, const char *name)
{
    char path[FS_PATH_MAX + 300];
    if (!name[0]) return;
    snprintf(path, sizeof(path), "%s/%s.part", dir, name);
    unlink(path);
    snprintf(path, sizeof(path), "%s/%s.part.json", dir, name);
    unlink(path);
}

/* The end of a run that was paused, cancelled or stopped for shutdown */
static void finish_stopped(dl_t *d, int stop)
{
    if (stop == STOP_CANCEL) {
        delete_files(d->dir, d->name);
        record(d, 0);
        pthread_mutex_lock(&g_lock);
        d->used = 0;
        g_dirty = 1;
        pthread_mutex_unlock(&g_lock);
        log_line("dl %d: cancelled, temporary files deleted", d->id);
        return;
    }
    pthread_mutex_lock(&g_lock);
    d->state = stop == STOP_PAUSE ? ST_PAUSED : ST_QUEUED;
    d->speed = 0;
    g_dirty = 1;
    pthread_mutex_unlock(&g_lock);
    log_line("dl %d: %s at %lld of %lld", d->id, stop == STOP_PAUSE ? "paused" : "stopped for shutdown", d->done, d->size);
}

/* Asks for one byte, to learn the size, whether ranges work, and where redirects end. link is the file's own link,
 * which a site's page link leads to: another place each time, so it is looked up at every start. 0 on an error. */
static int probe(const char *url, int insecure, const http_opts_t *opts, char *link, char *final_url, http_info_t *info)
{
    char err[192];
    int tb = tb_file_link(url, link, HTTP_URL_MAX, err, sizeof(err));
    if (tb < 0) {
        memset(info, 0, sizeof(*info));
        snprintf(info->error, sizeof(info->error), "%s", err);
        return 0;
    }
    if (!tb && !resolve_link(url, insecure, opts, link, HTTP_URL_MAX)) snprintf(link, HTTP_URL_MAX, "%s", url);
    http_conn_t *c = http_get(link, 0, 0, insecure, opts, url, info, final_url, HTTP_URL_MAX);
    if (!c) return 0;
    if (!info->typed && info->status == 200) {
        char head[256];
        int n = http_read(c, head, sizeof(head));
        info->page = n > 0 && http_looks_like_page(head, (size_t)n);
    }
    http_close(c);
    return 1;
}

/* A link given while another download runs is looked at right away, so that a page opens without waiting in line */
static void *look_main(void *arg)
{
    static char url[HTTP_URL_MAX], link[HTTP_URL_MAX], final_url[HTTP_URL_MAX];
    static http_opts_t opts;
    http_info_t info;
    char name[256];
    int id = (int)(intptr_t)arg, insecure = 1, open = 0;
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    int ok = d && d->state == ST_QUEUED;
    if (ok) {
        snprintf(url, sizeof(url), "%s", d->url);
        opts = d->opts;
        insecure = d->insecure;
    }
    pthread_mutex_unlock(&g_lock);
    if (ok) {
        memset(&info, 0, sizeof(info));
        probe(url, insecure, &opts, link, final_url, &info);
        pthread_mutex_lock(&g_lock);
        d = find(id);
        ok = info.page && g_running && d && d->state == ST_QUEUED && !strcmp(d->url, url);
        if (ok) {
            d->page_error = 1;
            open = fail_locked(d, PAGE_MSG, 0, name, sizeof(name));
        }
        pthread_mutex_unlock(&g_lock);
        if (ok) tell_failed(id, PAGE_MSG, name, open);
    }
    memset(&opts, 0, sizeof(opts));
    pthread_mutex_lock(&g_lock);
    g_look_busy = 0;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* Between rounds, with no worker running: asks the site for the file's link again. 1 when the new one
 * gives the same file. */
static int refresh_link(dl_t *d)
{
    static char link[HTTP_URL_MAX], final_url[HTTP_URL_MAX];
    char where[300];
    http_info_t info;
    if (d->stop || !probe(d->url, d->insecure, &d->opts, link, final_url, &info) || info.page) return 0;
    long long size = info.status == 206 && info.range_total > 0 ? info.range_total : -1;
    if (size != d->size || (d->etag[0] && strcmp(d->etag, info.etag)) ||
        (!d->etag[0] && d->lastmod[0] && strcmp(d->lastmod, info.last_modified))) {
        log_line("dl %d: refreshed link did not match the original size or validator", d->id);
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    snprintf(d->link, sizeof(d->link), "%s", link);
    snprintf(d->final_url, sizeof(d->final_url), "%s", final_url);
    pthread_mutex_unlock(&g_lock);
    http_url_for_log(final_url, where, sizeof(where));
    log_line("dl %d: the file's link was asked for again: %s", d->id, where);
    return 1;
}

static void auto_snapshot_locked(auto_t *a, const dl_t *d, long long now)
{
    a->win_t = now;
    a->win_done = d->done;
    a->win_recv = d->recv;
    a->win_writes = d->writes;
    a->win_write_ms = d->write_ms;
    a->win_wait_ms = d->wait_ms;
    a->win_idle_ms = total_idle_locked(d, now);
    a->win_refused = d->refused;
    a->win_errs = d->errs;
}

static void auto_init(auto_t *a, dl_t *d, long long now)
{
    memset(a, 0, sizeof(*a));
    if (!d->auto_conns || !d->ranges) return;
    int tb = is_torbox_host(d->url) || is_torbox_host(d->link) || is_torbox_host(d->final_url);
    a->enabled = 1;
    a->cap = tb ? AUTO_TB_MAX : DL_MAX_CONNS;
    a->target = d->conns > 0 ? d->conns : (tb ? AUTO_TB_MAX : AUTO_START_CONNS);
    if (a->target > a->cap) a->target = a->cap;
    a->eval_ms = AUTO_EVAL_MS;
    a->settle_ms = AUTO_SETTLE_MS;
    a->cooldown_ms = AUTO_COOLDOWN_MS;
    a->cooldown_max_ms = AUTO_COOLDOWN_MAX_MS;
#ifndef __PROSPERO__
    if (getenv("PS5DM_AUTO_MS")) {
        int v = atoi(getenv("PS5DM_AUTO_MS"));
        if (v >= 100) {
            a->eval_ms = v;
            a->settle_ms = v / 4;
            a->cooldown_ms = v * 4;
            a->cooldown_max_ms = v * 16;
        }
    }
#endif
    a->settling = 1;
    a->changed_at = now;
    pthread_mutex_lock(&g_lock);
    d->conns = a->target;
    d->target_conns = a->target;
    d->auto_cap = a->cap;
    auto_snapshot_locked(a, d, now);
    pthread_mutex_unlock(&g_lock);
    if (tb) log_line("dl %d: auto connections capped at %d for TorBox", d->id, a->cap);
    else log_line("dl %d: auto connections starting at %d (up to %d, every %d s)", d->id, a->target, a->cap, a->eval_ms / 1000);
}

static int auto_can_probe(const dl_t *d, int next)
{
    if (next > d->auto_cap) return 0;
    if (d->size <= 0) return 1;
    long long left = d->size - d->done;
    long long need = d->in_order ? (long long)next * d->chunk : (long long)next * MIN_SPLIT;
    return left >= need;
}

/* Evaluates b65 useful speed, write time, wait time, writer idle, refusals and server errors.
 * Returns the new target connection count when it should change, or 0 to stay. */
static int auto_tick(auto_t *a, dl_t *d, int alive, long long now, const char **why_out)
{
    if (!a->enabled || d->stop) return 0;
    pthread_mutex_lock(&g_lock);
    if (d->auto_cap > 0 && d->auto_cap < a->cap) a->cap = d->auto_cap;
    long long done = d->done, recv = d->recv;
    long long writes = d->writes, write_ms = d->write_ms, wait_ms = d->wait_ms;
    long long idle_ms = total_idle_locked(d, now);
    long long refused = d->refused, errs = d->errs;
    int accepted = d->accepted;
    int has_window = d->window != NULL, in_order = d->in_order;
    pthread_mutex_unlock(&g_lock);

    /* Fast reaction when asking for more connections than the server accepts (HTTP 403/429/503/509) */
    if (refused > a->last_refused && accepted > 0 && accepted < a->target && now - a->changed_at >= AUTO_FAST_MS) {
        a->last_refused = refused;
        int prev = a->target;
        int new_cap = auto_step_floor(accepted);
        if (new_cap < 1) new_cap = 1;
        if (new_cap < a->cap) a->cap = new_cap;
        int next = prev > a->cap ? a->cap : auto_step_down(prev);
        if (next < 1) next = 1;
        if (next < a->cap) a->cap = next;
        pthread_mutex_lock(&g_lock);
        d->auto_cap = a->cap;
        d->conns = next;
        g_dirty = 1;
        auto_snapshot_locked(a, d, now);
        pthread_mutex_unlock(&g_lock);
        a->target = next;
        a->probing = 0;
        a->best_speed = 0;
        a->drop_strikes = 0;
        a->cooldown_until = now + a->cooldown_ms;
        a->settling = 1;
        a->changed_at = now;
        if (next != prev) {
            log_line("dl %d: auto %d -> %d (refused): cap %d, %lld refused", d->id, prev, next, a->cap, refused);
            *why_out = "refused";
            return next;
        }
        return 0;
    }

    if (a->settling) {
        if (now - a->changed_at < a->settle_ms) return 0;
        a->settling = 0;
        pthread_mutex_lock(&g_lock);
        auto_snapshot_locked(a, d, now);
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    long long dt = now - a->win_t;
    if (dt < a->eval_ms) return 0;

    long long d_done = done - a->win_done;
    long long d_recv = recv - a->win_recv;
    long long d_writes = writes - a->win_writes;
    long long d_write_ms = write_ms - a->win_write_ms;
    long long d_wait_ms = wait_ms - a->win_wait_ms;
    long long d_idle_ms = idle_ms - a->win_idle_ms;
    long long d_refused = refused - a->win_refused;
    long long d_errs = errs - a->win_errs;
    if (d_idle_ms < 0) d_idle_ms = 0;
    if (d_write_ms < 0) d_write_ms = 0;
    if (d_wait_ms < 0) d_wait_ms = 0;

    pthread_mutex_lock(&g_lock);
    auto_snapshot_locked(a, d, now);
    pthread_mutex_unlock(&g_lock);

    double useful = (double)d_done * 1000.0 / (double)dt;
    double write_pct = 100.0 * (double)d_write_ms / (double)dt;
    double idle_pct = 100.0 * (double)d_idle_ms / (double)dt;
    double mean_write = d_writes > 0 ? (double)d_write_ms / (double)d_writes : 0.0;
    double mean_wait = d_writes > 0 ? (double)d_wait_ms / (double)d_writes : 0.0;

    /* A drive near its limit is the best there is: it stops the growth, and never lowers the
     * connections. Lowering them took a USB drive from 60 to 40 MiB/s (PS5, 21 Dec) */
    int disk_busy = 0;
    if (has_window && d_writes >= 2)
        disk_busy = (write_pct >= 75.0 && idle_pct <= 15.0) || (idle_pct <= 10.0 && mean_wait > mean_write * 2.0 && mean_wait >= 500.0);
    else if (in_order && d_writes >= 2)
        disk_busy = (write_pct >= 85.0) || (mean_wait > mean_write * 2.0 && mean_wait >= 500.0);

    int err_limit = a->target / 4;
    if (err_limit < 2) err_limit = 2;
    int high_errs = d_errs >= err_limit;

    /* Ignore a pure momentary stall unless errors or refusals caused it */
    if (d_done <= 0 && !high_errs && d_refused <= 0) return 0;

    int prev = a->target, next = prev;
    const char *why = NULL;
    int cap_refused = d_refused > 0 && ((accepted > 0 && accepted < prev) || d_refused >= 2);

    if (cap_refused || high_errs) {
        if (cap_refused) {
            int rcap = (accepted > 0 && accepted < prev) ? auto_step_floor(accepted) : auto_step_down(prev);
            if (rcap < a->cap) a->cap = rcap;
            next = prev > a->cap ? a->cap : auto_step_down(prev);
            if (next < a->cap) a->cap = next;
            why = "refused";
        } else {
            next = a->probing ? a->prev_conns : auto_step_down(prev);
            why = "errors";
        }
        a->probing = 0;
        a->best_speed = 0;
        a->drop_strikes = 0;
        a->cooldown_until = now + a->cooldown_ms;
    } else if (a->probing) {
        if (useful >= a->best_speed * ((double)AUTO_GAIN_PCT / 100.0)) {
            a->best_conns = prev;
            a->best_speed = useful;
            a->probing = 0;
            a->drop_strikes = 0;
            a->flat_probes = 0;
            int up = auto_step_up(prev);
            if (up > prev && up <= a->cap && !disk_busy && auto_can_probe(d, up)) {
                a->prev_conns = prev;
                a->probing = 1;
                next = up;
                why = "gain";
            }
        } else {
            next = a->prev_conns > 0 ? a->prev_conns : auto_step_down(prev);
            a->probing = 0;
            a->drop_strikes = 0;
            a->flat_probes++;
            int shift = a->flat_probes > 4 ? 3 : a->flat_probes - 1;
            long long cd = (long long)a->cooldown_ms * (1 << shift);
            if (cd > a->cooldown_max_ms) cd = a->cooldown_max_ms;
            a->cooldown_until = now + cd;
            why = useful < a->best_speed * ((double)AUTO_PROBE_DROP / 100.0) ? "probe_slower" : "probe_flat";
        }
    } else {
        if (a->best_speed <= 0) {
            a->best_conns = prev;
            a->best_speed = useful;
            a->drop_strikes = 0;
            int up = auto_step_up(prev);
            if (now >= a->cooldown_until && !disk_busy && up > prev && up <= a->cap && auto_can_probe(d, up)) {
                a->prev_conns = prev;
                a->probing = 1;
                next = up;
                why = "probe";
            }
        } else if (!disk_busy && useful < a->best_speed * ((double)AUTO_STEADY_DROP / 100.0)) {
            a->drop_strikes++;
            if (a->drop_strikes >= AUTO_DROP_STRIKES && prev > 1 && alive >= prev) {
                next = auto_step_down(prev);
                a->best_speed = 0;
                a->drop_strikes = 0;
                a->cooldown_until = now + a->cooldown_ms;
                why = "drop";
            }
        } else {
            a->drop_strikes = 0;
            if (useful > a->best_speed || disk_busy) {
                a->best_speed = useful;
                a->best_conns = prev;
            }
            int up = auto_step_up(prev);
            if (now >= a->cooldown_until && !disk_busy && up > prev && up <= a->cap && auto_can_probe(d, up)) {
                /* Against the speed of now: the best one may be from when the site was faster */
                a->best_speed = useful;
                a->prev_conns = prev;
                a->probing = 1;
                next = up;
                why = "probe_retry";
            }
        }
    }

    if (next < 1) next = 1;
    if (next > a->cap) next = a->cap;
    (void)d_recv;
    if (next != prev && why) {
        log_line("dl %d: auto %d -> %d (%s): %.2f MiB/s useful, write %.1f%% (mean %.1f ms), wait %.1f ms, idle %.1f%%, refused %lld, errs %lld",
                 d->id, prev, next, why, useful / (1024.0 * 1024.0), write_pct, mean_write, mean_wait, idle_pct, d_refused, d_errs);
        pthread_mutex_lock(&g_lock);
        d->auto_cap = a->cap;
        d->conns = next;
        g_dirty = 1;
        pthread_mutex_unlock(&g_lock);
        a->target = next;
        a->settling = 1;
        a->changed_at = now;
        *why_out = why;
        return next;
    }
    return 0;
}

static void run(dl_t *d)
{
    char where[300], host[256], msg[192];
    http_info_t info;
    long long t_start = now_ms();

    http_url_for_log(d->url, where, sizeof(where));
    host_of(d->url, host, sizeof(host));
    log_line("dl %d: starting %s, %d connection(s)%s%s", d->id, where, d->conns, d->auto_conns ? " (auto)" : "",
             d->insecure ? ", certificate not checked" : "");

    /* 1. Probe */
    if (!probe(d->url, d->insecure, &d->opts, d->link, d->final_url, &info)) {
        d->page_error = info.page;
        if (d->stop) finish_stopped(d, d->stop);
        else fail(d, info.error, info.cert_error);
        return;
    }
    int ranges = info.status == 206 && info.range_total > 0;
    long long size = ranges ? info.range_total : info.status == 200 ? info.length : -1;
    http_url_for_log(d->final_url, where, sizeof(where));
    log_line("dl %d: %s answers HTTP %d, size %lld, ranges %s%s%s", d->id, where, info.status, size, ranges ? "yes" : "no",
             info.etag[0] ? ", ETag " : "", info.etag);

    /* A page: refused before anything on disk is touched, so a resumed download keeps its part */
    if (info.page) {
        d->page_error = 1;
        if (d->stop) finish_stopped(d, d->stop);
        else fail(d, PAGE_MSG, 0);
        return;
    }

    d->open = 0;
    /* 2. Name, and whether what is on disk can be kept */
    if (!d->name[0]) {
        char wanted[256];
        if (!info.filename[0] && !http_url_name(d->final_url, wanted, sizeof(wanted)) &&
            !http_url_name(d->link, wanted, sizeof(wanted)))
            snprintf(wanted, sizeof(wanted), "download");
        pick_name(d, info.filename[0] ? info.filename : wanted);
        log_line("dl %d: file name %s", d->id, d->name);
    }
    char part[FS_PATH_MAX + 300];
    part_path(d, part, sizeof(part), ".part");
    const char *why = NULL;
    pthread_mutex_lock(&g_lock);
    if (d->invalid_part || (!d->nseg && (d->done > 0 || exists(part)))) why = "missing or invalid progress data";
    else if (d->nseg > 0) {
        if (!exists(part)) why = "the temporary file is gone";
        else if (!ranges) why = "the server cannot resume";
        else if (d->size != size) why = "the file size changed on the server";
        else if (d->etag[0] && strcmp(d->etag, info.etag)) why = "the file changed on the server (ETag)";
        else if (!d->etag[0] && d->lastmod[0] && strcmp(d->lastmod, info.last_modified))
            why = "the file changed on the server (Last-Modified)";
    }
    if (why) {
        pthread_mutex_unlock(&g_lock);
        snprintf(msg, sizeof(msg), "resume blocked: %s", why);
        fail(d, msg, 0);
        return;
    }
    int restart = d->nseg == 0;
    d->size = size;
    d->ranges = ranges;
    snprintf(d->etag, sizeof(d->etag), "%s", info.etag);
    snprintf(d->lastmod, sizeof(d->lastmod), "%s", info.last_modified);
    pthread_mutex_unlock(&g_lock);
    if (!restart) log_line("dl %d: resuming at %lld of %lld", d->id, d->done, d->size);
    notify_ps5(ui_text(UI_DL_STARTED), d->name);

    long long free_b = fs_free_bytes(d->dir);
    if (size > 0 && free_b >= 0 && size - d->done + SPACE_MARGIN > free_b) {
        char need[32], have[32];
        gb(size - d->done, need, sizeof(need));
        gb(free_b, have, sizeof(have));
        snprintf(msg, sizeof(msg), "not enough space: needs %s, %s free", need, have);
        fail(d, msg, 0);
        return;
    }

    d->fd = open(part, O_RDWR | (restart ? O_CREAT | O_EXCL : 0), 0666);
    if (d->fd < 0) {
        snprintf(msg, sizeof(msg), "cannot create the file (%s)", strerror(errno));
        fail(d, msg, 0);
        return;
    }
    char fstype[32];
    struct stat st;
    int in_order = fs_writes_in_order(d->dir, fstype, sizeof(fstype));
    long long written = fstat(d->fd, &st) == 0 ? (long long)st.st_size : -1;
    if (!restart) {
        long long first = size;
        for (int i = 0; i < d->nseg; i++) {
            const seg_t *seg = &d->seg[i];
            if (seg->pos > seg->start && seg->pos > written) why = "short partial file";
            if (seg->pos <= seg->end && seg->pos < first) first = seg->pos;
        }
        if (written < d->done || written > size || (in_order && first != d->done)) why = "inconsistent progress";
        if (why) {
            close(d->fd);
            d->fd = -1;
            snprintf(msg, sizeof(msg), "resume blocked: %s", why);
            fail(d, msg, 0);
            return;
        }
    }
    long long chunk = CHUNK;
#ifndef __PROSPERO__
    if (getenv("PS5DM_CHUNK")) chunk = atoll(getenv("PS5DM_CHUNK"));  /* host tests: many chunks in a small file */
#endif
    pthread_mutex_lock(&g_lock);
    d->in_order = in_order;
    d->written = written;
    d->chunk = chunk;
    pthread_mutex_unlock(&g_lock);
    log_line("dl %d: drive %s, %s", d->id, fstype, in_order ? "written in order" : "written where each part goes");

    /* 3. Segments: one per connection, none under 1 MiB */
    pthread_mutex_lock(&g_lock);
    if (d->nseg == 0) {
        int n = 1;
        if (ranges && size > 0 && !d->in_order) {
            n = d->conns;
            while (n > 1 && size / n < MIN_SPLIT) n--;
        }
        long long step = size > 0 ? size / n : 0;
        for (int i = 0; i < n; i++) {
            d->seg[i].start = d->seg[i].pos = step * i;
            d->seg[i].end = size > 0 ? (i == n - 1 ? size - 1 : step * (i + 1) - 1) : -1;
        }
        d->nseg = n;
    }
    for (int i = 0; i < d->nseg; i++) d->seg[i].owner = -1;
    d->accepted = d->refused = 0;
    d->werr[0] = 0;
    pthread_mutex_unlock(&g_lock);
    save_part(d);

    /* 4. Connections, in rounds: a round that ends with work left and some progress starts another
     * with as many connections as the server took */
    long long done_at_start = d->done, last_save = now_ms();
    d->recv = d->done;
    /* The speed of each minute goes to the log: the average at the end hides a slow stretch */
    long long minute_t = last_save, minute_b = d->recv, minute_done = d->done;
    long long minute_writes = 0, minute_write_ms = 0, minute_wait_ms = 0, minute_idle_ms = 0;
    d->wait_ms = d->write_ms = d->writes = d->idle_ms = d->idle_since = d->errs = 0;
    auto_t ac;
    auto_init(&ac, d, last_save);
    long long samples_t[8], samples_b[8];
    int ns = 0, rounds_idle = 0, refreshed = 0, nworkers = ranges ? d->conns : 1;
    for (;;) {
        long long round_start_done = d->done;
        pthread_mutex_lock(&g_lock);
        d->target_conns = nworkers;
        pthread_mutex_unlock(&g_lock);
        open_window(d, nworkers);
        memset(d->w, 0, sizeof(d->w));
        for (int i = 0; i < nworkers; i++) {
            worker_t *w = &d->w[i];
            w->d = d;
            w->idx = i;
            snprintf(w->name, sizeof(w->name), "dl%d.%d", d->id % 100, i + 1);
            w->started = w->joinable = thread_start(&w->th, worker_main, w, w->name);
            if (!w->started) w->finished = 1;
        }
        for (;;) {
            sleep_ms(250);
            long long now = now_ms();
            int alive = 0;
            for (int i = 0; i < DL_MAX_CONNS; i++)
                if (d->w[i].joinable && !__atomic_load_n(&d->w[i].finished, __ATOMIC_ACQUIRE)) alive++;
            pthread_mutex_lock(&g_lock);
            if (d->stop) {
                pthread_cond_broadcast(&g_space);
                pthread_cond_signal(&g_ready);
                for (int i = 0; i < DL_MAX_CONNS; i++)
                    if (d->w[i].conn) http_abort(d->w[i].conn);
            }
            if (ns == 8) {
                memmove(samples_t, samples_t + 1, sizeof(samples_t[0]) * 7);
                memmove(samples_b, samples_b + 1, sizeof(samples_b[0]) * 7);
                ns = 7;
            }
            samples_t[ns] = now;
            samples_b[ns] = d->recv;
            ns++;
            if (ns > 1 && samples_t[ns - 1] > samples_t[0])
                d->speed = (double)(samples_b[ns - 1] - samples_b[0]) * 1000.0 / (double)(samples_t[ns - 1] - samples_t[0]);
            if (now > t_start) d->avg = (double)(d->recv - done_at_start) * 1000.0 / (double)(now - t_start);
            long long recv = d->recv, done = d->done, size = d->size;
            long long writes = d->writes - minute_writes, wait = d->wait_ms - minute_wait_ms, write = d->write_ms - minute_write_ms;
            long long idle_total = total_idle_locked(d, now), idle = idle_total - minute_idle_ms;
            if (now - minute_t >= 60000) {
                minute_writes = d->writes;
                minute_wait_ms = d->wait_ms;
                minute_write_ms = d->write_ms;
                minute_idle_ms = idle_total;
            }
            pthread_mutex_unlock(&g_lock);
            if (ac.enabled && alive > 0 && !d->stop) {
                const char *why = NULL;
                int next = auto_tick(&ac, d, alive, now, &why);
                if (next > 0) {
                    scale_workers(d, next);
                    nworkers = next;
                }
            }
            if (now - minute_t >= 60000) {
                double useful = (double)(done - minute_done) * 1000.0 / (double)(now - minute_t) / (1024.0 * 1024.0);
                log_line("dl %d: %.2f MiB/s useful, %lld writes, mean wait %.1f ms, mean write %.1f ms", d->id,
                         useful, writes, writes ? (double)wait / writes : 0., writes ? (double)write / writes : 0.);
                minute_done = done;
                if (d->window) log_line("dl %d: writer waiting for next block %.1f%%", d->id,
                                        100.0 * (double)idle / (double)(now - minute_t));
                double mbs = (double)(recv - minute_b) * 1000.0 / (double)(now - minute_t) / (1024.0 * 1024.0);
                const double gb = 1024.0 * 1024.0 * 1024.0;
                if (size > 0)
                    log_line("dl %d: %.2f MB/s over the last minute, %.2f of %.2f GB (%lld%%), %d connection(s)", d->id, mbs,
                             (double)done / gb, (double)size / gb, done * 100 / size, alive);
                else
                    log_line("dl %d: %.2f MB/s over the last minute, %.2f GB so far, %d connection(s)", d->id, mbs,
                             (double)done / gb, alive);
                minute_t = now;
                minute_b = recv;
            }
            if (now - last_save >= 2000) {
                save_part(d);
                last_save = now;
            }
            if (!alive) break;
        }
        for (int i = 0; i < DL_MAX_CONNS; i++) {
            if (d->w[i].joinable) {
                pthread_join(d->w[i].th, NULL);
                d->w[i].joinable = d->w[i].started = 0;
            }
        }
        close_window(d);
        pthread_mutex_lock(&g_lock);
        int complete = complete_locked(d);
        int accepted = d->accepted;
        pthread_mutex_unlock(&g_lock);
        if (complete || d->stop) break;
        rounds_idle = d->done > round_start_done ? 0 : rounds_idle + 1;
        /* A link the site gives at each start lasts some hours (TorBox: 3): a new one is asked for */
        if (rounds_idle && refreshed < MAX_REFRESH && strcmp(d->url, d->link) && refresh_link(d)) {
            refreshed++;
            rounds_idle = 0;
        }
        if (rounds_idle >= MAX_ROUNDS) break;
        nworkers = ranges ? (accepted > 0 ? accepted : 1) : 1;
        if (ac.enabled && nworkers > ac.cap) nworkers = ac.cap;
        if (nworkers > d->conns) nworkers = d->conns;
        if (ac.enabled) {
            ac.target = nworkers;
            ac.settling = 1;
            ac.changed_at = now_ms();
        }
        log_line("dl %d: round ended with work left (%s); again with %d connection(s)", d->id,
                 d->werr[0] ? d->werr : "no error", nworkers);
        backoff(d, rounds_idle ? 5 : 1);
    }

    /* 5. The outcome */
    long long secs10 = (now_ms() - t_start) / 100;
    pthread_mutex_lock(&g_lock);
    int complete = complete_locked(d), stop = d->stop;
    double avg = d->avg;
    int accepted = d->accepted, refused = d->refused;
    pthread_mutex_unlock(&g_lock);
    log_line("dl %d: %lld bytes in %lld.%lld s, average %.2f MB/s, %d connection(s) at most, %d refused", d->id,
             d->done - done_at_start, secs10 / 10, secs10 % 10, avg / (1024.0 * 1024.0), accepted, refused);
    http_log_pools();
    if (complete) fsync(d->fd);
    close(d->fd);
    d->fd = -1;

    if (stop == STOP_CANCEL) {
        finish_stopped(d, stop);
        return;
    }
    if (complete) {
        char final_path[FS_PATH_MAX + 300], json[FS_PATH_MAX + 300];
        snprintf(final_path, sizeof(final_path), "%s/%s", d->dir, d->name);
        if (exists(final_path)) {
            char old[256];
            snprintf(old, sizeof(old), "%s", d->name);
            pick_name(d, old);
            snprintf(final_path, sizeof(final_path), "%s/%s", d->dir, d->name);
        }
        part_path(d, json, sizeof(json), ".part.json");
        if (rename(part, final_path) != 0) {
            snprintf(msg, sizeof(msg), "the file is complete but could not be renamed (%s)", strerror(errno));
            fail(d, msg, 0);
            return;
        }
        unlink(json);
        pthread_mutex_lock(&g_lock);
        d->state = ST_DONE;
        record(d, 1);
        memset(&d->opts, 0, sizeof(d->opts));
        d->speed = 0;
        d->error[0] = 0;
        g_dirty = 1;
        pthread_mutex_unlock(&g_lock);
        log_line("dl %d: done: %s", d->id, final_path);
        notify_ps5(ui_text(UI_DL_DONE), d->name);
        return;
    }
    save_part(d);
    if (stop == STOP_PAUSE || stop == STOP_SHUTDOWN) {
        finish_stopped(d, stop);
        return;
    }
    if (stop == STOP_FATAL) {
        fail(d, d->error, 0);
        return;
    }
    fail(d, d->werr[0] ? d->werr : "the server stopped sending", 0);
}

static void *runner_main(void *arg)
{
    dl_t *d = arg;
    run(d);
    pthread_mutex_lock(&g_lock);
    g_runner_busy = 0;
    g_runner_dl = NULL;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static void *sched_main(void *arg)
{
    (void)arg;
    while (g_running) {
        pthread_mutex_lock(&g_lock);
        if (!g_runner_busy && g_runner_joinable) {
            pthread_mutex_unlock(&g_lock);
            pthread_join(g_runner, NULL);
            pthread_mutex_lock(&g_lock);
            g_runner_joinable = 0;
        }
        if (!g_runner_busy && !g_runner_joinable) {
            for (int i = 0; i < MAX_DL; i++) {
                dl_t *d = &g_dl[i];
                if (!d->used || d->state != ST_QUEUED) continue;
                d->state = ST_RUNNING;
                d->stop = STOP_NONE;
                d->error[0] = 0;
                d->cert_error = d->page_error = 0;
                d->speed = d->avg = 0;
                d->active = 0;
                g_runner_busy = 1;
                g_runner_dl = d;
                if (thread_start(&g_runner, runner_main, d, "download")) {
                    g_runner_joinable = 1;
                } else {
                    g_runner_busy = 0;
                    g_runner_dl = NULL;
                    d->state = ST_FAILED;
                    snprintf(d->error, sizeof(d->error), "could not start");
                }
                g_dirty = 1;
                break;
            }
        }
        if (g_look_joinable && !g_look_busy) {
            pthread_mutex_unlock(&g_lock);
            pthread_join(g_look, NULL);
            pthread_mutex_lock(&g_lock);
            g_look_joinable = 0;
        }
        for (int i = 0; g_runner_busy && !g_look_joinable && i < MAX_DL; i++) {
            dl_t *d = &g_dl[i];
            if (!d->used || d->state != ST_QUEUED || !d->open || d->looked) continue;
            d->looked = 1;
            g_look_busy = 1;
            g_look_joinable = thread_start(&g_look, look_main, (void *)(intptr_t)d->id, "link check");
            if (!g_look_joinable) g_look_busy = 0;
            break;
        }
        if (g_dirty) save_queue_locked();
        pthread_mutex_unlock(&g_lock);
        sleep_ms(250);
    }
    return NULL;
}

/* ---------------------------------------------------------------- API */

int dl_init(const char *state_dir)
{
    snprintf(g_state_dir, sizeof(g_state_dir), "%s", state_dir);
    load_queue();
    g_running = 1;
    if (!thread_start(&g_sched, sched_main, NULL, "downloads")) {
        g_running = 0;
        return 0;
    }
    return 1;
}

void dl_stop(void)
{
    pthread_mutex_lock(&g_lock);
    if (g_runner_dl) g_runner_dl->stop = STOP_SHUTDOWN;
    pthread_mutex_unlock(&g_lock);
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_sched, NULL);
    if (g_runner_joinable) {
        pthread_join(g_runner, NULL);
        g_runner_joinable = 0;
    }
    if (g_look_joinable) {
        pthread_join(g_look, NULL);
        g_look_joinable = 0;
    }
    pthread_mutex_lock(&g_lock);
    save_queue_locked();
    pthread_mutex_unlock(&g_lock);
}

int dl_add(const char *url, const char *dir, const char *name, int conns, int insecure, const http_opts_t *opts, char *err,
           size_t errn)
{
    char resolved[FS_PATH_MAX], where[300];
    struct stat st;
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) || strlen(url) >= HTTP_URL_MAX) {
        snprintf(err, errn, "the link must start with http:// or https://");
        return 0;
    }
    if (!fs_resolve(dir, resolved, sizeof(resolved)) || stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, errn, "the folder is outside the allowed drives");
        return 0;
    }
    if (name && name[0] && !fs_name_ok(name)) {
        snprintf(err, errn, "invalid file name");
        return 0;
    }
    if (opts && !http_opts_ok(opts)) {
        snprintf(err, errn, OPTS_MSG);
        return 0;
    }
    int auto_conns = conns == DL_CONNS_AUTO;
    if (auto_conns) conns = is_torbox_host(url) ? AUTO_TB_MAX : AUTO_START_CONNS;
    else if (conns < 0) conns = DEFAULT_CONNS;
    if (conns > DL_MAX_CONNS) conns = DL_MAX_CONNS;
    pthread_mutex_lock(&g_lock);
    dl_t *d = NULL;
    for (int i = 0; i < MAX_DL && !d; i++)
        if (!g_dl[i].used) d = &g_dl[i];
    /* Finished ones live in the history: their entries can be reused */
    for (int i = 0; i < MAX_DL && !d; i++)
        if (g_dl[i].state == ST_DONE) d = &g_dl[i];
    if (!d) {
        pthread_mutex_unlock(&g_lock);
        snprintf(err, errn, "the list is full");
        return 0;
    }
    memset(d, 0, sizeof(*d));
    d->used = 1;
    d->id = g_next_id++;
    snprintf(d->url, sizeof(d->url), "%s", url);
    snprintf(d->dir, sizeof(d->dir), "%s", resolved);
    if (name) snprintf(d->name, sizeof(d->name), "%s", name);
    if (opts) d->opts = *opts;
    d->conns = conns;
    d->auto_conns = auto_conns;
    d->insecure = insecure;
    d->state = ST_QUEUED;
    d->open = 1;
    d->size = -1;
    d->fd = -1;
    int id = d->id;
    g_dirty = 1;
    pthread_mutex_unlock(&g_lock);
    if (name && name[0]) pick_name(d, name);
    http_url_for_log(url, where, sizeof(where));
    log_line("dl %d: added %s to %s, %d connection(s)%s%s", id, where, resolved, conns, auto_conns ? " (auto)" : "",
             opts ? ", with headers" : "");
    return id;
}

int dl_pause(int id)
{
    int ok = 0;
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    if (d && d->state == ST_RUNNING) {
        d->stop = STOP_PAUSE;
        ok = 1;
    } else if (d && d->state == ST_QUEUED) {
        d->state = ST_PAUSED;
        g_dirty = ok = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int dl_resume(int id)
{
    int ok = 0;
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    if (d && d->state == ST_PAUSED) {
        d->state = ST_QUEUED;
        g_dirty = ok = 1;
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int dl_retry(int id, int insecure)
{
    int ok = 0;
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    if (d && (d->state == ST_FAILED || d->state == ST_PAUSED)) {
        if (insecure >= 0) d->insecure = insecure;
        d->state = ST_QUEUED;
        d->open = 1;
        d->looked = 0;
        d->error[0] = 0;
        d->cert_error = 0;
        g_dirty = ok = 1;
    }
    pthread_mutex_unlock(&g_lock);
    if (ok) log_line("dl %d: retry%s", id, insecure == 1 ? " without checking the certificate" : "");
    return ok;
}

int dl_set_url(int id, const char *url, const http_opts_t *opts, int open, char *err, size_t errn)
{
    char where[300];
    if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) || strlen(url) >= HTTP_URL_MAX) {
        snprintf(err, errn, "the link must start with http:// or https://");
        return 0;
    }
    if (opts && !http_opts_ok(opts)) {
        snprintf(err, errn, OPTS_MSG);
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    int ok = d && (d->state == ST_FAILED || d->state == ST_PAUSED);
    if (ok) {
        if (opts) d->opts = *opts;
        else if (!http_same_site(d->url, url)) memset(&d->opts, 0, sizeof(d->opts));
        snprintf(d->url, sizeof(d->url), "%s", url);
        d->state = ST_QUEUED;
        d->open = open;
        d->looked = 0;
        d->error[0] = 0;
        d->cert_error = 0;
        g_dirty = 1;
    }
    pthread_mutex_unlock(&g_lock);
    if (!ok) {
        snprintf(err, errn, "pause the download before changing its link");
        return 0;
    }
    http_url_for_log(url, where, sizeof(where));
    log_line("dl %d: new link %s", id, where);
    return 1;
}

void dl_set_page_opener(int (*open)(int id))
{
    g_open_page = open;
}

int dl_get_url(int id, char *url, size_t n, int *insecure)
{
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    int ok = d && (d->state == ST_FAILED || d->state == ST_PAUSED);
    if (ok) {
        snprintf(url, n, "%s", d->url);
        *insecure = d->insecure;
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int dl_is_active(void)
{
    int active = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DL && !active; i++) active = g_dl[i].used && (g_dl[i].state == ST_RUNNING || g_dl[i].state == ST_QUEUED);
    pthread_mutex_unlock(&g_lock);
    return active;
}

int dl_remove(int id)
{
    char dir[FS_PATH_MAX], name[256];
    int del = 0;
    pthread_mutex_lock(&g_lock);
    dl_t *d = find(id);
    if (!d) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    if (d->state == ST_RUNNING) {
        d->stop = STOP_CANCEL;  /* the runner deletes the files and frees the entry */
        pthread_mutex_unlock(&g_lock);
        log_line("dl %d: cancel asked", id);
        return 1;
    }
    if (d->state != ST_DONE) {
        snprintf(dir, sizeof(dir), "%s", d->dir);
        snprintf(name, sizeof(name), "%s", d->name);
        del = 1;
        record(d, 0);
    }
    d->used = 0;
    g_dirty = 1;
    pthread_mutex_unlock(&g_lock);
    if (del) delete_files(dir, name);
    log_line("dl %d: removed from the list%s", id, del ? ", temporary files deleted" : "");
    return 1;
}

void dl_state_json(jb_t *b)
{
    char host[256];
    pthread_mutex_lock(&g_lock);
    jb_printf(b, "\"downloads\":[");
    int first = 1;
    for (int i = 0; i < MAX_DL; i++) {
        dl_t *d = &g_dl[i];
        if (!d->used) continue;
        host_of(d->url, host, sizeof(host));
        long long eta = d->speed > 1 && d->size > 0 ? (long long)((double)(d->size - d->done) / d->speed) : -1;
        jb_printf(b, "%s{\"id\":%d,\"name\":", first ? "" : ",", d->id);
        jb_str(b, d->name);
        jb_printf(b, ",\"host\":");
        jb_str(b, host);
        jb_printf(b, ",\"dir\":");
        jb_str(b, d->dir);
        jb_printf(b,
                  ",\"state\":\"%s\",\"size\":%lld,\"done\":%lld,\"speed\":%.0f,\"avg\":%.0f,\"eta\":%lld,\"conns\":%d,\"auto_conns\":%s,"
                  "\"active\":%d,\"accepted\":%d,\"refused\":%d,\"ranges\":%s,\"insecure\":%s,\"cert_error\":%s,\"page_error\":%s,\"error\":",
                  k_state[d->state], d->size, d->done, d->state == ST_RUNNING ? d->speed : 0.0, d->avg, eta, d->conns,
                  d->auto_conns ? "true" : "false",
                  d->state == ST_RUNNING ? d->active : 0, d->accepted, d->refused, d->ranges ? "true" : "false",
                  d->insecure ? "true" : "false", d->cert_error ? "true" : "false", d->state == ST_FAILED && d->page_error ? "true" : "false");
        jb_str(b, d->state == ST_FAILED ? d->error : "");
        jb_printf(b, "}");
        first = 0;
    }
    jb_printf(b, "]");
    pthread_mutex_unlock(&g_lock);
}

int dl_has_file(const char *name, long long size, int except)
{
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DL && !found; i++)
        found = g_dl[i].used && g_dl[i].id != except && g_dl[i].size == size && !strcmp(g_dl[i].name, name);
    pthread_mutex_unlock(&g_lock);
    return found;
}

long long dl_speed(void)
{
    double sum = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DL; i++)
        if (g_dl[i].used && g_dl[i].state == ST_RUNNING) sum += g_dl[i].speed;
    pthread_mutex_unlock(&g_lock);
    return (long long)sum;
}

int dl_busy_path(const char *path)
{
    char part[FS_PATH_MAX + 300];
    int busy = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_DL && !busy; i++) {
        dl_t *d = &g_dl[i];
        if (!d->used || (d->state != ST_RUNNING && d->state != ST_QUEUED)) continue;
        if (d->name[0]) part_path(d, part, sizeof(part), ".part");
        else snprintf(part, sizeof(part), "%s", d->dir);
        busy = inside(part, path);
    }
    pthread_mutex_unlock(&g_lock);
    return busy;
}
