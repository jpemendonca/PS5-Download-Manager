#define _GNU_SOURCE
/* The real download engine over the host HTTP client, against a small server written here. The
 * server can refuse ranges, cut connections, limit how many it takes at once, answer slowly, redirect
 * and change the file between runs. */

#include "dl.h"
#include "fs.h"
#include "history.h"
#include "http.h"
#include "json.h"
#include "log.h"
#include "settings.h"
#include "util.h"

#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define FILE_SIZE (12LL * 1024 * 1024 + 777)

static int g_checks, g_failures;
static char g_root[256], g_state[300], g_dl_dir[300];
static int g_port;

/* What the server does */
static struct {
    pthread_mutex_t lock;
    int ranges;          /* answer Range requests with 206 */
    int keep_alive;      /* honor Connection: keep-alive on 200/206 responses */
    int max_conns;       /* more at once get 429; 0 for no limit */
    int cut_left;        /* responses still to cut short */
    long long cut_after; /* bytes sent before a cut */
    int slow_us;         /* pause per 8 KB sent */
    int seed;            /* the file's content and ETag */
    int open;            /* connections being answered */
    int tcp_conns;       /* accepted TCP connections */
    int http_reqs;       /* HTTP requests served */
    long long sent;      /* body bytes sent in total */
    int leaked, right;   /* requests to the other host with the login, and as they should be */
    int loops;           /* requests to /loop-a and /loop-b, which redirect to each other */
} S = { .lock = PTHREAD_MUTEX_INITIALIZER, .ranges = 1 };

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static unsigned char byte_at(long long i, int seed)
{
    return (unsigned char)((i * 131 + (i >> 9) + seed * 7) & 0xFF);
}

static void send_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) return;
        p += w;
        n -= (size_t)w;
    }
}

static void *serve_one(void *arg)
{
    int fd = (int)(long)arg;
    pthread_mutex_lock(&S.lock);
    S.tcp_conns++;
    pthread_mutex_unlock(&S.lock);
    for (;;) {
        char req[2048] = "", path[512] = "", hdr[512];
        size_t got = 0;
        while (got < sizeof(req) - 1 && !strstr(req, "\r\n\r\n")) {
            ssize_t r = recv(fd, req + got, sizeof(req) - 1 - got, 0);
            if (r <= 0) break;
            got += (size_t)r;
            req[got] = 0;
        }
        if (!got || !strstr(req, "\r\n\r\n")) break;
        sscanf(req, "GET %511s", path);
        pthread_mutex_lock(&S.lock);
        S.http_reqs++;
        int keep = S.keep_alive && strcasestr(req, "\r\nConnection: keep-alive\r\n") != NULL;
        pthread_mutex_unlock(&S.lock);
        /* /needs wants the login headers; /leak counts requests that carry them where they must not go */
        int logged = strstr(req, "\r\nCookie: s=1; t=2\r\n") && strstr(req, "\r\nAuthorization: Bearer abc\r\n") &&
                     strstr(req, "\r\nUser-Agent: Test/1\r\n") && strstr(req, "\r\nReferer: http://127.0.0.1/page?x=1\r\n");
        int leaks = strstr(req, "Cookie:") || strstr(req, "Authorization:") || strstr(req, "page?x=1");
        pthread_mutex_lock(&S.lock);
        if (!strncmp(path, "/files/leak", 11) && leaks) S.leaked++;
        if (!strncmp(path, "/files/leak", 11) && strstr(req, "\r\nReferer: http://127.0.0.1/\r\n") && strstr(req, "Test/1")) S.right++;
        pthread_mutex_unlock(&S.lock);
        if (!strncmp(path, "/needs", 6) && !logged) {
            const char *m = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(fd, m, strlen(m));
            break;
        }
        if (!strncmp(path, "/away", 5)) {
            int k = snprintf(hdr, sizeof(hdr), "HTTP/1.1 302 Found\r\nLocation: http://localhost:%d/files/leak.bin\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", g_port);
            send_all(fd, hdr, (size_t)k);
            break;
        }
        /* A connection the client just closed counts as open until the next write to it fails */
        pthread_mutex_lock(&S.lock);
        for (int i = 0; i < 10 && S.max_conns && S.open >= S.max_conns; i++) {
            pthread_mutex_unlock(&S.lock);
            sleep_ms(5);
            pthread_mutex_lock(&S.lock);
        }
        int seed = S.seed, ranges = S.ranges, slow = S.slow_us, full = S.max_conns && S.open >= S.max_conns;
        long long cut = -1;
        if (!full) {
            S.open++;
            if (S.cut_left > 0) {
                S.cut_left--;
                cut = S.cut_after;
            }
        }
        pthread_mutex_unlock(&S.lock);

        if (full) {
            const char *m = "HTTP/1.1 429 Too Many Requests\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(fd, m, strlen(m));
            break;
        }
        if (!strncmp(path, "/loop-", 6)) {
            pthread_mutex_lock(&S.lock);
            S.loops++;
            pthread_mutex_unlock(&S.lock);
            int n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 302 Found\r\nLocation: /loop-%c\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
                             path[6] == 'a' ? 'b' : 'a');
            send_all(fd, hdr, (size_t)n);
            keep = 0;
        } else if (!strncmp(path, "/redirect", 9)) {
            int n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 302 Found\r\nLocation: /files/game.bin?sig=abc\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            send_all(fd, hdr, (size_t)n);
            keep = 0;
        } else if (!strncmp(path, "/page", 5) || !strncmp(path, "/untyped", 8) || !strncmp(path, "/blocked", 8)) {
            const char *body = "<!DOCTYPE html><html><body>press the button</body></html>";
            int n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 %s\r\n%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                             path[1] == 'b' ? "403 Forbidden" : "200 OK", path[1] == 'u' ? "" : "Content-Type: text/html; charset=utf-8\r\n",
                             strlen(body), body);
            send_all(fd, hdr, (size_t)n);
            keep = 0;
        } else {
            const char *type = !strncmp(path, "/script", 7) ? "Content-Type: text/html\r\n" : "";
            long long start = 0, end = FILE_SIZE - 1;
            int partial = 0;
            char *r = strcasestr(req, "\r\nRange: bytes=");
            if (r && ranges) {
                start = strtoll(r + 15, &r, 10);
                if (*r == '-' && r[1] >= '0' && r[1] <= '9') end = strtoll(r + 1, NULL, 10);
                if (end >= FILE_SIZE) end = FILE_SIZE - 1;
                partial = 1;
            }
            int n;
            if (partial)
                n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes %lld-%lld/%lld\r\n"
                             "Content-Length: %lld\r\nETag: \"v%d\"\r\nContent-Disposition: attachment; filename=\"game.bin\"\r\n"
                             "%sConnection: %s\r\n\r\n", start, end, FILE_SIZE, end - start + 1, seed, type,
                             keep ? "keep-alive" : "close");
            else
                n = snprintf(hdr, sizeof(hdr), "HTTP/1.1 200 OK\r\nContent-Length: %lld\r\nETag: \"v%d\"\r\n"
                             "Content-Disposition: attachment; filename=\"game.bin\"\r\n%sConnection: %s\r\n\r\n", FILE_SIZE, seed, type,
                             keep ? "keep-alive" : "close");
            send_all(fd, hdr, (size_t)n);
            if (!strncmp(path, "/lag.bin", 8) && start == 0 && end > 0) sleep_ms(750);
            if (!strncmp(path, "/lag-once.bin", 13) && start == 0 && end > 0) {
                static int lagged_once;
                int do_lag = 0;
                pthread_mutex_lock(&S.lock);
                if (!lagged_once) { lagged_once = 1; do_lag = 1; }
                pthread_mutex_unlock(&S.lock);
                if (do_lag) sleep_ms(900);
            }
            char buf[4096];
            long long sent = 0;
            int send_ok = 1;
            for (long long i = start; i <= end;) {
                size_t k = 0;
                while (k < sizeof(buf) && i <= end) buf[k++] = (char)byte_at(i++, seed);
                if (cut >= 0 && sent + (long long)k > cut) { send_ok = 0; break; }
                ssize_t w = send(fd, buf, k, MSG_NOSIGNAL);
                if (w <= 0) { send_ok = 0; break; }
                sent += w;
                if (slow) usleep((useconds_t)slow);
            }
            pthread_mutex_lock(&S.lock);
            S.sent += sent;
            pthread_mutex_unlock(&S.lock);
            if (!send_ok) keep = 0;
        }
        pthread_mutex_lock(&S.lock);
        S.open--;
        pthread_mutex_unlock(&S.lock);
        if (!keep) break;
    }
    close(fd);
    return NULL;
}

static void *server_main(void *arg)
{
    int ls = (int)(long)arg;
    for (;;) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) continue;
        pthread_t t;
        if (pthread_create(&t, NULL, serve_one, (void *)(long)c) == 0) pthread_detach(t);
        else close(c);
    }
    return NULL;
}

static int start_server(void)
{
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sin;
    socklen_t len = sizeof(sin);
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(ls, (struct sockaddr *)&sin, sizeof(sin)) != 0 || listen(ls, 64) != 0) return 0;
    getsockname(ls, (struct sockaddr *)&sin, &len);
    g_port = ntohs(sin.sin_port);
    pthread_t t;
    return pthread_create(&t, NULL, server_main, (void *)(long)ls) == 0;
}

/* ---- reading the engine through dl_state_json, as the page does ---- */

typedef struct {
    char state[16], name[256], error[192];
    long long done, size;
    int conns, auto_conns, accepted, refused, active, found, page;
} view_t;

static view_t view(int id)
{
    view_t v;
    jb_t b;
    const char *p, *item;
    memset(&v, 0, sizeof(v));
    jb_init(&b);
    jb_printf(&b, "{");
    dl_state_json(&b);
    jb_printf(&b, "}");
    for (p = json_get(b.buf, "downloads"); p && (p = json_next(p, &item)) != NULL;) {
        if (json_num(item, "id", 0) != id) continue;
        v.found = 1;
        json_str(item, "state", v.state, sizeof(v.state));
        json_str(item, "name", v.name, sizeof(v.name));
        json_str(item, "error", v.error, sizeof(v.error));
        v.done = json_num(item, "done", 0);
        v.size = json_num(item, "size", 0);
        v.page = json_bool(item, "page_error", 0);
        v.conns = (int)json_num(item, "conns", 0);
        v.auto_conns = json_bool(item, "auto_conns", 0);
        v.accepted = (int)json_num(item, "accepted", 0);
        v.active = (int)json_num(item, "active", 0);
        v.refused = (int)json_num(item, "refused", 0);
    }
    jb_free(&b);
    return v;
}

/* Waits until the download leaves the queued/running states, or reaches `until` bytes */
static view_t wait_for(int id, long long until)
{
    view_t v;
    for (int i = 0; i < 3000; i++) {
        v = view(id);
        if (!v.found) return v;
        if (until > 0 && v.done >= until) return v;
        if (until <= 0 && strcmp(v.state, "queued") && strcmp(v.state, "running")) return v;
        sleep_ms(10);
    }
    printf("timeout waiting for download %d (%s, %lld)\n", id, v.state, v.done);
    return v;
}

static void wait_state(int id, const char *state)
{
    for (int i = 0; i < 1000 && strcmp(view(id).state, state); i++) sleep_ms(10);
}

static int file_matches(const char *name, int seed)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", g_dl_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    long long i = 0;
    int c, ok = 1;
    while ((c = fgetc(f)) != EOF) {
        if ((unsigned char)c != byte_at(i, seed)) ok = 0;
        i++;
    }
    fclose(f);
    return ok && i == FILE_SIZE;
}

static int exists_in_dl(const char *name)
{
    char path[600];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", g_dl_dir, name);
    return stat(path, &st) == 0;
}

static void remove_file(const char *name)
{
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", g_dl_dir, name);
    unlink(path);
}

static void server(int ranges, int max_conns, int cuts, int slow_us)
{
    pthread_mutex_lock(&S.lock);
    S.ranges = ranges;
    S.max_conns = max_conns;
    S.cut_left = cuts;
    S.cut_after = 300 * 1024;
    S.slow_us = slow_us;
    S.sent = 0;
    pthread_mutex_unlock(&S.lock);
}

static int add(const char *path, int conns)
{
    char url[128], err[192];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d%s", g_port, path);
    int id = dl_add(url, g_dl_dir, "", conns, 0, NULL, err, sizeof(err));
    if (!id) printf("dl_add failed: %s\n", err);
    return id;
}

/* ---- tests ---- */

static void test_dl_ranges_eight_connections_file_matches(void)
{
    /* arrange */
    server(1, 0, 0, 200);
    /* act */
    int id = add("/files/game.bin", 8);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done"), "8 connections: done");
    check(!strcmp(v.name, "game.bin") && file_matches("game.bin", 0), "8 connections: name from Content-Disposition, bytes match");
    check(v.accepted == 8, "8 connections: all 8 used at once");
    check(!exists_in_dl("game.bin.part") && !exists_in_dl("game.bin.part.json"), "8 connections: temporary files gone");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_no_ranges_one_connection_file_matches(void)
{
    /* arrange */
    server(0, 0, 0, 0);
    /* act */
    int id = add("/files/game.bin", 8);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "no ranges: done over one connection");
    check(v.accepted == 1, "no ranges: one connection");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_server_limits_connections_goes_on_with_accepted(void)
{
    /* arrange */
    server(1, 2, 0, 300);
    /* act */
    int id = add("/files/game.bin", 8);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "limit of 2: done and bytes match");
    check(v.refused > 0 && v.accepted <= 2, "limit of 2: refused connections counted");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_cut_connections_retry_file_matches(void)
{
    /* arrange */
    server(1, 0, 12, 100);
    /* act */
    int id = add("/files/game.bin", 4);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "cut connections: retried and bytes match");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_redirect_followed_file_matches(void)
{
    /* arrange */
    server(1, 0, 0, 0);
    /* act */
    int id = add("/redirect", 4);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "redirect: followed, bytes match");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_http_get_redirect_loop_stops_at_first_return(void)
{
    /* arrange */
    char url[128];
    http_info_t info;
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/loop-a", g_port);
    pthread_mutex_lock(&S.lock);
    S.loops = 0;
    pthread_mutex_unlock(&S.lock);
    /* act */
    http_conn_t *c = http_get(url, 0, 0, 0, NULL, url, &info, NULL, 0);
    /* assert */
    check(c == NULL && !strcmp(info.error, "the redirects go round in a loop"), "loop: stopped with its own error");
    check(S.loops == 2, "loop: asked for each address once, not until the hops ran out");
    if (c) http_close(c);
}

static void test_dl_pause_restart_resume_keeps_what_was_done(void)
{
    /* arrange */
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", 4);
    view_t mid = wait_for(id, FILE_SIZE / 3);
    dl_pause(id);
    wait_state(id, "paused");
    /* act: the payload stops and starts again, then the user resumes */
    dl_stop();
    dl_init(g_state);
    view_t loaded = view(id);
    server(1, 0, 0, 0);
    dl_resume(id);
    view_t v = wait_for(id, 0);
    /* assert */
    check(mid.done >= FILE_SIZE / 3 && !strcmp(loaded.state, "paused") && loaded.done > 0,
          "resume: the paused download came back with its progress");
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "resume: done and bytes match");
    check(S.sent < FILE_SIZE - loaded.done / 2, "resume: what was done was not downloaded again");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_file_changed_on_server_preserves_progress(void)
{
    /* arrange */
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", 4);
    wait_for(id, FILE_SIZE / 3);
    dl_pause(id);
    wait_state(id, "paused");
    /* act */
    pthread_mutex_lock(&S.lock);
    S.seed = 5;
    pthread_mutex_unlock(&S.lock);
    server(1, 0, 0, 0);
    dl_resume(id);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "failed") && v.done > 0, "changed file: resume blocked");
    S.seed = 0;
    dl_retry(id, -1);
    v = wait_for(id, 0);
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "original link resumes after a mismatch");
    dl_remove(id);
    remove_file("game.bin");
    S.seed = 0;
}

static void test_dl_cancel_deletes_temporary_files(void)
{
    /* arrange */
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", 4);
    wait_for(id, 1024 * 1024);
    int part_existed = exists_in_dl("game.bin.part");
    /* act */
    dl_remove(id);
    for (int i = 0; i < 500 && view(id).found; i++) sleep_ms(10);
    /* assert */
    check(part_existed, "cancel: the part file existed while running");
    check(!view(id).found, "cancel: left the list");
    check(!exists_in_dl("game.bin.part") && !exists_in_dl("game.bin.part.json"), "cancel: temporary files deleted");
}

static void hist_state(int id, char *state, char *path)
{
    jb_t b;
    const char *p, *item;
    state[0] = path[0] = 0;
    jb_init(&b);
    history_json(&b);
    for (p = json_get(b.buf, "history"); p && (p = json_next(p, &item)) != NULL;)
        if (json_num(item, "id", 0) == id) {
            json_str(item, "state", state, 16);
            json_str(item, "path", path, 600);
        }
    jb_free(&b);
}

static void test_history_move_delete_cancel_follow_the_file(void)
{
    /* arrange */
    char state[16], path[600], err[192], want[600];
    server(1, 0, 0, 0);
    int id = add("/files/game.bin", 4);
    wait_for(id, 0);
    snprintf(path, sizeof(path), "%s/game.bin", g_dl_dir);
    /* act + assert */
    fs_rename(path, "renamed.bin", err, sizeof(err));
    history_init(g_state);
    hist_state(id, state, path);
    snprintf(want, sizeof(want), "%s/renamed.bin", g_dl_dir);
    check(!strcmp(state, "done") && !strcmp(path, want), "history: follows a rename and survives a restart");
    const char *file[] = { want };
    fs_paste(1, file, 1, g_root, err, sizeof(err));
    sleep_ms(300);
    hist_state(id, state, path);
    snprintf(want, sizeof(want), "%s/renamed.bin", g_root);
    check(!strcmp(state, "done") && !strcmp(path, want), "history: follows a move");
    fs_delete(file, 1, err, sizeof(err));
    sleep_ms(300);
    hist_state(id, state, path);
    check(!strcmp(state, "deleted"), "history: a deleted file is shown as deleted");
    int finished = history_done_count();
    server(1, 0, 0, 4000);
    int id2 = add("/files/game.bin", 2);
    wait_for(id2, 1024 * 1024);
    dl_remove(id2);
    for (int i = 0; i < 500 && view(id2).found; i++) sleep_ms(10);
    hist_state(id2, state, path);
    check(!strcmp(state, "cancelled"), "history: a cancelled download is shown as cancelled");
    check(history_done_count() == finished, "history: a cancelled download is not counted as finished");
    server(1, 0, 0, 0);
    int id3 = add("/files/game.bin", 4);
    wait_for(id3, 0);
    remove_file("game.bin");
    hist_state(id3, state, path);
    check(!strcmp(state, "missing"), "history: a file removed by something else is missing");
    check(history_done_count() == finished + 1, "history: a finished download is counted, whatever became of its file");
    check(history_remove(id3) && !history_remove(id3), "history: a record is dropped once");
}

static void test_dl_page_link_refused_keeps_part(void)
{
    /* arrange */
    const char *links[] = { "/page", "/untyped", "/blocked" };
    /* act + assert */
    server(1, 0, 0, 0);
    for (int i = 0; i < 3; i++) {
        int id = add(links[i], 8);
        view_t v = wait_for(id, 0);
        check(!strcmp(v.state, "failed") && v.page, links[i]);
        check(!exists_in_dl("page") && !exists_in_dl("page.part") && !exists_in_dl("untyped.part"), "page: nothing on disk");
        dl_remove(id);
    }
    int ok = add("/script", 4);
    view_t v = wait_for(ok, 0);
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "page: a file sent as HTML by a script still downloads");
    dl_remove(ok);
    remove_file("game.bin");
    /* a paused download given a page's link by mistake, then the right one */
    char url[128], err[192];
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", 4);
    wait_for(id, FILE_SIZE / 3);
    dl_pause(id);
    wait_state(id, "paused");
    long long had = view(id).done;
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/page", g_port);
    dl_set_url(id, url, NULL, 1, err, sizeof(err));
    v = wait_for(id, 0);
    check(!strcmp(v.state, "failed") && v.page && v.done == had && exists_in_dl("game.bin.part"), "page: what was downloaded is kept");
    server(1, 0, 0, 0);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/files/game.bin", g_port);
    dl_set_url(id, url, NULL, 1, err, sizeof(err));
    v = wait_for(id, 0);
    check(!strcmp(v.state, "done") && !v.page && file_matches("game.bin", 0) && S.sent < FILE_SIZE - had / 2, "page: the right link goes on from there");
    dl_remove(id);
    remove_file("game.bin");
}

static volatile int g_opened, g_open_count;

static int note_open(int id)
{
    g_opened = id;
    g_open_count++;
    return 1;
}

/* The download shows as failed a moment before its page is opened */
static int opened_times(int count)
{
    for (int i = 0; i < 200 && g_open_count < count; i++) sleep_ms(10);
    return g_open_count == count;
}

static void test_dl_page_link_just_given_is_opened_once(void)
{
    /* arrange: one download runs, slowly */
    char url[128], err[192];
    dl_set_page_opener(note_open);
    server(1, 0, 0, 4000);
    int busy = add("/files/game.bin", 4);
    wait_for(busy, FILE_SIZE / 10);
    /* act */
    int id = add("/page", 4);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "failed") && v.page && opened_times(1) && g_opened == id, "open: a page is opened though another download runs");
    check(!strcmp(view(busy).state, "running"), "open: which goes on");
    dl_remove(busy);
    for (int i = 0; i < 200 && exists_in_dl("game.bin.part"); i++) sleep_ms(50);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/page?found", g_port);
    dl_set_url(id, url, NULL, 0, err, sizeof(err));
    v = wait_for(id, 0);
    check(v.page && g_open_count == 1, "open: a link found by the payload itself is not");
    dl_retry(id, -1);
    wait_for(id, 0);
    check(opened_times(2), "open: a retry by the user is");
    dl_set_page_opener(NULL);
    dl_remove(id);
}

static int queue_has(const char *text)
{
    char path[400], *buf = calloc(1, 200000);
    snprintf(path, sizeof(path), "%s/queue.json", g_state);
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(buf, 1, 199999, f) : 0;
    if (f) fclose(f);
    int found = n > 0 && strstr(buf, text) != NULL;
    free(buf);
    return found;
}

static void test_dl_power_off_while_running_resumes_same_name(void)
{
    /* arrange: a download well under way, then the queue as it was on disk at that moment */
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", 4);
    view_t mid = wait_for(id, FILE_SIZE / 3);
    sleep_ms(600);
    char path[400];
    snprintf(path, sizeof(path), "%s/queue.json", g_state);
    char *saved = calloc(1, 200000);
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(saved, 1, 199999, f) : 0;
    if (f) fclose(f);
    char name[256] = "";
    const char *item, *p = json_get(saved, "downloads");
    while (p && (p = json_next(p, &item)) != NULL)
        if (json_num(item, "id", 0) == id) json_str(item, "name", name, sizeof(name));
    int named = !strcmp(name, "game.bin");
    /* act: the PS5 goes off without a pause, so the last save of the queue is the one above */
    dl_stop();
    f = fopen(path, "wb");
    if (f) {
        fwrite(saved, 1, n, f);
        fclose(f);
    }
    server(1, 0, 0, 0);
    dl_init(g_state);
    view_t v = wait_for(id, 0);
    /* assert */
    check(mid.done >= FILE_SIZE / 3 && named, "power off: the queue on disk had the name while it ran");
    check(!strcmp(v.state, "done") && !strcmp(v.name, "game.bin") && file_matches("game.bin", 0),
          "power off: it came back as the same file, done and bytes match");
    check(!exists_in_dl("game (1).bin"), "power off: no second copy named game (1).bin");
    check(S.sent < FILE_SIZE - mid.done / 2, "power off: what was done was not downloaded again");
    free(saved);
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_speed_limit_holds_and_comes_off(void)
{
    /* arrange: 12 MB at 4 MB/s takes 3 s */
    server(1, 0, 0, 0);
    settings_set_limit(4 * 1024 * 1024);
    /* act */
    long long t = now_ms();
    int id = add("/files/game.bin", 8);
    view_t v = wait_for(id, 0);
    t = now_ms() - t;
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0) && t > 2300 && t < 6000, "limit: the speed is held");
    dl_remove(id);
    remove_file("game.bin");
    settings_set_limit(100 * 1024);
    t = now_ms();
    id = add("/files/game.bin", 8);
    sleep_ms(1500);
    check(dl_is_active() && view(id).done < FILE_SIZE / 2, "limit: a low one is held");
    settings_set_limit(0);
    v = wait_for(id, 0);
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0) && now_ms() - t < 8000, "limit: taken off while running");
    check(!dl_is_active(), "nothing active at the end");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_headers_go_to_own_host_only(void)
{
    /* arrange */
    static http_opts_t o;
    char url[128], err[192];
    snprintf(o.cookie, sizeof(o.cookie), "s=1; t=2");
    snprintf(o.auth, sizeof(o.auth), "Bearer abc");
    snprintf(o.referer, sizeof(o.referer), "http://127.0.0.1/page?x=1");
    snprintf(o.agent, sizeof(o.agent), "Test/1");
    server(1, 0, 0, 4000);
    /* act: a restart in the middle keeps them */
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/needs.bin", g_port);
    int id = dl_add(url, g_dl_dir, "", 4, 0, &o, err, sizeof(err));
    wait_for(id, FILE_SIZE / 3);
    dl_pause(id);
    wait_state(id, "paused");
    dl_stop();
    int saved = queue_has("s=1; t=2");
    dl_init(g_state);
    server(1, 0, 0, 0);
    dl_resume(id);
    view_t v = wait_for(id, 0);
    /* assert */
    check(saved && !strcmp(v.state, "done") && file_matches("game.bin", 0), "headers: sent, also after a restart");
    jb_t b;
    jb_init(&b);
    dl_state_json(&b);
    check(!strstr(b.buf, "Bearer") && !strstr(b.buf, "s=1"), "headers: not in the state");
    jb_free(&b);
    dl_stop();
    check(!queue_has("Bearer") && !queue_has("s=1"), "headers: forgotten when the file is complete");
    dl_init(g_state);
    dl_remove(id);
    remove_file("game.bin");
    /* a redirect to another host */
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/away", g_port);
    id = dl_add(url, g_dl_dir, "", 4, 0, &o, err, sizeof(err));
    v = wait_for(id, 0);
    check(!strcmp(v.state, "done") && S.leaked == 0 && S.right >= 5, "headers: another host gets no cookie, no login, only the referring site");
    dl_remove(id);
    remove_file("game.bin");
    /* a new link on another host drops them */
    server(1, 0, 0, 4000);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/needs.bin", g_port);
    id = dl_add(url, g_dl_dir, "", 4, 0, &o, err, sizeof(err));
    wait_for(id, 1024 * 1024);
    dl_pause(id);
    wait_state(id, "paused");
    server(1, 0, 0, 0);
    snprintf(url, sizeof(url), "http://localhost:%d/needs.bin", g_port);
    dl_set_url(id, url, NULL, 1, err, sizeof(err));
    v = wait_for(id, 0);
    check(!strcmp(v.state, "failed"), "headers: a new link on another host does not get them");
    dl_remove(id);
    snprintf(o.cookie, sizeof(o.cookie), "a=1\r\nHost: evil");
    check(!dl_add(url, g_dl_dir, "", 4, 0, &o, err, sizeof(err)), "headers: more than one line is refused");
}

static void test_dl_add_outside_roots_refused(void)
{
    /* arrange */
    char err[192];
    /* act */
    int id = dl_add("http://127.0.0.1/x", "/etc", "", 8, 0, NULL, err, sizeof(err));
    int bad = dl_add("ftp://x/y", g_dl_dir, "", 8, 0, NULL, err, sizeof(err));
    /* assert */
    check(!id && !bad, "folder outside the roots and non-http links refused");
}

static long long part_size(const char *name)
{
    char path[600];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", g_dl_dir, name);
    return stat(path, &st) == 0 ? (long long)st.st_size : 0;
}

static void test_dl_in_order_restart_keeps_recycled_chunks(void)
{
    /* arrange */
    setenv("PS5DM_IN_ORDER", "1", 1);
    setenv("PS5DM_CHUNK", "65536", 1);
    server(1, 0, 0, 2000);
    int id = add("/files/game.bin", 4);
    wait_for(id, FILE_SIZE / 3);
    dl_pause(id);
    wait_state(id, "paused");
    long long bytes = part_size("game.bin.part");
    /* act */
    dl_stop();
    dl_init(g_state);
    server(0, 0, 0, 0);
    dl_resume(id);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "failed") && v.done == bytes && bytes > 0 && bytes < FILE_SIZE &&
          part_size("game.bin.part") == bytes, "missing ranges: sequential progress kept");
    server(1, 0, 0, 0);
    dl_retry(id, -1);
    v = wait_for(id, 0);
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0) && S.sent < FILE_SIZE,
          "sequential restart: original bytes reused and final file matches");
    dl_remove(id);
    remove_file("game.bin");
    unsetenv("PS5DM_CHUNK");
    unsetenv("PS5DM_IN_ORDER");
}

static void test_dl_short_partial_file_blocks_resume(void)
{
    /* arrange */
    char path[600];
    snprintf(path, sizeof(path), "%s/game.bin.part", g_dl_dir);
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", 4);
    wait_for(id, FILE_SIZE / 3);
    dl_pause(id);
    wait_state(id, "paused");
    /* act */
    check(truncate(path, 1234) == 0, "simulate a short partial file");
    dl_resume(id);
    view_t v = wait_for(id, 0);
    /* assert */
    check(!strcmp(v.state, "failed") && part_size("game.bin.part") == 1234,
          "a short partial file is neither extended nor overwritten");
    dl_remove(id);
}

static void test_dl_in_order_drive_file_never_runs_ahead(void)
{
    /* arrange */
    server(1, 0, 0, 300);
    setenv("PS5DM_IN_ORDER", "1", 1);
    /* act: with 2 connections the second half would be written 6 MiB ahead */
    int id = add("/files/game.bin", 2);
    int ahead = 0, samples = 0;
    view_t v;
    for (int i = 0; i < 3000; i++) {
        long long on_disk = part_size("game.bin.part");
        v = view(id);
        if (strcmp(v.state, "queued") && strcmp(v.state, "running")) break;
        if (on_disk > v.done + 4 * 1024 * 1024) ahead = 1;  /* one write may be on disk and not yet counted */
        samples++;
        sleep_ms(5);
    }
    v = wait_for(id, 0);
    unsetenv("PS5DM_IN_ORDER");
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "in order: done, bytes match");
    check(samples > 10 && !ahead, "in order: the part file never grows past what is done");
    check(v.accepted > 1, "in order: several connections at once");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_in_order_more_chunks_than_slots_keeps_every_connection(void)
{
    /* arrange: 16 KiB chunks make the file 768 chunks, past the 256 slots of the list */
    server(1, 0, 0, 2000);
    setenv("PS5DM_IN_ORDER", "1", 1);
    setenv("PS5DM_CHUNK", "16384", 1);
    /* act */
    int id = add("/files/game.bin", 4);
    int late = 0, many = 0;
    view_t v;
    for (int i = 0; i < 3000; i++) {
        v = view(id);
        if (strcmp(v.state, "queued") && strcmp(v.state, "running")) break;
        if (v.done > 300 * 16384 && v.done < FILE_SIZE - 1024 * 1024) {
            late++;
            if (v.active > 1) many++;
        }
        sleep_ms(5);
    }
    v = wait_for(id, 0);
    unsetenv("PS5DM_CHUNK");
    unsetenv("PS5DM_IN_ORDER");
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "past the slots: done, bytes match");
    check(late > 5 && many * 2 > late, "past the slots: still several connections at once");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_window_delayed_head_bounds_read_ahead(void)
{
    /* arrange */
    setenv("PS5DM_IN_ORDER", "1", 1);
    setenv("PS5DM_CHUNK", "65536", 1);
    server(1, 0, 0, 0);
    /* act */
    int id = add("/lag.bin", 4);
    long long sent = 0;
    for (int i = 0; i < 200 && sent < 7 * 65536; i++) {
        sleep_ms(10);
        pthread_mutex_lock(&S.lock);
        sent = S.sent;
        pthread_mutex_unlock(&S.lock);
    }
    /* assert */
    check(sent >= 7 * 65536 && sent <= 7 * 65536 + 1 && part_size("game.bin.part") == 0,
          "four workers prefetch seven chunks without writing past a delayed first chunk");
    view_t v = wait_for(id, 0);
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "delayed head: bytes match");
    dl_remove(id);
    remove_file("game.bin");
    unsetenv("PS5DM_CHUNK");
    unsetenv("PS5DM_IN_ORDER");
}

static void test_dl_in_order_drive_refused_and_cut_connections_file_matches(void)
{
    /* arrange */
    server(1, 3, 6, 100);
    setenv("PS5DM_IN_ORDER", "1", 1);
    /* act */
    int id = add("/files/game.bin", 8);
    view_t v = wait_for(id, 0);
    unsetenv("PS5DM_IN_ORDER");
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "in order, refused and cut: done, bytes match");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_auto_in_order_starts_at_eight_and_scales_up(void)
{
    /* arrange: slow per-connection reads make 8 -> 16 give a large useful-speed gain */
    setenv("PS5DM_IN_ORDER", "1", 1);
    setenv("PS5DM_CHUNK", "65536", 1);
    setenv("PS5DM_AUTO_MS", "350", 1);
    server(1, 0, 0, 8000);
    /* act */
    int id = add("/files/game.bin", DL_CONNS_AUTO);
    view_t start_v = view(id);
    view_t v = wait_for(id, 0);
    unsetenv("PS5DM_AUTO_MS");
    unsetenv("PS5DM_CHUNK");
    unsetenv("PS5DM_IN_ORDER");
    /* assert */
    check(start_v.auto_conns == 1 && start_v.conns == 8, "auto: starts with 8 connections");
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "auto scale up: done and bytes match");
    check(v.auto_conns == 1 && v.conns >= 16 && v.accepted >= 16, "auto scale up: grew from 8 to at least 16");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_auto_full_drive_speed_keeps_the_connections(void)
{
    /* arrange: the network is fast, and each 64 KB takes the drive 25 ms */
    setenv("PS5DM_IN_ORDER", "1", 1);
    setenv("PS5DM_CHUNK", "65536", 1);
    setenv("PS5DM_AUTO_MS", "300", 1);
    setenv("PS5DM_WRITE_MS", "25", 1);
    server(1, 0, 0, 0);
    /* act */
    int id = add("/files/game.bin", DL_CONNS_AUTO);
    view_t v = wait_for(id, 0);
    unsetenv("PS5DM_WRITE_MS");
    unsetenv("PS5DM_AUTO_MS");
    unsetenv("PS5DM_CHUNK");
    unsetenv("PS5DM_IN_ORDER");
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "auto slow drive: done and bytes match");
    check(v.auto_conns == 1 && v.conns == 8, "auto slow drive: a busy drive neither lowers nor raises the connections");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_auto_server_limit_scales_down_and_caps(void)
{
    /* arrange */
    setenv("PS5DM_AUTO_MS", "300", 1);
    server(1, 2, 0, 2000);
    /* act */
    int id = add("/files/game.bin", DL_CONNS_AUTO);
    view_t v = wait_for(id, 0);
    unsetenv("PS5DM_AUTO_MS");
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "auto limit of 2: done and bytes match");
    check(v.auto_conns == 1 && v.refused > 0 && v.conns <= 2 && v.accepted == 2, "auto limit of 2: capped at server limit");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_auto_manual_option_stays_fixed(void)
{
    /* arrange */
    setenv("PS5DM_IN_ORDER", "1", 1);
    setenv("PS5DM_CHUNK", "65536", 1);
    setenv("PS5DM_AUTO_MS", "300", 1);
    server(1, 0, 0, 6000);
    /* act */
    int id = add("/files/game.bin", 4);
    view_t v = wait_for(id, 0);
    unsetenv("PS5DM_AUTO_MS");
    unsetenv("PS5DM_CHUNK");
    unsetenv("PS5DM_IN_ORDER");
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "manual with auto env: done and bytes match");
    check(v.auto_conns == 0 && v.conns == 4 && v.accepted <= 4, "manual: stays fixed at 4 connections");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_auto_pause_restart_resume_keeps_mode(void)
{
    /* arrange */
    setenv("PS5DM_AUTO_MS", "300", 1);
    server(1, 0, 0, 4000);
    int id = add("/files/game.bin", DL_CONNS_AUTO);
    wait_for(id, FILE_SIZE / 3);
    dl_pause(id);
    wait_state(id, "paused");
    /* act */
    dl_stop();
    dl_init(g_state);
    view_t loaded = view(id);
    server(1, 0, 0, 0);
    dl_resume(id);
    view_t v = wait_for(id, 0);
    unsetenv("PS5DM_AUTO_MS");
    /* assert */
    check(!strcmp(loaded.state, "paused") && loaded.auto_conns == 1 && loaded.done > 0, "auto resume: mode and progress kept");
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "auto resume: done and bytes match");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_auto_torbox_url_capped_at_four(void)
{
    /* arrange: pause scheduler before adding so no external request is ever made */
    char err[192];
    dl_stop();
    /* act */
    int id = dl_add("https://api.torbox.app/v1/api/torrents/requestdl?torrent_id=1&file_id=0", g_dl_dir, "", DL_CONNS_AUTO, 1, NULL, err, sizeof(err));
    view_t v = view(id);
    dl_remove(id);
    dl_init(g_state);
    /* assert */
    check(id > 0 && v.auto_conns == 1 && v.conns == 4, "auto TorBox URL: capped at 4 connections");
}

static void test_dl_in_order_keep_alive_reuses_sockets(void)
{
    /* arrange: 12 MiB in 256 KiB chunks = 48 requests over 4 workers */
    setenv("PS5DM_IN_ORDER", "1", 1);
    setenv("PS5DM_CHUNK", "262144", 1);
    pthread_mutex_lock(&S.lock);
    S.keep_alive = 1;
    S.tcp_conns = 0;
    S.http_reqs = 0;
    pthread_mutex_unlock(&S.lock);
    server(1, 0, 0, 0);
    /* act */
    int id = add("/files/game.bin", 4);
    view_t v = wait_for(id, 0);
    pthread_mutex_lock(&S.lock);
    int tcp = S.tcp_conns, reqs = S.http_reqs;
    S.keep_alive = 0;
    pthread_mutex_unlock(&S.lock);
    unsetenv("PS5DM_CHUNK");
    unsetenv("PS5DM_IN_ORDER");
    /* assert: far fewer TCP connections than HTTP chunk requests */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "keep-alive: done and bytes match");
    check(reqs >= 40 && tcp < reqs / 4, "keep-alive: sockets reused across sequential chunks");
    dl_remove(id);
    remove_file("game.bin");
}

static void test_dl_in_order_head_hedge_rescues_slow_chunk(void)
{
    /* arrange: first request to chunk 0 stalls 900 ms; hedge triggers at 150 ms and wins cleanly */
    setenv("PS5DM_IN_ORDER", "1", 1);
    setenv("PS5DM_CHUNK", "65536", 1);
    setenv("PS5DM_HEDGE_MS", "150", 1);
    server(1, 0, 0, 0);
    /* act */
    int id = add("/lag-once.bin", 4);
    view_t v = wait_for(id, 0);
    unsetenv("PS5DM_HEDGE_MS");
    unsetenv("PS5DM_CHUNK");
    unsetenv("PS5DM_IN_ORDER");
    /* assert */
    check(!strcmp(v.state, "done") && file_matches("game.bin", 0), "head hedge: done and bytes match");
    dl_remove(id);
    remove_file("game.bin");
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_dl_XXXXXX";
    if (!mkdtemp(tmpl)) return 1;
    snprintf(g_root, sizeof(g_root), "%s", tmpl);
    snprintf(g_state, sizeof(g_state), "%s/state", g_root);
    snprintf(g_dl_dir, sizeof(g_dl_dir), "%s/dl", g_root);
    mkdir(g_state, 0777);
    mkdir(g_dl_dir, 0777);
    char logp[400];
    snprintf(logp, sizeof(logp), "%s/log.txt", g_root);
    log_init(logp);
    const char *roots[] = { g_root };
    fs_set_roots(roots, 1);
    fs_set_changed(history_path_changed);
    history_init(g_state);
    settings_init(g_state);
    if (!start_server() || !http_init() || !dl_init(g_state)) {
        printf("test_dl_local: setup failed\n");
        return 1;
    }

    test_dl_ranges_eight_connections_file_matches();
    test_dl_no_ranges_one_connection_file_matches();
    test_dl_server_limits_connections_goes_on_with_accepted();
    test_dl_cut_connections_retry_file_matches();
    test_dl_in_order_drive_file_never_runs_ahead();
    test_dl_in_order_more_chunks_than_slots_keeps_every_connection();
    test_dl_in_order_drive_refused_and_cut_connections_file_matches();
    test_dl_window_delayed_head_bounds_read_ahead();
    test_dl_auto_in_order_starts_at_eight_and_scales_up();
    test_dl_auto_full_drive_speed_keeps_the_connections();
    test_dl_auto_server_limit_scales_down_and_caps();
    test_dl_auto_manual_option_stays_fixed();
    test_dl_auto_pause_restart_resume_keeps_mode();
    test_dl_auto_torbox_url_capped_at_four();
    test_dl_in_order_keep_alive_reuses_sockets();
    test_dl_in_order_head_hedge_rescues_slow_chunk();
    test_dl_redirect_followed_file_matches();
    test_http_get_redirect_loop_stops_at_first_return();
    test_dl_pause_restart_resume_keeps_what_was_done();
    test_dl_file_changed_on_server_preserves_progress();
    test_dl_in_order_restart_keeps_recycled_chunks();
    test_dl_short_partial_file_blocks_resume();
    test_dl_cancel_deletes_temporary_files();
    test_history_move_delete_cancel_follow_the_file();
    test_dl_page_link_refused_keeps_part();
    test_dl_page_link_just_given_is_opened_once();
    test_dl_power_off_while_running_resumes_same_name();
    test_dl_speed_limit_holds_and_comes_off();
    test_dl_headers_go_to_own_host_only();
    test_dl_add_outside_roots_refused();
    dl_stop();

    char cmd[400];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_dl_local: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
