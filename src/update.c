#include "update.h"
#include "http.h"
#include "log.h"
#include "ui_text.h"
#include "util.h"
#include "version.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define REPO "jpemendonca/PS5-Download-Manager"
#define ELF_NAME "PS5-Download-Manager.elf"
#define LOADER_PORT 9021
#define FIRST_CHECK_MS 15000
#define CHECK_EVERY_MS (6LL * 3600 * 1000)
#define RETRY_MS (30LL * 60 * 1000)
#define BODY_MAX (512 * 1024)
#define ELF_MAX (32 * 1024 * 1024)
/* The new copy stops this one within seconds of starting */
#define SENT_WAIT_MS 60000

enum { U_IDLE, U_CHECKING, U_DOWNLOADING, U_SENDING, U_SENT, U_FAILED };
static const char *const k_states[] = { "idle", "checking", "downloading", "sending", "sent", "failed" };

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static int g_started;
static volatile int g_running, g_check_asked, g_install_asked;
static int g_state;
static char g_latest[48], g_error[192];
static long long g_got, g_total, g_sent_at;

static void set_state(int state, const char *error)
{
    pthread_mutex_lock(&g_lock);
    g_state = state;
    snprintf(g_error, sizeof(g_error), "%s", error ? error : "");
    pthread_mutex_unlock(&g_lock);
}

/* Where to ask. The PC build has no HTTPS: it asks $PS5DM_UPDATE_BASE, a local stand-in, or nothing. */
static int latest_url(char *out, size_t n)
{
#ifdef __PROSPERO__
    snprintf(out, n, "https://api.github.com/repos/" REPO "/releases/latest");
    return 1;
#else
    const char *base = getenv("PS5DM_UPDATE_BASE");
    if (!base || !base[0]) return 0;
    snprintf(out, n, "%s/latest", base);
    return 1;
#endif
}

static void elf_url(const char *tag, char *out, size_t n)
{
#ifdef __PROSPERO__
    snprintf(out, n, "https://github.com/" REPO "/releases/download/%s/" ELF_NAME, tag);
#else
    const char *base = getenv("PS5DM_UPDATE_BASE");
    snprintf(out, n, "%s/download/%s/" ELF_NAME, base ? base : "", tag);
#endif
}

static void version_parts(const char *v, int out[3])
{
    out[0] = out[1] = out[2] = 0;
    if (*v == 'v' || *v == 'V') v++;
    for (int i = 0; i < 3 && *v >= '0' && *v <= '9'; i++) {
        out[i] = (int)strtol(v, (char **)&v, 10);
        if (*v != '.') break;
        v++;
    }
}

int upd_newer(const char *a, const char *b)
{
    int x[3], y[3];
    version_parts(a, x);
    version_parts(b, y);
    for (int i = 0; i < 3; i++)
        if (x[i] != y[i]) return x[i] > y[i];
    return 0;
}

/* Reads a whole body into a new buffer (NUL-terminated). Returns its length, or -1. */
static long long fetch(const char *url, int max, char **out, int show_progress, char *err, size_t errn)
{
    static http_opts_t opts; /* 7 KB: off the stack, and only the update thread fetches */
    http_info_t info;
    memset(&opts, 0, sizeof(opts));
    snprintf(opts.agent, sizeof(opts.agent), "PS5-Download-Manager/%s", PSDM_VERSION);
    /* HTTPS on the PS5 does not pass verification (SPECS, 1 Dec), as for downloads */
    http_conn_t *c = http_get(url, -1, -1, 1, &opts, url, &info, NULL, 0);
    if (!c) {
        snprintf(err, errn, "%s", info.error[0] ? info.error : "no answer");
        if (info.status) snprintf(err, errn, "GitHub answered HTTP %d", info.status);
        return -1;
    }
    if (info.length > max) {
        http_close(c);
        snprintf(err, errn, "the file is too big (%lld bytes)", info.length);
        return -1;
    }
    long long cap = info.length >= 0 ? info.length : max;
    char *buf = malloc((size_t)cap + 1);
    long long len = 0;
    int r = 0;
    if (show_progress) {
        pthread_mutex_lock(&g_lock);
        g_got = 0;
        g_total = info.length;
        pthread_mutex_unlock(&g_lock);
    }
    while (buf && len < cap && g_running && (r = http_read(c, buf + len, (size_t)(cap - len))) > 0) {
        len += r;
        if (show_progress) {
            pthread_mutex_lock(&g_lock);
            g_got = len;
            pthread_mutex_unlock(&g_lock);
        }
    }
    http_close(c);
    if (!buf || r < 0 || !g_running || (info.length >= 0 && len != info.length)) {
        free(buf);
        snprintf(err, errn, "%s", !buf ? "out of memory" : "the download stopped halfway");
        return -1;
    }
    buf[len] = 0;
    *out = buf;
    return len;
}

static void check_now(void)
{
    char url[512], err[192] = "", tag[48] = "";
    if (!latest_url(url, sizeof(url))) return;
    set_state(U_CHECKING, NULL);
    char *body = NULL;
    long long n = fetch(url, BODY_MAX, &body, 0, err, sizeof(err));
    if (n > 0 && body[0] == '{' && json_str(body, "tag_name", tag, sizeof(tag)) && tag[0]) {
        pthread_mutex_lock(&g_lock);
        int first = !g_latest[0] || upd_newer(tag, g_latest);
        snprintf(g_latest, sizeof(g_latest), "%s", tag);
        pthread_mutex_unlock(&g_lock);
        int newer = upd_newer(tag, PSDM_VERSION);
        log_line("update: latest release %s, this is %s%s", tag, PSDM_VERSION, newer ? ": a newer one is out" : "");
        if (newer && first) notify_ps5(ui_text(UI_UPDATE), tag[0] == 'v' ? tag + 1 : tag);
        set_state(U_IDLE, NULL);
    } else {
        if (n > 0) snprintf(err, sizeof(err), "GitHub's answer had no version");
        log_line("update: could not ask for the latest release: %s", err);
        set_state(U_IDLE, err);
    }
    free(body);
}

/* Hands the ELF to the loader on the console, as a PC sends a payload. Returns 1 when all of it went. */
static int send_to_loader(const char *elf, long long len, char *err, size_t errn)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(LOADER_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
        if (fd >= 0) close(fd);
        snprintf(err, errn, "no payload loader on port %d", LOADER_PORT);
        return 0;
    }
    long long off = 0;
    while (off < len) {
        ssize_t w = send(fd, elf + off, (size_t)(len - off), 0);
        if (w <= 0) break;
        off += w;
    }
    shutdown(fd, SHUT_WR);
    close(fd);
    if (off != len) snprintf(err, errn, "the loader took %lld of %lld bytes", off, len);
    return off == len;
}

static void install_now(void)
{
    char tag[48], url[512], err[192] = "";
    pthread_mutex_lock(&g_lock);
    snprintf(tag, sizeof(tag), "%s", g_latest);
    pthread_mutex_unlock(&g_lock);
    elf_url(tag, url, sizeof(url));
    log_line("update: downloading %s of %s", ELF_NAME, tag);
    set_state(U_DOWNLOADING, NULL);
    char *elf = NULL;
    long long n = fetch(url, ELF_MAX, &elf, 1, err, sizeof(err));
    if (n >= 0 && (n < 64 || memcmp(elf, "\177ELF", 4) != 0)) snprintf(err, sizeof(err), "what came is not a payload");
    if (err[0]) {
        free(elf);
        log_line("update: %s failed: %s", tag, err);
        set_state(U_FAILED, err);
        return;
    }
    set_state(U_SENDING, NULL);
    int ok = send_to_loader(elf, n, err, sizeof(err));
    free(elf);
    if (!ok) {
        log_line("update: %s not sent: %s", tag, err);
        set_state(U_FAILED, err);
        return;
    }
    log_line("update: %s (%lld bytes) sent to the loader, waiting for it to take over", tag, n);
    pthread_mutex_lock(&g_lock);
    g_sent_at = now_ms();
    pthread_mutex_unlock(&g_lock);
    set_state(U_SENT, NULL);
}

static int still_sent(void)
{
    pthread_mutex_lock(&g_lock);
    int sent = g_state == U_SENT;
    pthread_mutex_unlock(&g_lock);
    return sent;
}

static void *update_thread(void *arg)
{
    (void)arg;
    log_thread_name("update");
    long long next = now_ms() + FIRST_CHECK_MS;
    while (g_running) {
        sleep_ms(250);
        long long now = now_ms();
        if (g_install_asked) {
            g_install_asked = 0;
            install_now();
        }
        pthread_mutex_lock(&g_lock);
        int stuck = g_state == U_SENT && now - g_sent_at > SENT_WAIT_MS;
        pthread_mutex_unlock(&g_lock);
        if (stuck) {
            log_line("update: the new copy did not take over in %d s", SENT_WAIT_MS / 1000);
            set_state(U_FAILED, "the new version did not start");
        }
        if ((g_check_asked || now >= next) && !still_sent()) {
            g_check_asked = 0;
            check_now();
            pthread_mutex_lock(&g_lock);
            int failed = g_error[0] != 0;
            pthread_mutex_unlock(&g_lock);
            next = now_ms() + (failed ? RETRY_MS : CHECK_EVERY_MS);
        }
    }
    return NULL;
}

void upd_init(void)
{
    g_running = 1;
    g_started = thread_start(&g_thread, update_thread, NULL, "update");
    if (!g_started) log_line("update: the thread did not start");
}

void upd_stop(void)
{
    g_running = 0;
    if (g_started) pthread_join(g_thread, NULL);
    g_started = 0;
}

int upd_install(char *err, size_t errn)
{
    pthread_mutex_lock(&g_lock);
    int busy = g_state == U_DOWNLOADING || g_state == U_SENDING || g_state == U_SENT || g_install_asked;
    int newer = g_latest[0] && upd_newer(g_latest, PSDM_VERSION);
    if (!busy && newer) g_install_asked = 1;
    pthread_mutex_unlock(&g_lock);
    if (busy) snprintf(err, errn, "an update is already on its way");
    else if (!newer) snprintf(err, errn, "this is already the latest version");
    return !busy && newer;
}

void upd_check(void)
{
    g_check_asked = 1;
}

void upd_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    const char *latest = g_latest[0] == 'v' ? g_latest + 1 : g_latest;
    jb_printf(b, "\"update\":{\"state\":\"%s\",\"latest\":", k_states[g_state]);
    jb_str(b, latest);
    jb_printf(b, ",\"newer\":%s,\"got\":%lld,\"total\":%lld,\"error\":", g_latest[0] && upd_newer(g_latest, PSDM_VERSION) ? "true" : "false",
              g_got, g_total);
    jb_str(b, g_error);
    jb_printf(b, "}");
    pthread_mutex_unlock(&g_lock);
}
