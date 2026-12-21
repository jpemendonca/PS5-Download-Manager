#include "catch.h"
#include "dl.h"
#include "history.h"
#include "http.h"
#include "log.h"
#include "saved.h"
#include "ui_text.h"
#include "util.h"

#include <ctype.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef __PROSPERO__
#include <dlfcn.h>
#include <ps5/kernel.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>
#endif

/* The browser of the PS5 does not download files, and tells nobody where it was sent to. The link a
 * page leads to is in the memory of the browser's network process, which is only read, and only
 * while the user has the page open from here (the idea is Orbit Store's). */

#define WATCH_MS     120000
#define SETTLE_MS    6000        /* after the first file, time for others to show up */
#define NO_BROWSER_MS 15000
#define CHUNK        65536
#define CHUNK_MS     8           /* one chunk each: under 8 MB a second */
#define SLICE        (4 * 1024 * 1024)
#define URL_MAX_LEN     2048
#define OVERLAP      (URL_MAX_LEN * 2)
#define MAX_PROC     4
#define MAX_SEEN     256
#define MAX_TRIES    40          /* links asked for in one go */
#define MAX_GUESSES  12          /* of them, those without a file's name */
#define RETRY_MS     10000
#define MAX_FILES    6
#define MIN_FILE     (1024 * 1024)
#define MAX_OLD      2048
#define MAX_TAKEN    64
#define SAME_NAME    4           /* characters of a file's name that tell it is the same one */
#define OLD_MS       15000       /* the most the links already there may take to read */

enum { C_IDLE, C_OPENING, C_WATCHING, C_CHOOSE, C_ADDED, C_FAILED, C_CANCELLED };
static const char *const k_state[] = { "idle", "opening", "watching", "choose", "added", "failed", "cancelled" };

typedef struct {
    char url[HTTP_URL_MAX], name[256], host[128];
    long long size;
    int earlier;                 /* the same name and size as a download from before */
} file_t;

typedef struct {
    uint64_t hash;
    int tries;
    long long again;             /* when it may be asked for again; -1 for never */
} seen_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int state, download, port, insecure;
    char page[HTTP_URL_MAX], host[128], error[32];
    long long until, ended;
    file_t file[MAX_FILES];
    int nfile;
} g_c;
static volatile int g_cancel, g_busy;
static pthread_t g_thread;
static int g_has_thread;

/* Only the watching thread uses these */
static seen_t g_seen[MAX_SEEN];
static int g_nseen, g_tries, g_guesses;
static struct {
    char url[URL_MAX_LEN];
    int score;
} g_wait[MAX_SEEN];              /* found in what was just read, to be asked for */
static int g_nwait;
static char *g_old[MAX_OLD];      /* links that were in the browser before the page opened */
static int g_nold, g_reading_old;
static char *g_saved[SAVED_MAX];  /* links of the Saved tab, which our own page brings into the browser */
static int g_nsaved, g_ndamaged;
static struct {
    uint64_t link, page;
} g_taken[MAX_TAKEN];             /* files found before and the page each came from, while the payload runs */
static int g_ntaken;

/* ---------- links in bytes ---------- */

static int edge(unsigned c)
{
    return c == 0 || c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '"' || c == '\'' || c == '<' || c == '>';
}

/* The character at *at, in step bytes (2 for UTF-16), with JSON's escaped slash undone. Returns 0 at
 * the end of the bytes, and for a character that is no link's. */
static int next_char(const unsigned char *b, size_t len, size_t step, size_t *at, unsigned *c)
{
    if (*at + step > len || (step == 2 && b[*at + 1])) return 0;
    *c = b[*at];
    *at += step;
    if (*c == '\\' && *at + step <= len && b[*at] == '/' && (step == 1 || !b[*at + 1])) {
        *c = '/';
        *at += step;
    }
    return 1;
}

void catch_links(const unsigned char *b, size_t len, void (*each)(void *ctx, const char *link), void *ctx)
{
    static const char http[] = "http";
    for (size_t step = 1; step <= 2; step++) {
        for (size_t i = 0; i + 12 * step <= len; i++) {
            if (b[i] != 'h') continue;
            size_t k = 0;
            while (k < 4 && b[i + k * step] == (unsigned char)http[k] && (step == 1 || !b[i + k * step + 1])) k++;
            if (k < 4 || (i >= step && !edge(b[i - step]))) continue;
            char link[URL_MAX_LEN];
            size_t at = i, o = 0;
            unsigned c;
            int whole = 0;
            while (o + 1 < sizeof(link) && next_char(b, len, step, &at, &c)) {
                if (edge(c)) {
                    whole = 1;
                    break;
                }
                if (c < 33 || c > 126 || c == '\\' || c == '^' || c == '`' || c == '{' || c == '}' || c == '|') break;
                link[o++] = (char)c;
                /* &amp; as a page writes it */
                if (o >= 5 && !memcmp(link + o - 5, "&amp;", 5)) o -= 4;
            }
            link[o] = 0;
            if (!whole) continue;
            size_t head = !strncmp(link, "https://", 8) ? 8 : !strncmp(link, "http://", 7) ? 7 : 0;
            if (head && o > head + 3) each(ctx, link);
        }
    }
}

/* Host in lower case, without the port, and where the path starts */
static int split(const char *url, char *host, size_t n, const char **path)
{
    const char *s = !strncasecmp(url, "https://", 8) ? url + 8 : !strncasecmp(url, "http://", 7) ? url + 7 : NULL;
    if (!s) return 0;
    size_t all = strcspn(s, "/?#"), len = strcspn(s, ":/?#");
    if (len == 0 || len >= n || memchr(s, '@', all)) return 0;
    for (size_t i = 0; i < len; i++) host[i] = (char)tolower((unsigned char)s[i]);
    host[len] = 0;
    *path = s + all;
    return 1;
}

/* The site a host belongs to: its last two labels, or three under the likes of co.uk and com.br */
static const char *site_of(const char *host)
{
    const char *dot[3] = { NULL, NULL, NULL };  /* the last one first */
    for (const char *p = host; *p; p++)
        if (*p == '.') {
            dot[2] = dot[1];
            dot[1] = dot[0];
            dot[0] = p;
        }
    if (!dot[1]) return host;
    size_t last = strlen(dot[0] + 1), second = (size_t)(dot[0] - dot[1] - 1);
    if (last == 2 && second <= 3) return dot[2] ? dot[2] + 1 : host;
    return dot[1] + 1;
}

static int same_site(const char *a, const char *b)
{
    /* Vikingfile sends its file pages to another name of its own (Dec 2026) */
    static const char *const viking[] = { "vikingfile.com", "vik1ngf1le.online" };
    const char *x = site_of(a), *y = site_of(b);
    if (!strcmp(x, y)) return 1;
    return (!strcmp(x, viking[0]) && !strcmp(y, viking[1])) || (!strcmp(x, viking[1]) && !strcmp(y, viking[0]));
}

/* The console's own network is never asked */
static int private_host(const char *h)
{
    int a, b;
    if (!strchr(h, '.') || !strcmp(h + (strlen(h) > 6 ? strlen(h) - 6 : 0), ".local")) return 1;
    if (h[strspn(h, "0123456789.")] != 0 || sscanf(h, "%d.%d.", &a, &b) != 2) return 0;
    return a == 0 || a == 10 || a == 127 || a >= 224 || (a == 100 && b >= 64 && b < 128) || (a == 169 && b == 254) ||
           (a == 172 && b >= 16 && b < 32) || (a == 192 && b == 168);
}

/* One of the extensions in list ends a word inside [s, s + len) */
static int has_ext(const char *s, size_t len, const char *const *list)
{
    for (size_t i = 0; i < len; i++) {
        if (s[i] != '.') continue;
        for (int k = 0; list[k]; k++) {
            size_t n = strlen(list[k]);
            if (i + 1 + n <= len && !strncasecmp(s + i + 1, list[k], n) && (i + 1 + n == len || !isalnum((unsigned char)s[i + 1 + n])))
                return 1;
        }
    }
    return 0;
}

static const char *const k_files[] = { "zip", "rar", "7z", "pkg", "fpkg", "ffpkg", "ffpfs", "ffpfsc", "exfat", "tar", "tgz", "txz", "gz", "xz",
                                     "zst", "bin", "iso", "img", "elf", "r00", "001", NULL };

int catch_score(const char *page, const char *link)
{
    static const char *const parts[] = { "html", "htm", "php", "asp", "aspx", "js", "mjs", "css", "json", "xml", "txt", "svg", "png", "jpg",
                                         "jpeg", "gif", "webp", "avif", "ico", "woff", "woff2", "ttf", "map", "wasm", "mp3", "mp4", "webm", "m3u8", "apk", "exe", NULL };
    static const char *const ways[] = { "/d/", "/dl/", "/download", "/get/", "/dload", NULL };
    char h[128], ph[128];
    const char *path, *page_path;
    if (!split(link, h, sizeof(h), &path) || !split(page, ph, sizeof(ph), &page_path) || private_host(h)) return 0;
    size_t page_len = strcspn(page, "#"), link_len = strcspn(link, "#");
    if (page_len == link_len && !strncmp(page, link, page_len)) return 0;
    size_t len = strcspn(path, "?#");
    const char *last = path, *query = path + len;
    for (const char *p = path; p < path + len; p++)
        if (*p == '/') last = p + 1;
    size_t last_len = (size_t)(path + len - last);
    if (has_ext(last, last_len, k_files)) return 2;
    /* A signed link to a store often names the file in its query */
    if (*query == '?' && (strstr(query, "filename") || strstr(query, "disposition")) && has_ext(query, strlen(query), k_files)) return 2;
    if (!same_site(h, ph) || len < 2 || has_ext(last, last_len, parts)) return 0;
    for (int i = 0; ways[i]; i++)
        if (!strncasecmp(path, ways[i], strlen(ways[i]))) return 1;
    /* A file server of the site: another host, with a long code for a path */
    return strcmp(h, ph) != 0 && strncmp(h, "www.", 4) != 0 && len >= 12 && !strchr(last, '.') ? 1 : 0;
}

/* ---------- is it a file? ---------- */

static uint64_t hash_of(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ULL;
    return h;
}

/* A page without what follows its # */
static uint64_t page_hash(const char *page)
{
    static char p[HTTP_URL_MAX];
    snprintf(p, sizeof(p), "%.*s", (int)strcspn(page, "#"), page);
    return hash_of(p);
}

void catch_taken(const char *page, const char *link)
{
    int i = g_ntaken++ % MAX_TAKEN;
    g_taken[i].link = hash_of(link);
    g_taken[i].page = page_hash(page);
}

/* The file of another page stays in the browser, and was taken for that page's file (PS5, 5 Dec) */
int catch_old_kept(const char *page, const char *link)
{
    uint64_t h = hash_of(link), p = page_hash(page);
    for (int i = 0; i < MAX_TAKEN && i < g_ntaken; i++)
        if (g_taken[i].link == h && g_taken[i].page == p) return 1;
    return 0;
}

/* Where the last part of a link's path starts, and its length; 0 without a path */
static size_t last_part(const char *link, size_t *len)
{
    char h[128];
    const char *path;
    *len = 0;
    if (!split(link, h, sizeof(h), &path) || *path != '/') return 0;
    size_t end = strcspn(path, "?#"), at = end;
    while (path[at - 1] != '/') at--;
    *len = end - at;
    return (size_t)(path - link) + at;
}

/* The browser wrote a certificate over the end of an old link, and what was left passed for a new
 * one: ".../Rayman.Legend-----BEGIN" (PS5, 21 Dec) */
int catch_damaged(const char *known, const char *link)
{
    size_t klen, len, same = 0;
    size_t kat = last_part(known, &klen), at = last_part(link, &len);
    if (!kat || !at || !has_ext(known + kat, klen, k_files)) return 0;
    while (known[same] && known[same] == link[same]) same++;
    if (same >= kat + klen) {
        /* All of it and then more; name.zip.001 is another file */
        const char *more = link + kat + klen;
        return *more && *more != '?' && *more != '#' && !(*more == '.' && isalnum((unsigned char)more[1]));
    }
    return same >= kat + SAME_NAME && !has_ext(link + at, len, k_files);
}

static int is_known(char *const *list, int n, const char *link, int damaged)
{
    for (int i = 0; i < n; i++)
        if (damaged ? catch_damaged(list[i], link) : !strcmp(list[i], link)) return 1;
    return 0;
}

static void note_link(void *ctx, const char *link)
{
    const char *page = ctx;
    int score = catch_score(page, link);
    if (!score || g_nwait == MAX_SEEN || strlen(link) >= URL_MAX_LEN) return;
    uint64_t h = hash_of(link);
    if (is_known(g_old, g_nold, link, 0)) return;
    if (g_reading_old) {
        /* A file found here before is still in the browser when the same page is opened again */
        if (catch_old_kept(page, link)) return;
        if (g_nold < MAX_OLD && (g_old[g_nold] = strdup(link)) != NULL) g_nold++;
        return;
    }
    if (is_known(g_old, g_nold, link, 1) || is_known(g_saved, g_nsaved, link, 1)) {
        char shown[300];
        http_url_for_log(link, shown, sizeof(shown));
        if (!g_ndamaged++) log_line("catch: %s is what is left of an older link, left out", shown);
        return;
    }
    for (int i = 0; i < g_nseen; i++)
        if (g_seen[i].hash == h && (g_seen[i].again < 0 || now_ms() < g_seen[i].again)) return;
    for (int i = 0; i < g_nwait; i++)
        if (!strcmp(g_wait[i].url, link)) return;
    snprintf(g_wait[g_nwait].url, URL_MAX_LEN, "%s", link);
    g_wait[g_nwait++].score = score;
}

/* What the browser sends with a link: the whole page to its own site, only the site to others */
static void referer_for(const char *page, const char *link, http_opts_t *o)
{
    char a[128], b[128];
    const char *pa, *pb;
    memset(o, 0, sizeof(*o));
    if (!split(page, a, sizeof(a), &pa) || !split(link, b, sizeof(b), &pb)) return;
    if (!strcmp(a, b)) snprintf(o->referer, sizeof(o->referer), "%.*s", (int)strcspn(page, "#"), page);
    else snprintf(o->referer, sizeof(o->referer), "%.*s/", (int)(pa - page), page);
    if (!http_opts_ok(o)) memset(o, 0, sizeof(*o));
}

static int is_file(const char *link, int score, const char *page, int insecure, file_t *out)
{
    static http_opts_t opts;
    static char final[HTTP_URL_MAX];
    http_info_t info;
    const char *path;
    char shown[300];
    referer_for(page, link, &opts);
    final[0] = 0;
    http_conn_t *c = http_get(link, 0, 0, insecure, &opts, link, &info, final, sizeof(final));
    long long size = info.range_total > 0 ? info.range_total : info.status == 206 ? -1 : info.length;
    int ok = c && !info.page && (size >= MIN_FILE || (size < 0 && (info.filename[0] || score == 2)));
    if (c) http_close(c);
    http_url_for_log(link, shown, sizeof(shown));
    log_line("catch: %s: status %d, %lld bytes%s: %s", shown, info.status, size, info.page ? ", a page" : "", ok ? "a file" : "no file");
    if (!ok) return 0;
    memset(out, 0, sizeof(*out));
    snprintf(out->url, sizeof(out->url), "%s", link);
    if (info.filename[0]) snprintf(out->name, sizeof(out->name), "%s", info.filename);
    else if (!http_url_name(final[0] ? final : link, out->name, sizeof(out->name))) http_url_name(link, out->name, sizeof(out->name));
    split(link, out->host, sizeof(out->host), &path);
    out->size = size;
    return 1;
}

/* Asks for the links that were just found. Returns how many new files there are, without those that
 * look like one from before. */
static int try_links(const char *page, int insecure)
{
    static file_t f;
    int files = 0;
    for (int score = 2; score >= 1; score--) {
        for (int i = 0; i < g_nwait && !g_cancel; i++) {
            if (g_wait[i].score != score || g_tries >= MAX_TRIES || (score == 1 && g_guesses >= MAX_GUESSES)) continue;
            uint64_t h = hash_of(g_wait[i].url);
            seen_t *s = NULL;
            for (int k = 0; k < g_nseen && !s; k++)
                if (g_seen[k].hash == h) s = &g_seen[k];
            if (!s && g_nseen == MAX_SEEN) continue;
            if (!s) {
                s = &g_seen[g_nseen++];
                memset(s, 0, sizeof(*s));
                s->hash = h;
            }
            g_tries++;
            if (score == 1) g_guesses++;
            /* A link may only work some seconds after it shows up */
            s->again = ++s->tries < 3 ? now_ms() + RETRY_MS : -1;
            if (!is_file(g_wait[i].url, score, page, insecure, &f)) continue;
            s->again = -1;
            catch_taken(page, g_wait[i].url);
            f.earlier = (f.name[0] && f.size > 0 && (history_has_file(f.name, f.size) || dl_has_file(f.name, f.size, g_c.download))) ||
                        is_known(g_saved, g_nsaved, g_wait[i].url, 0);
            if (f.earlier) log_line("catch: %s has a file from before, the page stays open", f.host);
            pthread_mutex_lock(&g_lock);
            int known = g_c.nfile == MAX_FILES;
            for (int k = 0; k < g_c.nfile; k++)
                known |= (!strcmp(g_c.file[k].name, f.name) && g_c.file[k].size == f.size);
            if (!known) {
                g_c.file[g_c.nfile++] = f;
                files += !f.earlier;
            }
            pthread_mutex_unlock(&g_lock);
        }
    }
    g_nwait = 0;
    return files;
}

/* ---------- the PS5's browser ---------- */

typedef struct {
    int pid;
    long long started;           /* tells a process from another one with the same number */
    uint64_t at;                 /* where the next reading goes on from */
} proc_t;

#ifdef __PROSPERO__

static int open_browser(const char *url)
{
    static void *user;
    if (!user) user = dlopen("libSceUserService.sprx", RTLD_NOW | RTLD_LOCAL);
    int (*init)(void *) = user ? (int (*)(void *))dlsym(user, "sceUserServiceInitialize") : NULL;
    int (*term)(void) = user ? (int (*)(void))dlsym(user, "sceUserServiceTerminate") : NULL;
    int (*launch)(const char *, void *) = (int (*)(const char *, void *))dlsym(RTLD_DEFAULT, "sceSystemServiceLaunchWebBrowser");
    if (!launch) {
        log_line("catch: the function that opens the browser was not found");
        return 0;
    }
    int a = init ? init(NULL) : -1, b = launch(url, NULL);
    if (a == 0 && term) term();
    log_line("catch: browser opened (user service 0x%08x, launch 0x%08x)", (unsigned)a, (unsigned)b);
    return b == 0;
}

static void *query(int what, int pid, size_t *size)
{
    int mib[4] = { CTL_KERN, KERN_PROC, what, pid };
    *size = 0;
    if (sysctl(mib, 4, NULL, size, NULL, 0) != 0 || *size == 0 || *size > 8 * 1024 * 1024) return NULL;
    size_t cap = *size + 65536;
    void *buf = calloc(1, cap);
    *size = cap;
    if (buf && sysctl(mib, 4, buf, size, NULL, 0) == 0 && *size <= cap) return buf;
    free(buf);
    return NULL;
}

static int find_browsers(proc_t *list, int max)
{
    size_t size;
    int n = 0, len;
    unsigned char *buf = query(KERN_PROC_PROC, 0, &size);
    for (size_t o = 0; buf && o + sizeof(int) <= size && n < max; o += (size_t)len) {
        struct kinfo_proc k;
        memcpy(&len, buf + o, sizeof(len));
        if (len <= 0 || (size_t)len > size - o) break;
        memset(&k, 0, sizeof(k));
        memcpy(&k, buf + o, (size_t)len < sizeof(k) ? (size_t)len : sizeof(k));
        /* The name is cut at 19 characters on some firmwares, at fewer on others */
        if (k.ki_pid <= 0 || strncmp(k.ki_comm, "SceNKNetworkProc", 16) != 0) continue;
        list[n].pid = k.ki_pid;
        list[n].started = (long long)k.ki_start.tv_sec * 1000000 + k.ki_start.tv_usec;
        list[n++].at = 0;
    }
    free(buf);
    return n;
}

/* Reads on from p->at, up to SLICE bytes, and notes the links in it */
static void read_slice(proc_t *p, char *page)
{
    size_t size, done = 0, kept = 0;
    int len, ended = 1;
    unsigned char *map = query(KERN_PROC_VMMAP, p->pid, &size), *buf = malloc(OVERLAP + CHUNK);
    for (size_t o = 0; map && buf && o + sizeof(int) <= size; o += (size_t)len) {
        struct kinfo_vmentry e;
        memcpy(&len, map + o, sizeof(len));
        if (len <= 0 || (size_t)len > size - o) break;
        memset(&e, 0, sizeof(e));
        memcpy(&e, map + o, (size_t)len < sizeof(e) ? (size_t)len : sizeof(e));
        /* Only its own data: memory it can read and write, that is no file and no code */
        int data = (e.kve_type == KVME_TYPE_DEFAULT || e.kve_type == KVME_TYPE_SWAP) && !e.kve_path[0] &&
                   (e.kve_protection & (KVME_PROT_READ | KVME_PROT_WRITE)) == (KVME_PROT_READ | KVME_PROT_WRITE) &&
                   !(e.kve_protection & KVME_PROT_EXEC) && !(e.kve_flags & KVME_FLAG_NOCOREDUMP) &&
                   e.kve_start >= 0x4000 && e.kve_end <= INT64_MAX;
        if (!data || e.kve_end <= p->at) continue;
        uint64_t at = p->at > e.kve_start ? p->at : e.kve_start;
        kept = 0;
        while (at < e.kve_end && done < SLICE && !g_cancel) {
            size_t take = e.kve_end - at < CHUNK ? (size_t)(e.kve_end - at) : CHUNK;
            if (!g_reading_old) sleep_ms(CHUNK_MS);
            if (kernel_proc_copyout(p->pid, (intptr_t)at, buf + kept, take) != 0) {
                kept = 0;
            } else {
                catch_links(buf, kept + take, note_link, page);
                size_t all = kept + take;
                kept = all < OVERLAP ? all : OVERLAP;
                memmove(buf, buf + all - kept, kept);
            }
            at += take;
            done += take;
        }
        if (at < e.kve_end) {
            /* Back a little, so that a link across two readings is seen whole */
            p->at = at - e.kve_start > OVERLAP ? at - OVERLAP : e.kve_start;
            ended = 0;
            break;
        }
        p->at = e.kve_end;
    }
    if (ended) p->at = 0;
    if (buf) memset(buf, 0, OVERLAP + CHUNK);
    free(buf);
    free(map);
}

#else

/* On a PC there is no such browser: the links come from a file */
static int open_browser(const char *url)
{
    (void)url;
    return getenv("PS5DM_CATCH") != NULL;
}

static int find_browsers(proc_t *list, int max)
{
    list[0] = (proc_t){ 1, 1, 0 };
    return max > 0;
}

static void read_slice(proc_t *p, char *page)
{
    static unsigned char buf[65536];
    const char *path = getenv(g_reading_old ? "PS5DM_CATCH_OLD" : "PS5DM_CATCH");
    FILE *f = path ? fopen(path, "rb") : NULL;
    (void)p;
    if (f) {
        catch_links(buf, fread(buf, 1, sizeof(buf), f), note_link, page);
        fclose(f);
    }
    sleep_ms(200);
}

#endif

/* ---------- a session ---------- */

/* The browser keeps the links of pages it opened before, and those are files too: payloads from
 * GitHub were offered instead of the page's own file (PS5, 4 Dec). They are noted before the page
 * opens, and left out. */
static void note_old_links(char *page)
{
    proc_t list[MAX_PROC];
    long long start = now_ms();
    int n = find_browsers(list, MAX_PROC);
    while (g_nold) free(g_old[--g_nold]);
    while (g_nsaved) free(g_saved[--g_nsaved]);
    while (g_nsaved < SAVED_MAX && (g_saved[g_nsaved] = saved_link(g_nsaved)) != NULL) g_nsaved++;
    g_reading_old = 1;
    for (int i = 0; i < n; i++) {
        do read_slice(&list[i], page);
        while (list[i].at && !g_cancel && now_ms() - start < OLD_MS);
    }
    g_reading_old = 0;
    if (n) log_line("catch: %d link(s) were in the browser already, left out (%lld ms)", g_nold, now_ms() - start);
}

static void end_locked(int state, const char *error)
{
    g_c.state = state;
    g_c.ended = now_ms();
    snprintf(g_c.error, sizeof(g_c.error), "%s", error);
    log_line("catch: %s%s%s", k_state[state], error[0] ? ": " : "", error);
}

static int take_file(const file_t *f, char *err, size_t errn)
{
    static http_opts_t opts;
    static char page[HTTP_URL_MAX];
    pthread_mutex_lock(&g_lock);
    int id = g_c.download;
    snprintf(page, sizeof(page), "%s", g_c.page);
    pthread_mutex_unlock(&g_lock);
    referer_for(page, f->url, &opts);
    int ok = dl_set_url(id, f->url, &opts, 0, err, errn);
    if (ok) notify_ps5(ui_text(UI_CATCH_ADDED), f->name[0] ? f->name : f->host);
    return ok;
}

/* Back from the site to our own page */
static void come_back(int port)
{
    char home[48];
    snprintf(home, sizeof(home), "http://127.0.0.1:%d/", port);
    open_browser(home);
}

static void *watch(void *arg)
{
    static char page[HTTP_URL_MAX];
    static file_t only;
    proc_t list[MAX_PROC], found[MAX_PROC];
    char err[192] = "";
    int n = 0, port, insecure, came = 0;
    (void)arg;
    pthread_mutex_lock(&g_lock);
    snprintf(page, sizeof(page), "%s", g_c.page);
    port = g_c.port;
    insecure = g_c.insecure;
    pthread_mutex_unlock(&g_lock);
    g_nseen = g_nwait = g_tries = g_guesses = g_ndamaged = 0;
    note_old_links(page);
    if (!open_browser(page)) {
        pthread_mutex_lock(&g_lock);
        end_locked(C_FAILED, "open");
        pthread_mutex_unlock(&g_lock);
        g_busy = 0;
        return NULL;
    }
    long long start = now_ms(), until = start + WATCH_MS, first = 0, seen = start;
    pthread_mutex_lock(&g_lock);
    g_c.state = C_WATCHING;
    g_c.until = until;
    pthread_mutex_unlock(&g_lock);
    memset(list, 0, sizeof(list));
    while (!g_cancel && now_ms() < until && !(first && now_ms() - first >= SETTLE_MS)) {
        int k = find_browsers(found, MAX_PROC);
        for (int i = 0; i < k; i++)
            for (int j = 0; j < n; j++)
                if (found[i].pid == list[j].pid && found[i].started == list[j].started) found[i].at = list[j].at;
        if (k != n) log_line("catch: %d browser process(es)", k);
        memcpy(list, found, sizeof(list));
        n = k;
        if (n == 0) {
            /* Closed by the user, or never opened */
            if (now_ms() - seen >= NO_BROWSER_MS) break;
            sleep_ms(200);
            continue;
        }
        seen = now_ms();
        for (int i = 0; i < n && !g_cancel; i++) {
            read_slice(&list[i], page);
            if (g_nwait && try_links(page, insecure) && !first) first = now_ms();
        }
    }
    pthread_mutex_lock(&g_lock);
    int files = g_c.nfile;
    if (files == 1) only = g_c.file[0];
    pthread_mutex_unlock(&g_lock);
    /* A file like one from before is asked about, not taken: it may be the last page's (5 Dec) */
    int ok = !g_cancel && files == 1 && !only.earlier && take_file(&only, err, sizeof(err));
    pthread_mutex_lock(&g_lock);
    if (g_cancel) end_locked(C_CANCELLED, "");
    else if (ok) end_locked(C_ADDED, "");
    else if (files > 1 || (files == 1 && only.earlier)) end_locked(C_CHOOSE, "");
    else end_locked(C_FAILED, files ? "download" : n == 0 ? "closed" : "nothing");
    came = g_c.state == C_ADDED || g_c.state == C_CHOOSE;
    pthread_mutex_unlock(&g_lock);
    log_line("catch: %d link(s) asked for, %d file(s), %lld s", g_tries, files, (now_ms() - start) / 1000);
    if (came) come_back(port);
    g_busy = 0;
    return NULL;
}

static int start_locked(int download, int port, char *err, size_t errn)
{
    static char url[HTTP_URL_MAX];
    const char *path;
    char host[128];
    int insecure;
    if (g_busy) {
        snprintf(err, errn, "another page is already open");
        return 0;
    }
    if (!dl_get_url(download, url, sizeof(url), &insecure) || !split(url, host, sizeof(host), &path)) {
        snprintf(err, errn, "this download has no page to open");
        return 0;
    }
    if (g_has_thread) pthread_join(g_thread, NULL);
    g_has_thread = 0;
    pthread_mutex_lock(&g_lock);
    memset(&g_c, 0, sizeof(g_c));
    g_c.state = C_OPENING;
    g_c.download = download;
    g_c.port = port;
    g_c.insecure = insecure;
    snprintf(g_c.page, sizeof(g_c.page), "%s", url);
    snprintf(g_c.host, sizeof(g_c.host), "%s", host);
    pthread_mutex_unlock(&g_lock);
    g_cancel = 0;
    g_busy = 1;
    log_line("catch: opening a page of %s for download %d", host, download);
    g_has_thread = thread_start(&g_thread, watch, NULL, "catch");
    if (!g_has_thread) {
        g_busy = 0;
        pthread_mutex_lock(&g_lock);
        end_locked(C_FAILED, "open");
        pthread_mutex_unlock(&g_lock);
        snprintf(err, errn, "could not start");
    }
    return g_has_thread;
}

int catch_start(int download, int port, char *err, size_t errn)
{
    /* The page and a download that found out its link is a page may come together */
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&one);
    int ok = start_locked(download, port, err, errn);
    pthread_mutex_unlock(&one);
    return ok;
}

void catch_cancel(void)
{
    g_cancel = 1;
    pthread_mutex_lock(&g_lock);
    if (g_c.state == C_CHOOSE) end_locked(C_CANCELLED, "");
    pthread_mutex_unlock(&g_lock);
}

int catch_pick(int n, char *err, size_t errn)
{
    static file_t f;
    pthread_mutex_lock(&g_lock);
    int ok = g_c.state == C_CHOOSE && n >= 0 && n < g_c.nfile;
    if (ok) f = g_c.file[n];
    pthread_mutex_unlock(&g_lock);
    if (!ok) {
        snprintf(err, errn, "this choice is no longer there");
        return 0;
    }
    if (!take_file(&f, err, errn)) return 0;
    pthread_mutex_lock(&g_lock);
    end_locked(C_ADDED, "");
    pthread_mutex_unlock(&g_lock);
    return 1;
}

int catch_is_active(void)
{
    return g_busy;
}

void catch_stop(void)
{
    g_cancel = 1;
    if (g_has_thread) pthread_join(g_thread, NULL);
    g_has_thread = 0;
}

/* The links themselves stay here: they often carry a token */
void catch_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    int old = !g_busy && g_c.state != C_CHOOSE && now_ms() - g_c.ended > 20000;
    if (g_c.state == C_IDLE || old) {
        jb_printf(b, "\"catch\":null");
    } else {
        long long left = g_c.state == C_WATCHING ? (g_c.until - now_ms()) / 1000 : 0;
        jb_printf(b, "\"catch\":{\"state\":\"%s\",\"download\":%d,\"left\":%lld,\"error\":\"%s\",\"host\":", k_state[g_c.state], g_c.download,
                  left > 0 ? left : 0, g_c.error);
        jb_str(b, g_c.host);
        jb_printf(b, ",\"files\":[");
        for (int i = 0; g_c.state == C_CHOOSE && i < g_c.nfile; i++) {
            jb_printf(b, "%s{\"size\":%lld,\"name\":", i ? "," : "", g_c.file[i].size);
            jb_str(b, g_c.file[i].name);
            jb_printf(b, ",\"host\":");
            jb_str(b, g_c.file[i].host);
            jb_printf(b, ",\"earlier\":%s}", g_c.file[i].earlier ? "true" : "false");
        }
        jb_printf(b, "]}");
    }
    pthread_mutex_unlock(&g_lock);
}
