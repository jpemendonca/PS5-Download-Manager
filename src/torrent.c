#include "torrent.h"

#include "fs.h"
#include "json.h"
#include "log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAGNET_MAX 4096
#ifdef __PROSPERO__
#define STATE_MAX  (256 * 1024)
#endif

typedef struct {
    int used, id, magnet, paused;
    char source[MAGNET_MAX];
    char dir[FS_PATH_MAX];
} saved_t;

static saved_t g_saved[TORRENT_MAX_JOBS];
static int g_next_id = 1;
static char g_state_dir[FS_PATH_MAX];
static char g_manifest[FS_PATH_MAX + 32];
static char g_torrent_dir[FS_PATH_MAX + 32];

#ifdef __PROSPERO__
extern int torrent_backend_init(void);
extern void torrent_backend_stop(void);
extern int torrent_backend_add_magnet(int id, const char *magnet, const char *dir, char *err, size_t errn);
extern int torrent_backend_add_file(int id, const void *data, size_t len, const char *dir, char *err, size_t errn);
extern int torrent_backend_pause(int id);
extern int torrent_backend_resume(int id);
extern int torrent_backend_remove(int id);
extern int torrent_backend_count(void);
extern int torrent_backend_get(int index, torrent_view_t *out);
#endif

#ifdef __PROSPERO__
static int path_in_or_around(const char *path, const char *dir)
{
    size_t pn = strlen(path), dn = strlen(dir);
    if (!strcmp(path, dir)) return 1;
    if (pn < dn && !strncmp(path, dir, pn) && dir[pn] == '/') return 1;
    return dn < pn && !strncmp(path, dir, dn) && path[dn] == '/';
}
#endif

static int resolve_dir(const char *dir, char *out, size_t n, char *err, size_t errn)
{
    struct stat st;
    if (!dir || !fs_resolve(dir, out, n) || stat(out, &st) != 0 || !S_ISDIR(st.st_mode)) {
        snprintf(err, errn, "choose a folder inside the available drives");
        return 0;
    }
    return 1;
}

static saved_t *slot_for_id(int id)
{
    for (int i = 0; i < TORRENT_MAX_JOBS; i++)
        if (g_saved[i].used && g_saved[i].id == id) return &g_saved[i];
    return NULL;
}

static saved_t *free_slot(void)
{
    for (int i = 0; i < TORRENT_MAX_JOBS; i++)
        if (!g_saved[i].used) return &g_saved[i];
    return NULL;
}

static int magnet_valid(const char *magnet)
{
    size_t n = magnet ? strlen(magnet) : 0;
    if (n < 20 || n >= MAGNET_MAX || strncasecmp(magnet, "magnet:?", 8)) return 0;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)magnet[i] <= ' ' || (unsigned char)magnet[i] == 127) return 0;
    return 1;
}

#ifdef __PROSPERO__
static void torrent_file_path(int id, char *out, size_t n)
{
    snprintf(out, n, "%s/%d.torrent", g_torrent_dir, id);
}

static int write_file(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    int ok = fwrite(data, 1, len, f) == len && fflush(f) == 0;
    if (fclose(f) != 0) ok = 0;
    return ok;
}

static int read_file(const char *path, unsigned char **out, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long size = ftell(f);
    if (size <= 0 || size > TORRENT_FILE_MAX || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 0; }
    unsigned char *data = malloc((size_t)size);
    if (!data) { fclose(f); return 0; }
    int ok = fread(data, 1, (size_t)size, f) == (size_t)size;
    fclose(f);
    if (!ok) { free(data); return 0; }
    *out = data;
    *len = (size_t)size;
    return 1;
}

static int save_locked(void)
{
    char tmp[FS_PATH_MAX + 48];
    jb_t b;
    jb_init(&b);
    jb_printf(&b, "{\"next\":%d,\"torrents\":[", g_next_id);
    int first = 1;
    for (int i = 0; i < TORRENT_MAX_JOBS; i++) {
        saved_t *s = &g_saved[i];
        if (!s->used) continue;
        jb_printf(&b, "%s{\"id\":%d,\"magnet\":%s,\"paused\":%s,\"source\":", first ? "" : ",", s->id,
                  s->magnet ? "true" : "false", s->paused ? "true" : "false");
        jb_str(&b, s->magnet ? s->source : "");
        jb_printf(&b, ",\"dir\":");
        jb_str(&b, s->dir);
        jb_printf(&b, "}");
        first = 0;
    }
    jb_printf(&b, "]}");
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_manifest);
    int ok = !b.failed && write_file(tmp, b.buf, b.len) && rename(tmp, g_manifest) == 0;
    if (!ok) {
        unlink(tmp);
        log_line("torrent: queue was not saved (%s)", strerror(errno));
    }
    jb_free(&b);
    return ok;
}

static void restore_jobs(void)
{
    FILE *f = fopen(g_manifest, "rb");
    if (!f) return;
    char *text = malloc(STATE_MAX + 1);
    if (!text) { fclose(f); return; }
    size_t n = fread(text, 1, STATE_MAX, f);
    fclose(f);
    text[n] = 0;
    g_next_id = (int)json_num(text, "next", 1);
    const char *items = json_get(text, "torrents"), *item;
    while (items && *items == '[' && (items = json_next(items, &item)) != NULL) {
        int id = (int)json_num(item, "id", 0), is_magnet = json_bool(item, "magnet", 0), paused = json_bool(item, "paused", 0);
        char dir[FS_PATH_MAX] = "", source[MAGNET_MAX] = "", err[192] = "", resolved[FS_PATH_MAX];
        if (id <= 0 || !json_str(item, "dir", dir, sizeof(dir)) || !resolve_dir(dir, resolved, sizeof(resolved), err, sizeof(err))) continue;
        int ok = 0;
        if (is_magnet) {
            if (json_str(item, "source", source, sizeof(source)) && magnet_valid(source))
                ok = torrent_backend_add_magnet(id, source, resolved, err, sizeof(err));
        } else {
            char path[FS_PATH_MAX + 32];
            unsigned char *data = NULL;
            size_t len = 0;
            torrent_file_path(id, path, sizeof(path));
            if (read_file(path, &data, &len)) {
                ok = torrent_backend_add_file(id, data, len, resolved, err, sizeof(err));
                free(data);
            }
        }
        if (!ok) {
            log_line("torrent %d: not restored (%s)", id, err[0] ? err : "source file is missing");
            continue;
        }
        saved_t *s = free_slot();
        if (!s) { torrent_backend_remove(id); break; }
        memset(s, 0, sizeof(*s));
        s->used = 1; s->id = id; s->magnet = is_magnet; s->paused = paused;
        snprintf(s->dir, sizeof(s->dir), "%s", resolved);
        if (is_magnet) snprintf(s->source, sizeof(s->source), "%s", source);
        if (paused) torrent_backend_pause(id);
        if (id >= g_next_id) g_next_id = id + 1;
        log_line("torrent %d: restored", id);
    }
    free(text);
}
#endif

int torrent_init(const char *state_dir)
{
    memset(g_saved, 0, sizeof(g_saved));
    g_next_id = 1;
    snprintf(g_state_dir, sizeof(g_state_dir), "%s", state_dir ? state_dir : "");
    snprintf(g_manifest, sizeof(g_manifest), "%s/torrents.json", g_state_dir);
    snprintf(g_torrent_dir, sizeof(g_torrent_dir), "%s/torrents", g_state_dir);
#ifdef __PROSPERO__
    mkdir(g_torrent_dir, 0777);
    if (!torrent_backend_init()) return 0;
    restore_jobs();
#endif
    log_line("torrent: local BitTorrent manager started");
    return 1;
}

void torrent_stop(void)
{
#ifdef __PROSPERO__
    save_locked();
    torrent_backend_stop();
#endif
}

int torrent_add_magnet(const char *magnet, const char *dir, char *err, size_t errn)
{
    char resolved[FS_PATH_MAX];
    if (!magnet_valid(magnet)) { snprintf(err, errn, "enter a complete magnet link"); return 0; }
    if (!resolve_dir(dir, resolved, sizeof(resolved), err, errn)) return 0;
    saved_t *s = free_slot();
    if (!s) { snprintf(err, errn, "the torrent queue is full"); return 0; }
#ifdef __PROSPERO__
    int id = g_next_id;
    if (!torrent_backend_add_magnet(id, magnet, resolved, err, errn)) return 0;
    memset(s, 0, sizeof(*s));
    s->used = 1; s->id = id; s->magnet = 1;
    snprintf(s->source, sizeof(s->source), "%s", magnet);
    snprintf(s->dir, sizeof(s->dir), "%s", resolved);
    g_next_id++;
    if (!save_locked()) { torrent_backend_remove(id); memset(s, 0, sizeof(*s)); return 0; }
    log_line("torrent %d: magnet added to %s", id, resolved);
    return id;
#else
    (void)s;
    snprintf(err, errn, "direct torrents require the PS5 payload build");
    return 0;
#endif
}

int torrent_add_file(const void *data, size_t len, const char *dir, char *err, size_t errn)
{
    char resolved[FS_PATH_MAX], path[FS_PATH_MAX + 32];
    if (!data || !len || len > TORRENT_FILE_MAX) { snprintf(err, errn, "the .torrent file is empty or too large"); return 0; }
    if (!resolve_dir(dir, resolved, sizeof(resolved), err, errn)) return 0;
    saved_t *s = free_slot();
    if (!s) { snprintf(err, errn, "the torrent queue is full"); return 0; }
#ifdef __PROSPERO__
    int id = g_next_id;
    torrent_file_path(id, path, sizeof(path));
    if (!write_file(path, data, len)) { snprintf(err, errn, "the .torrent file could not be saved"); return 0; }
    if (!torrent_backend_add_file(id, data, len, resolved, err, errn)) { unlink(path); return 0; }
    memset(s, 0, sizeof(*s));
    s->used = 1; s->id = id;
    snprintf(s->dir, sizeof(s->dir), "%s", resolved);
    g_next_id++;
    if (!save_locked()) { torrent_backend_remove(id); unlink(path); memset(s, 0, sizeof(*s)); return 0; }
    log_line("torrent %d: .torrent file added to %s", id, resolved);
    return id;
#else
    (void)s; (void)path;
    snprintf(err, errn, "direct torrents require the PS5 payload build");
    return 0;
#endif
}

int torrent_pause(int id)
{
    saved_t *s = slot_for_id(id);
#ifdef __PROSPERO__
    if (!s || !torrent_backend_pause(id)) return 0;
    s->paused = 1;
    save_locked();
    return 1;
#else
    (void)s; (void)id; return 0;
#endif
}

int torrent_resume(int id)
{
    saved_t *s = slot_for_id(id);
#ifdef __PROSPERO__
    if (!s || !torrent_backend_resume(id)) return 0;
    s->paused = 0;
    save_locked();
    return 1;
#else
    (void)s; (void)id; return 0;
#endif
}

int torrent_remove(int id)
{
    saved_t *s = slot_for_id(id);
#ifdef __PROSPERO__
    if (!s || !torrent_backend_remove(id)) return 0;
    if (!s->magnet) { char path[FS_PATH_MAX + 32]; torrent_file_path(id, path, sizeof(path)); unlink(path); }
    memset(s, 0, sizeof(*s));
    save_locked();
    log_line("torrent %d: removed from queue; downloaded files kept", id);
    return 1;
#else
    (void)s; (void)id; return 0;
#endif
}

void torrent_state_json(jb_t *b)
{
    jb_printf(b, "\"torrents\":[");
#ifdef __PROSPERO__
    int first = 1;
    for (int i = 0; i < torrent_backend_count(); i++) {
        torrent_view_t v;
        if (!torrent_backend_get(i, &v)) continue;
        jb_printf(b, "%s{\"id\":%d,\"name\":", first ? "" : ",", v.id);
        jb_str(b, v.name);
        jb_printf(b, ",\"dir\":"); jb_str(b, v.dir);
        jb_printf(b, ",\"state\":"); jb_str(b, v.state);
        jb_printf(b, ",\"size\":%lld,\"done\":%lld,\"speed\":%lld,\"peers\":%d,\"error\":",
                  v.size, v.done, v.speed, v.peers);
        jb_str(b, v.error);
        jb_printf(b, "}");
        first = 0;
    }
#endif
    jb_printf(b, "]");
}

int torrent_is_active(void)
{
#ifdef __PROSPERO__
    for (int i = 0; i < torrent_backend_count(); i++) {
        torrent_view_t v;
        if (torrent_backend_get(i, &v) && (!strcmp(v.state, "downloading") || !strcmp(v.state, "metadata") || !strcmp(v.state, "checking"))) return 1;
    }
#endif
    return 0;
}

int torrent_busy_path(const char *path)
{
#ifdef __PROSPERO__
    if (!path) return 0;
    for (int i = 0; i < torrent_backend_count(); i++) {
        torrent_view_t v;
        if (torrent_backend_get(i, &v) && (!strcmp(v.state, "downloading") || !strcmp(v.state, "metadata") || !strcmp(v.state, "checking")) &&
            path_in_or_around(path, v.dir)) return 1;
    }
#else
    (void)path;
#endif
    return 0;
}
