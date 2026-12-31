/* The server the PS5's installer reads an arriving package from, over real connections on 127.0.0.1. The torrent and the
 * installer are stand-ins written here. */
#include "json.h"
#include "log.h"
#include "pkg.h"
#include "stream.h"
#include "torrent.h"
#include "util.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define SIZE  (80 << 20)
#define HASH  "0123456789abcdef0123456789abcdef01234567"
#define PORT  28431

static int g_checks, g_failures;
static volatile long long g_arrived;     /* bytes here from the start */
static volatile int g_offered, g_readers, g_handed, g_error, g_torrent = 1;
static volatile int g_kept = 1, g_over, g_ends, g_how; /* a package that is not kept, and what was told of its end */
static const char *volatile g_progress = "installing";
static char g_url[PKG_URL_MAX];

/* stand-in state for extra packages */
#define MAX_EXTRAS 2
static struct {
    int on, state, queued, keep, installs, remove_calls, removed;
    char path[64];
    const char *volatile progress;
} g_ex[MAX_EXTRAS];
static volatile int g_ex_on, g_ex_full;

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static char byte_at(long long i)
{
    return (char)((i * 31 + (i >> 13)) & 0xff);
}

/* ---------- the stand-ins ---------- */

int tor_stream_at(int i, tor_stream_t *out)
{
    if (i > 0 || !g_torrent) return 0;
    memset(out, 0, sizeof(*out));
    out->id = 7;
    out->file = 2;
    out->size = SIZE;
    out->ready = g_arrived;
    out->going = 1;
    out->handed = g_handed;
    out->keep = g_kept;
    out->over = g_over;
    snprintf(out->hash, sizeof(out->hash), HASH);
    snprintf(out->path, sizeof(out->path), "/data/game.pkg");
    if (g_error) snprintf(out->error, sizeof(out->error), "this is not a PKG");
    return 1;
}

void tor_stream_handed(const char *hash, const char *error)
{
    g_handed = !strcmp(hash, HASH) && !error[0];
    g_error = error[0] != 0;
}

void tor_stream_ended(const char *hash, int how)
{
    if (strcmp(hash, HASH) != 0) return;
    g_how = how;
    g_ends++;
}

/* The end is always here, as the real one asks for it first */
int tor_read(const char *hash, int file, long long off, void *buf, size_t n, long long want, int (*gone)(void *), void *ctx)
{
    (void)want;
    if (strcmp(hash, HASH) != 0 || file != 2 || off < 0 || off >= SIZE) return -1;
    __sync_fetch_and_add(&g_readers, 1);
    while (off >= g_arrived && off < SIZE - 65536 && !gone(ctx)) sleep_ms(20);
    __sync_fetch_and_sub(&g_readers, 1);
    if (off >= g_arrived && off < SIZE - 65536) return -1;
    long long k = off < g_arrived ? g_arrived - off : SIZE - off;
    if ((long long)n > k) n = (size_t)k;
    for (size_t i = 0; i < n; i++) ((char *)buf)[i] = byte_at(off + (long long)i);
    return (int)n;
}

int pkg_install_stream(const char *path, const char *url, long long size, int (*bytes)(void *ctx, long long off, void *buf, size_t n),
                       void *ctx, char *err, size_t errn)
{
    char b[4];
    g_offered++;
    snprintf(g_url, sizeof(g_url), "%s", url);
    if (!bytes(ctx, 0, b, sizeof(b)) || size != SIZE || strcmp(path, "/data/game.pkg") != 0) return 0;
    snprintf(err, errn, "%s", g_offered == 1 ? "this is not a PKG" : "");
    return g_offered != 1;
}

const char *pkg_progress(const char *path, long long *got, long long *total, unsigned *code)
{
    *got = 3;
    *total = 4;
    *code = 0;
    for (int i = 0; i < MAX_EXTRAS; i++)
        if (g_ex[i].on && !strcmp(path, g_ex[i].path)) return g_ex[i].progress;
    return g_progress;
}

int pkg_job_meta(const char *path, char *name, size_t nn, char *kind, size_t nk, char *ver, size_t nv)
{
    if (name && nn) name[0] = 0;
    if (kind && nk) kind[0] = 0;
    if (ver && nv) ver[0] = 0;
    if (!strcmp(path, "/data/game.pkg")) {
        if (name && nn) snprintf(name, nn, "Main Game");
        if (kind && nk) snprintf(kind, nk, "game");
        if (ver && nv) snprintf(ver, nv, "01.00");
        return 1;
    }
    for (int i = 0; i < MAX_EXTRAS; i++) {
        if (g_ex[i].on && !strcmp(path, g_ex[i].path)) {
            if (name && nn) snprintf(name, nn, "Extra %d", i + 1);
            if (kind && nk) snprintf(kind, nk, "%s", i == 0 ? "update" : "dlc");
            if (ver && nv) snprintf(ver, nv, "%s", i == 0 ? "01.09" : "01.000.000");
            return 1;
        }
    }
    return 0;
}

int pkg_install(const char *path, char *err, size_t errn)
{
    for (int i = 0; i < MAX_EXTRAS; i++) {
        if (!g_ex[i].on || strcmp(path, g_ex[i].path) != 0) continue;
        g_ex[i].installs++;
        if (g_ex_full) {
            snprintf(err, errn, "the list is full");
            return 0;
        }
        g_ex[i].progress = "installing";
        return 1;
    }
    snprintf(err, errn, "not found");
    return 0;
}

int tor_extra_next(const char *hash, int after_file, int all, tor_extra_t *out)
{
    if (!g_ex_on || strcmp(hash, HASH) != 0) return 0;
    for (int i = 0; i < MAX_EXTRAS; i++) {
        int file = 10 + i;
        if (!g_ex[i].on || file <= after_file) continue;
        if (!all && g_ex[i].state == TOR_EXTRA_DONE) continue;
        memset(out, 0, sizeof(*out));
        out->id = 7;
        out->file = file;
        out->keep = g_ex[i].keep;
        out->queued = g_ex[i].state == TOR_EXTRA_QUEUED;
        out->state = g_ex[i].state;
        out->gone = g_ex[i].removed;
        snprintf(out->hash, sizeof(out->hash), HASH);
        snprintf(out->path, sizeof(out->path), "%s", g_ex[i].path);
        return 1;
    }
    return 0;
}

void tor_extra_state(const char *hash, int file, int state, int remove)
{
    if (strcmp(hash, HASH) != 0) return;
    int i = file - 10;
    if (i < 0 || i >= MAX_EXTRAS) return;
    g_ex[i].state = state;
    if (remove) {
        g_ex[i].remove_calls++;
        g_ex[i].removed = 1;
    }
}

/* ---------- a client ---------- */

static int dial(void)
{
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(PORT);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    for (int i = 0; i < 100; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (connect(fd, (struct sockaddr *)&sin, sizeof(sin)) == 0) return fd;
        close(fd);
        sleep_ms(50);
    }
    return -1;
}

/* Sends a request as the installer does, with what it adds to the address */
static void ask(int fd, const char *method, const char *path, const char *headers)
{
    char r[600];
    int n = snprintf(r, sizeof(r), "%s %s?product=028F&serverIpAddr=127.0.0.1&r=00000000 HTTP/1.1\r\nHost: 127.0.0.1\r\n%s\r\n", method, path, headers);
    if (write(fd, r, (size_t)n) != n) check(0, "the request was sent");
}

/* Reads one answer's head into head and its body, which must be the package's bytes from `from` on. Returns the body's
 * length, or -1 when a byte is wrong or the connection ended early. */
static long long take(int fd, char *head, size_t cap, long long from, int no_body)
{
    static char b[65536];
    size_t n = 0;
    while (n < cap - 1 && read(fd, head + n, 1) == 1) {
        head[++n] = 0;
        if (n >= 4 && !memcmp(head + n - 4, "\r\n\r\n", 4)) break;
    }
    head[n] = 0;
    char *l = strstr(head, "Content-Length: ");
    long long len = l ? atoll(l + 16) : -1, done = 0;
    if (no_body) return len;
    while (done < len) {
        ssize_t k = read(fd, b, len - done < (long long)sizeof(b) ? (size_t)(len - done) : sizeof(b));
        if (k <= 0) return -1;
        for (ssize_t i = 0; i < k; i++)
            if (b[i] != byte_at(from + done + i)) return -1;
        done += k;
    }
    return len;
}

#define PATH "/" HASH "/2/package.pkg"

static void test_stream_requests_are_answered_as_the_installer_needs(void)
{
    /* arrange */
    char h[1024];
    g_arrived = SIZE;
    int fd = dial();
    check(fd >= 0, "the server listens");
    /* act and assert: all over one connection */
    ask(fd, "GET", PATH, "Range: bytes=0-65535\r\n");
    check(take(fd, h, sizeof(h), 0, 0) == 65536 && strstr(h, "HTTP/1.1 206 ") && strstr(h, "Content-Range: bytes 0-65535/83886080\r\n"), "the first 64 KB");
    ask(fd, "GET", PATH, "Range: bytes=16777217-33554432\r\n");
    check(take(fd, h, sizeof(h), 16777217, 0) == 16777216, "16 MB from the middle");
    ask(fd, "GET", PATH, "Range: bytes=83886000-99999999\r\n");
    check(take(fd, h, sizeof(h), 83886000, 0) == 80 && strstr(h, "bytes 83886000-83886079/"), "a part past the end is cut at the end");
    ask(fd, "GET", PATH, "Range: bytes=-100\r\n");
    check(take(fd, h, sizeof(h), SIZE - 100, 0) == 100, "the last 100 bytes");
    ask(fd, "GET", PATH, "Range: bytes=83886080-\r\n");
    check(take(fd, h, sizeof(h), 0, 0) == 0 && strstr(h, " 416 ") && strstr(h, "bytes */83886080"), "a part that does not exist");
    ask(fd, "HEAD", PATH, "");
    check(take(fd, h, sizeof(h), 0, 1) == SIZE && strstr(h, " 200 ") && strstr(h, "Accept-Ranges: bytes"), "HEAD says the size");
    ask(fd, "GET", PATH, "Range: bytes=5-9\r\nConnection: close\r\n");
    check(take(fd, h, sizeof(h), 5, 0) == 5 && read(fd, h, 1) == 0, "it closes when asked to");
    close(fd);
    fd = dial();
    ask(fd, "GET", PATH, "");
    check(take(fd, h, sizeof(h), 0, 0) == SIZE && strstr(h, " 200 "), "without a range, all of it");
    ask(fd, "GET", "/" HASH "/3/package.pkg", "");
    check(take(fd, h, sizeof(h), 0, 0) == 0 && strstr(h, " 404 "), "another file of the torrent is not given");
    ask(fd, "GET", "/../../etc/passwd", "");
    check(take(fd, h, sizeof(h), 0, 0) == 0 && strstr(h, " 404 "), "nor anything else");
    ask(fd, "POST", PATH, "");
    check(take(fd, h, sizeof(h), 0, 0) == 0 && strstr(h, " 405 "), "nothing can be sent to it");
    close(fd);
}

static void test_stream_request_ahead_of_the_torrent_waits(void)
{
    /* arrange */
    char h[1024];
    g_arrived = 1000;
    int fd = dial(), other = dial(), lost = dial();
    /* act */
    ask(fd, "GET", PATH, "Range: bytes=0-1999999\r\n");
    ask(lost, "GET", PATH, "Range: bytes=5000000-5999999\r\n");
    for (int i = 0; i < 100 && g_readers < 2; i++) sleep_ms(20);
    int waiting = g_readers;
    ask(other, "GET", PATH, "Range: bytes=0-99\r\n");
    long long meanwhile = take(other, h, sizeof(h), 0, 0);
    close(lost);
    for (int i = 0; i < 100 && g_readers > 1; i++) sleep_ms(20);
    int after = g_readers;
    g_arrived = 2000000;
    long long got = take(fd, h, sizeof(h), 0, 0);
    /* assert */
    check(waiting == 2, "requests ahead of the torrent wait");
    check(meanwhile == 100, "and hold nobody else back");
    check(after == 1, "one whose client hung up is let go");
    check(got == 2000000, "the bytes follow as they arrive");
    close(fd);
    close(other);
}

static int says(const char *text)
{
    jb_t b;
    jb_init(&b);
    stream_json(&b);
    int found = strstr(b.buf, text) != NULL;
    jb_free(&b);
    return found;
}

static void test_stream_package_goes_to_the_installer_once_its_start_is_here(void)
{
    /* arrange */
    g_arrived = 10 << 20;
    g_offered = 0;
    sleep_ms(2500);
    check(g_offered == 0 && says("\"torrent\":7,\"state\":\"waiting\"") &&
          says("\"name\":\"game.pkg\",\"kind\":\"\",\"version\":\"\""), "with 10 MB of 80 the PS5 is not told yet and stale meta is ignored");
    /* act: refused the first time */
    g_arrived = 64 << 20;
    for (int i = 0; i < 100 && !g_error; i++) sleep_ms(50);
    sleep_ms(2500);
    /* assert */
    check(g_offered == 1 && !g_handed && says("\"state\":\"failed\"") && says("this is not a PKG"), "a refusal is said, and not tried again");
    g_error = 0;
    for (int i = 0; i < 100 && !g_handed; i++) sleep_ms(50);
    sleep_ms(1500);
    check(g_handed && g_offered == 2 && says("\"state\":\"installing\"") && says("\"got\":3,\"total\":4"), "taken, it is given once and its progress shown");
    check(!strcmp(g_url, "http://127.0.0.1:28431" PATH), "the address stays the same for the same torrent");
}

/* The state the installer says, and what the torrent is told: 2 for nothing */
static int told(const char *state)
{
    g_progress = state;
    sleep_ms(1500); /* what was being said before */
    g_ends = 0;
    g_how = 2;
    for (int i = 0; i < 50 && !g_ends; i++) sleep_ms(50);
    return g_how;
}

static void test_stream_package_not_kept_its_end_is_told(void)
{
    /* arrange */
    char h[1024];
    int kept = told("done");
    g_kept = 0;
    /* act and assert */
    check(kept == 2, "of a package that is kept nothing is told");
    check(told("installing") == 2 && told("waiting") == 2, "nor while the installation goes on");
    check(told("done") == 1 && told("failed") == 0 && told("") == -1, "installed, failed and unknown are told apart");
    g_over = 1;
    check(told("done") == 2 && says("\"state\":\"done\""), "once over it is only shown");
    g_arrived = SIZE;
    int fd = dial();
    ask(fd, "GET", PATH, "Range: bytes=0-99\r\n");
    check(take(fd, h, sizeof(h), 0, 0) == 0 && strstr(h, " 404 "), "and nothing more is given");
    close(fd);
    g_over = 0;
    g_kept = 1;
    g_progress = "installing";
}

static void test_stream_extra_packages_are_queued_and_cleaned_up(void)
{
    /* arrange: main package still installing, keep = 1 */
    memset(g_ex, 0, sizeof(g_ex));
    g_handed = 1;
    g_over = 0;
    g_kept = 1;
    g_progress = "installing";
    g_ex_full = 0;
    g_ex[0].on = 1; g_ex[0].keep = 1; g_ex[0].progress = ""; snprintf(g_ex[0].path, sizeof(g_ex[0].path), "/data/DLC/a.pkg");
    g_ex[1].on = 1; g_ex[1].keep = 1; g_ex[1].progress = ""; snprintf(g_ex[1].path, sizeof(g_ex[1].path), "/data/DLC/b.pkg");
    g_ex_on = 1;
    sleep_ms(1300);
    /* assert: nothing queued while main package is not done */
    check(g_ex[0].installs == 0 && g_ex[1].installs == 0, "extras wait until the main package is done");

    /* act: main done, first list full -> retried later */
    g_ex_full = 1;
    g_progress = "done";
    sleep_ms(1300);
    check(g_ex[0].installs >= 1 && g_ex[0].state == TOR_EXTRA_NONE && g_ex[1].installs == 0, "full queue stops and retries");
    check(says("\"name\":\"Main Game\",\"kind\":\"game\",\"version\":\"01.00\"") && says("\"extras\":[") &&
          says("{\"name\":\"a.pkg\",\"kind\":\"\",\"version\":\"\",\"state\":\"pending\"") &&
          says("{\"name\":\"b.pkg\",\"kind\":\"\",\"version\":\"\",\"state\":\"pending\""),
          "stream json exposes main meta and filename-only pending extras");
    g_ex_full = 0;
    for (int i = 0; i < 60 && (g_ex[0].state != TOR_EXTRA_DONE || g_ex[1].state != TOR_EXTRA_DONE); i++) sleep_ms(50);
    check(g_ex[0].state == TOR_EXTRA_DONE && g_ex[1].state == TOR_EXTRA_DONE, "with keep, extras are queued once and marked done");
    check(g_ex[0].remove_calls == 0 && g_ex[1].remove_calls == 0, "with keep, extras are not removed");
    check(says("{\"name\":\"Extra 1\",\"kind\":\"update\",\"version\":\"01.09\",\"state\":\"installing\""), "stream json exposes installing extra state");

    /* act: keep = 0, over = 1 -> queued, then done removes and failed keeps */
    memset(g_ex, 0, sizeof(g_ex));
    g_kept = 0;
    g_over = 1;
    g_ex[0].on = 1; g_ex[0].keep = 0; g_ex[0].progress = ""; snprintf(g_ex[0].path, sizeof(g_ex[0].path), "/data/DLC/c.pkg");
    g_ex[1].on = 1; g_ex[1].keep = 0; g_ex[1].progress = ""; snprintf(g_ex[1].path, sizeof(g_ex[1].path), "/data/DLC/d.pkg");
    for (int i = 0; i < 60 && (g_ex[0].state != TOR_EXTRA_QUEUED || g_ex[1].state != TOR_EXTRA_QUEUED); i++) sleep_ms(50);
    check(g_ex[0].state == TOR_EXTRA_QUEUED && g_ex[1].state == TOR_EXTRA_QUEUED, "without keep, extras are queued to be followed");
    g_ex[0].progress = "done";
    g_ex[1].progress = "failed";
    for (int i = 0; i < 60 && (g_ex[0].state != TOR_EXTRA_DONE || g_ex[1].state != TOR_EXTRA_DONE); i++) sleep_ms(50);
    check(g_ex[0].removed == 1 && g_ex[0].remove_calls == 1, "without keep, a done extra is removed");
    check(g_ex[1].removed == 0 && g_ex[1].remove_calls == 0, "without keep, a failed extra is kept");
    check(says("{\"name\":\"Extra 1\",\"kind\":\"update\",\"version\":\"01.09\",\"state\":\"done\"") &&
          says("{\"name\":\"Extra 2\",\"kind\":\"dlc\",\"version\":\"01.000.000\",\"state\":\"failed\""),
          "stream json exposes done and failed extras");

    /* act: reinstall with stale done/failed records in pkg.json while state is still TOR_EXTRA_NONE */
    memset(g_ex, 0, sizeof(g_ex));
    g_kept = 0;
    g_over = 0;
    g_progress = "installing";
    g_ex[0].on = 1; g_ex[0].keep = 0; g_ex[0].progress = "done"; snprintf(g_ex[0].path, sizeof(g_ex[0].path), "/data/DLC/e.pkg");
    g_ex[1].on = 1; g_ex[1].keep = 0; g_ex[1].progress = "failed"; snprintf(g_ex[1].path, sizeof(g_ex[1].path), "/data/DLC/f.pkg");
    sleep_ms(1300);
    check(g_ex[0].installs == 0 && g_ex[1].installs == 0 &&
          says("{\"name\":\"e.pkg\",\"kind\":\"\",\"version\":\"\",\"state\":\"pending\"") &&
          says("{\"name\":\"f.pkg\",\"kind\":\"\",\"version\":\"\",\"state\":\"pending\""),
          "stale pkg.json records do not leak into pending extras");
    g_over = 1;
    for (int i = 0; i < 60 && (g_ex[0].state != TOR_EXTRA_QUEUED || g_ex[1].state != TOR_EXTRA_QUEUED); i++) sleep_ms(50);
    check(g_ex[0].installs == 1 && g_ex[1].installs == 1 && g_ex[0].remove_calls == 0 && g_ex[1].remove_calls == 0,
          "reinstall queues extras despite stale done/failed records without deleting them early");
    check(says("{\"name\":\"Extra 1\",\"kind\":\"update\",\"version\":\"01.09\",\"state\":\"installing\"") &&
          says("{\"name\":\"Extra 2\",\"kind\":\"dlc\",\"version\":\"01.000.000\",\"state\":\"installing\""),
          "stream json exposes queued reinstall meta and installing state");

    g_ex_on = 0;
    g_over = 0;
    g_kept = 1;
    g_progress = "installing";
}

static void test_stream_stop_hangs_up_on_who_waits(void)
{
    /* arrange */
    char h[1024];
    g_arrived = 0;
    int fd = dial(), slow = dial();
    ask(fd, "GET", PATH, "Range: bytes=0-99\r\n");
    for (int i = 0; i < 100 && g_readers < 1; i++) sleep_ms(20);
    /* one who asks for much and reads none of it */
    ask(slow, "GET", PATH, "Range: bytes=83820544-83886079\r\n");
    for (int i = 0; i < 200; i++) ask(slow, "GET", PATH, "Range: bytes=83820544-83886079\r\n");
    sleep_ms(300);
    /* act */
    long long t0 = now_ms();
    stream_stop();
    long long took = now_ms() - t0;
    /* assert */
    check(took < 3000 && g_readers == 0, "stopping does not wait for the torrent, nor for who does not read");
    check(take(fd, h, sizeof(h), 0, 0) == -1, "and the installer sees the connection end");
    close(fd);
    close(slow);
}

static void test_stream_tick_without_a_package_runs_nothing(void)
{
    /* arrange */
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_port = htons(PORT);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    g_torrent = 0;
    /* act */
    stream_tick(PORT);
    sleep_ms(300);
    /* assert */
    check(connect(fd, (struct sockaddr *)&sin, sizeof(sin)) != 0, "nobody listens while no torrent has a package to install");
    close(fd);
    g_torrent = 1;
}

int main(void)
{
    g_handed = 1;
    test_stream_tick_without_a_package_runs_nothing();
    stream_tick(PORT);
    test_stream_requests_are_answered_as_the_installer_needs();
    test_stream_request_ahead_of_the_torrent_waits();
    g_handed = 0;
    test_stream_package_goes_to_the_installer_once_its_start_is_here();
    test_stream_package_not_kept_its_end_is_told();
    test_stream_extra_packages_are_queued_and_cleaned_up();
    test_stream_stop_hangs_up_on_who_waits();
    printf("test_stream: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
