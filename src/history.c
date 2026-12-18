#include "history.h"
#include "fs.h"
#include "log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define MAX_HIST  100
#define PATH_LEN  (FS_PATH_MAX + 300)
#define FILE_MAX  (1024 * 1024)

enum { H_DONE, H_DELETED, H_CANCELLED };
static const char *const k_state[] = { "done", "deleted", "cancelled" };

typedef struct {
    int id, state;
    char name[256];
    char path[PATH_LEN];
    long long size, time;
} hist_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static hist_t g_hist[MAX_HIST];  /* oldest first */
static int g_n;
static char g_file[FS_PATH_MAX + 32];

static int inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    return strncmp(path, dir, n) == 0 && (path[n] == 0 || path[n] == '/');
}

/* live: newest first, with files that are no longer there as "missing" */
static void write_records(jb_t *b, int live)
{
    jb_printf(b, "{\"history\":[");
    for (int i = 0; i < g_n; i++) {
        const hist_t *h = &g_hist[live ? g_n - 1 - i : i];
        struct stat st;
        const char *state = k_state[h->state];
        if (live && h->state == H_DONE && stat(h->path, &st) != 0) state = "missing";
        jb_printf(b, "%s{\"id\":%d,\"name\":", i ? "," : "", h->id);
        jb_str(b, h->name);
        jb_printf(b, ",\"path\":");
        jb_str(b, h->path);
        jb_printf(b, ",\"size\":%lld,\"time\":%lld,\"state\":\"%s\"}", h->size, h->time, state);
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
    if (!ok || rename(tmp, g_file) != 0) log_line("history: not saved");
    jb_free(&b);
}

void history_init(const char *state_dir)
{
    pthread_mutex_lock(&g_lock);
    g_n = 0;
    snprintf(g_file, sizeof(g_file), "%s/history.json", state_dir);
    FILE *f = fopen(g_file, "rb");
    char *s = f ? calloc(1, FILE_MAX) : NULL;
    if (s && fread(s, 1, FILE_MAX - 1, f) > 0) {
        const char *p = json_get(s, "history"), *item;
        char st[16];
        while (p && g_n < MAX_HIST && (p = json_next(p, &item)) != NULL) {
            hist_t *h = &g_hist[g_n++];
            memset(h, 0, sizeof(*h));
            h->id = (int)json_num(item, "id", 0);
            json_str(item, "name", h->name, sizeof(h->name));
            json_str(item, "path", h->path, sizeof(h->path));
            h->size = json_num(item, "size", -1);
            h->time = json_num(item, "time", 0);
            json_str(item, "state", st, sizeof(st));
            for (int k = 0; k < 3; k++)
                if (!strcmp(st, k_state[k])) h->state = k;
        }
    }
    free(s);
    if (f) fclose(f);
    log_line("history: %d record(s)", g_n);
    pthread_mutex_unlock(&g_lock);
}

void history_add(int id, const char *name, const char *path, long long size, int done)
{
    int known = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n; i++)
        if (g_hist[i].id == id) known = 1;
    if (!known) {
        /* A new file where an old one was: the old one is gone */
        for (int i = 0; done && i < g_n; i++)
            if (g_hist[i].state == H_DONE && !strcmp(g_hist[i].path, path)) g_hist[i].state = H_DELETED;
        if (g_n == MAX_HIST) {
            g_n--;
            memmove(g_hist, g_hist + 1, sizeof(g_hist[0]) * (size_t)g_n);
        }
        hist_t *h = &g_hist[g_n++];
        memset(h, 0, sizeof(*h));
        h->id = id;
        h->state = done ? H_DONE : H_CANCELLED;
        snprintf(h->name, sizeof(h->name), "%s", name);
        snprintf(h->path, sizeof(h->path), "%s", path);
        h->size = size;
        h->time = (long long)time(NULL);
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

void history_path_changed(const char *from, const char *to)
{
    int changed = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n; i++) {
        hist_t *h = &g_hist[i];
        char moved[PATH_LEN * 2];
        if (h->state != H_DONE || !inside(h->path, from)) continue;
        changed = 1;
        if (!to) {
            h->state = H_DELETED;
            continue;
        }
        snprintf(moved, sizeof(moved), "%s%s", to, h->path + strlen(from));
        if (strlen(moved) >= sizeof(h->path)) continue;
        memcpy(h->path, moved, strlen(moved) + 1);
        snprintf(h->name, sizeof(h->name), "%s", strrchr(h->path, '/') + 1);
    }
    if (changed) save_locked();
    pthread_mutex_unlock(&g_lock);
}

int history_remove(int id)
{
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n && !found; i++) {
        if (g_hist[i].id != id) continue;
        g_n--;
        memmove(&g_hist[i], &g_hist[i + 1], sizeof(g_hist[0]) * (size_t)(g_n - i));
        found = 1;
    }
    if (found) save_locked();
    pthread_mutex_unlock(&g_lock);
    return found;
}

int history_has_file(const char *name, long long size)
{
    int found = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n && !found; i++)
        found = g_hist[i].size == size && !strcmp(g_hist[i].name, name);
    pthread_mutex_unlock(&g_lock);
    return found;
}

int history_done_count(void)
{
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n; i++) n += g_hist[i].state != H_CANCELLED;
    pthread_mutex_unlock(&g_lock);
    return n;
}

void history_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    write_records(b, 1);
    pthread_mutex_unlock(&g_lock);
}
