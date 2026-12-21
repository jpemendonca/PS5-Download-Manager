#include "saved.h"
#include "fs.h"
#include "http.h"
#include "log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define FILE_MAX  (4 * 1024 * 1024)

typedef struct {
    int id;
    char *url, *note;
    long long added, downloaded;
} saved_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static saved_t g_list[SAVED_MAX];  /* oldest first */
static int g_n, g_next = 1;
static char g_file[FS_PATH_MAX + 32];

static void free_record(saved_t *s)
{
    free(s->url);
    free(s->note);
    memset(s, 0, sizeof(*s));
}

/* live: newest first, as the page shows it */
static void write_records(jb_t *b, int live)
{
    jb_printf(b, "{\"next_id\":%d,\"saved\":[", g_next);
    for (int i = 0; i < g_n; i++) {
        const saved_t *s = &g_list[live ? g_n - 1 - i : i];
        jb_printf(b, "%s{\"id\":%d,\"url\":", i ? "," : "", s->id);
        jb_str(b, s->url);
        jb_printf(b, ",\"note\":");
        jb_str(b, s->note);
        jb_printf(b, ",\"added\":%lld,\"downloaded\":%lld}", s->added, s->downloaded);
    }
    jb_printf(b, "]}\n");
}

static void save_locked(void)
{
    char tmp[FS_PATH_MAX + 40];
    jb_t b;
    jb_init(&b);
    write_records(&b, 0);
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_file);
    FILE *f = b.failed ? NULL : fopen(tmp, "wb");
    int ok = f && fwrite(b.buf, 1, b.len, f) == b.len;
    if (f && fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, g_file) != 0) log_line("saved: not written");
    jb_free(&b);
}

static int is_link(const char *url)
{
    return !strncasecmp(url, "http://", 7) || !strncasecmp(url, "https://", 8) || !strncasecmp(url, "magnet:", 7);
}

/* A copy of url without the spaces around it, or NULL with err set */
static char *clean_url(const char *url, char *err, size_t errn)
{
    while (*url == ' ' || *url == '\t' || *url == '\r' || *url == '\n') url++;
    size_t n = strlen(url);
    while (n && (url[n - 1] == ' ' || url[n - 1] == '\t' || url[n - 1] == '\r' || url[n - 1] == '\n')) n--;
    if (!n || n >= HTTP_URL_MAX) {
        snprintf(err, errn, n ? "the link is too long" : "the link is empty");
        return NULL;
    }
    char *out = malloc(n + 1);
    if (!out) {
        snprintf(err, errn, "out of memory");
        return NULL;
    }
    memcpy(out, url, n);
    out[n] = 0;
    if (!is_link(out)) {
        snprintf(err, errn, "only http, https and magnet links can be saved");
        free(out);
        return NULL;
    }
    return out;
}

static char *clean_note(const char *note, char *err, size_t errn)
{
    if (!note) note = "";
    if (strlen(note) > SAVED_NOTE_MAX) {
        snprintf(err, errn, "the description is too long");
        return NULL;
    }
    char *out = strdup(note);
    if (!out) snprintf(err, errn, "out of memory");
    return out;
}

/* What the log may say about a link: host and path, never the query or a magnet's hash */
static void for_log(const char *url, char *out, size_t n)
{
    if (!strncasecmp(url, "magnet:", 7)) snprintf(out, n, "a magnet link");
    else http_url_for_log(url, out, n);
}

void saved_init(const char *state_dir)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n; i++) free_record(&g_list[i]);
    g_n = 0;
    g_next = 1;
    snprintf(g_file, sizeof(g_file), "%s/saved.json", state_dir);
    FILE *f = fopen(g_file, "rb");
    char *s = f ? calloc(1, FILE_MAX) : NULL;
    char *url = malloc(HTTP_URL_MAX), *note = malloc(SAVED_NOTE_MAX + 1);
    if (s && url && note && fread(s, 1, FILE_MAX - 1, f) > 0) {
        const char *p = json_get(s, "saved"), *item;
        g_next = (int)json_num(s, "next_id", 1);
        while (p && g_n < SAVED_MAX && (p = json_next(p, &item)) != NULL) {
            if (!json_str(item, "url", url, HTTP_URL_MAX) || !is_link(url)) continue;
            if (!json_str(item, "note", note, SAVED_NOTE_MAX + 1)) note[0] = 0;
            saved_t *r = &g_list[g_n];
            r->url = strdup(url);
            r->note = strdup(note);
            if (!r->url || !r->note) {
                free_record(r);
                break;
            }
            r->id = (int)json_num(item, "id", 0);
            r->added = json_num(item, "added", 0);
            r->downloaded = json_num(item, "downloaded", 0);
            if (r->id >= g_next) g_next = r->id + 1;
            g_n++;
        }
    }
    free(url);
    free(note);
    free(s);
    if (f) fclose(f);
    log_line("saved: %d link(s)", g_n);
    pthread_mutex_unlock(&g_lock);
}

int saved_add(const char *url, const char *note, char *err, size_t errn)
{
    char *u = clean_url(url, err, errn), *t = u ? clean_note(note, err, errn) : NULL;
    if (!u || !t) {
        free(u);
        free(t);
        return 0;
    }
    int id = 0;
    pthread_mutex_lock(&g_lock);
    if (g_n == SAVED_MAX) {
        snprintf(err, errn, "the list is full (%d links)", SAVED_MAX);
        free(u);
        free(t);
    } else {
        saved_t *r = &g_list[g_n++];
        r->id = id = g_next++;
        r->url = u;
        r->note = t;
        r->added = (long long)time(NULL);
        r->downloaded = 0;
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    if (id) {
        char where[300];
        for_log(url, where, sizeof(where));
        log_line("saved: link %d saved, %s", id, where);
    }
    return id;
}

int saved_edit(int id, const char *url, const char *note, char *err, size_t errn)
{
    char *u = clean_url(url, err, errn), *t = u ? clean_note(note, err, errn) : NULL;
    if (!u || !t) {
        free(u);
        free(t);
        return 0;
    }
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n && !found; i++) {
        saved_t *r = &g_list[i];
        if (r->id != id) continue;
        found = 1;
        free(r->url);
        free(r->note);
        r->url = u;
        r->note = t;
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    if (!found) {
        snprintf(err, errn, "no such link");
        free(u);
        free(t);
    } else {
        log_line("saved: link %d changed", id);
    }
    return found;
}

int saved_mark_downloaded(int id)
{
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n && !found; i++) {
        if (g_list[i].id != id) continue;
        found = 1;
        g_list[i].downloaded = (long long)time(NULL);
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    if (found) log_line("saved: link %d sent to the downloads", id);
    return found;
}

int saved_remove(int id)
{
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n && !found; i++) {
        if (g_list[i].id != id) continue;
        free_record(&g_list[i]);
        g_n--;
        memmove(&g_list[i], &g_list[i + 1], sizeof(g_list[0]) * (size_t)(g_n - i));
        memset(&g_list[g_n], 0, sizeof(g_list[0]));
        found = 1;
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    if (found) log_line("saved: link %d removed", id);
    return found;
}

char *saved_link(int i)
{
    pthread_mutex_lock(&g_lock);
    char *url = i >= 0 && i < g_n ? strdup(g_list[i].url) : NULL;
    pthread_mutex_unlock(&g_lock);
    return url;
}

void saved_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    write_records(b, 1);
    pthread_mutex_unlock(&g_lock);
}
