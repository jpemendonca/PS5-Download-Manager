#include "settings.h"
#include "fs.h"
#include "log.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define FAV_MAX 16
#define SUPPORT_DOWNLOADS 2               /* finished downloads before the page asks for support */
#define SUPPORT_CLOSED_S  (7 * 86400LL)   /* closed: asked again a week later (maintainer, 18 Dec) */
#define SUPPORT_OPENED_S  (30 * 86400LL)  /* opened the ways to support: a month later */

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_file[FS_PATH_MAX];
static char g_fav[FAV_MAX][FS_PATH_MAX];
static int g_nfav;
static long long g_limit;
static char g_key[SETTINGS_KEY_MAX];  /* the TorBox key: saved, never sent to the page */
static long long g_support_after;     /* seconds: the support balloon waits until then */

/* secret: the file, with the key; otherwise /api/state, which only says whether there is one */
static void body_locked(jb_t *b, int secret)
{
    jb_printf(b, "{\"limit\":%lld,\"favorites\":[", g_limit);
    for (int i = 0; i < g_nfav; i++) {
        if (i) jb_printf(b, ",");
        jb_str(b, g_fav[i]);
    }
    jb_printf(b, "]");
    if (secret && g_key[0]) {
        jb_printf(b, ",\"torbox_key\":");
        jb_str(b, g_key);
    }
    if (secret) {
        jb_printf(b, ",\"support_after\":%lld", g_support_after);
    } else {
        jb_printf(b, ",\"torbox\":%s", g_key[0] ? "true" : "false");
    }
    jb_printf(b, "}");
}

static void save_locked(void)
{
    jb_t b;
    char tmp[FS_PATH_MAX + 8];
    jb_init(&b);
    body_locked(&b, 1);
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_file);
    FILE *f = b.failed ? NULL : fopen(tmp, "wb");
    int ok = f && fwrite(b.buf, 1, b.len, f) == b.len;
    if (f && fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, g_file) != 0) log_line("settings: not saved (%s)", strerror(errno));
    jb_free(&b);
}

static void drop_locked(int i)
{
    g_nfav--;
    if (i < g_nfav) memmove(g_fav[i], g_fav[i + 1], (size_t)(g_nfav - i) * sizeof(g_fav[0]));
}

void settings_init(const char *state_dir)
{
    static char buf[FAV_MAX * FS_PATH_MAX + 256];
    const char *p, *item;
    pthread_mutex_lock(&g_lock);
    snprintf(g_file, sizeof(g_file), "%s/settings.json", state_dir);
    g_nfav = 0;
    g_limit = 0;
    g_key[0] = 0;
    g_support_after = 0;
    FILE *f = fopen(g_file, "rb");
    if (f) {
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = 0;
        fclose(f);
        g_limit = json_num(buf, "limit", 0);
        if (g_limit < 0) g_limit = 0;
        json_str(buf, "torbox_key", g_key, sizeof(g_key));
        g_support_after = json_num(buf, "support_after", 0);
        for (p = json_get(buf, "favorites"); p && g_nfav < FAV_MAX && (p = json_next(p, &item)) != NULL;)
            if (json_str_at(item, g_fav[g_nfav], FS_PATH_MAX)) g_nfav++;
    }
    pthread_mutex_unlock(&g_lock);
    log_line("settings: limit %lld bytes/s, %d favourite folder(s), TorBox key %s", g_limit, g_nfav, g_key[0] ? "saved" : "none");
}

long long settings_limit(void)
{
    return __atomic_load_n(&g_limit, __ATOMIC_RELAXED);
}

void settings_set_limit(long long bytes)
{
    pthread_mutex_lock(&g_lock);
    __atomic_store_n(&g_limit, bytes > 0 ? bytes : 0, __ATOMIC_RELAXED);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    log_line("settings: limit %lld bytes/s", g_limit);
}

int settings_favorite(const char *path, int on, char *err, size_t errn)
{
    char dir[FS_PATH_MAX];
    struct stat st;
    if (!on) {
        /* A drive taken out must not keep its favourites there for ever: no path check here */
        snprintf(dir, sizeof(dir), "%s", path);
    } else if (!fs_resolve(path, dir, sizeof(dir)) || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, errn, "the folder is outside the allowed drives");
        return 0;
    }
    int at = -1, ok = 1;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nfav; i++)
        if (!strcmp(g_fav[i], dir)) at = i;
    if (on && at < 0 && g_nfav == FAV_MAX) {
        snprintf(err, errn, "there are already %d favourites", FAV_MAX);
        ok = 0;
    } else if (on && at < 0) {
        snprintf(g_fav[g_nfav++], FS_PATH_MAX, "%s", dir);
        save_locked();
    } else if (!on && at >= 0) {
        drop_locked(at);
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

void settings_path_changed(const char *from, const char *to)
{
    size_t n = strlen(from);
    int changed = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = g_nfav - 1; i >= 0; i--) {
        char now[FS_PATH_MAX * 2];
        if (strncmp(g_fav[i], from, n) || (g_fav[i][n] != 0 && g_fav[i][n] != '/')) continue;
        changed = 1;
        if (to) snprintf(now, sizeof(now), "%s%s", to, g_fav[i] + n);
        if (!to || strlen(now) >= FS_PATH_MAX) drop_locked(i);
        else memcpy(g_fav[i], now, strlen(now) + 1);
    }
    if (changed) save_locked();
    pthread_mutex_unlock(&g_lock);
}

int settings_torbox_key(char *out, size_t n)
{
    pthread_mutex_lock(&g_lock);
    snprintf(out, n, "%s", g_key);
    pthread_mutex_unlock(&g_lock);
    return out[0] != 0;
}

void settings_set_torbox_key(const char *key)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_key, sizeof(g_key), "%s", key);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    log_line("settings: TorBox key %s", key[0] ? "saved" : "removed");
}

int settings_support_due(int downloads, long long now)
{
    pthread_mutex_lock(&g_lock);
    int due = downloads >= SUPPORT_DOWNLOADS && now >= g_support_after;
    pthread_mutex_unlock(&g_lock);
    return due;
}

void settings_support_answered(int supported, long long now)
{
    pthread_mutex_lock(&g_lock);
    g_support_after = now + (supported ? SUPPORT_OPENED_S : SUPPORT_CLOSED_S);
    save_locked();
    pthread_mutex_unlock(&g_lock);
    log_line("settings: support balloon %s, back in %d days", supported ? "opened" : "closed", supported ? 30 : 7);
}

void settings_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    jb_printf(b, "\"settings\":");
    body_locked(b, 0);
    pthread_mutex_unlock(&g_lock);
}
