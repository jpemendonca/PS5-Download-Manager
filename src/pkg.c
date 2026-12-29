#include "pkg.h"
#include "fs.h"
#include "log.h"
#include "ui_text.h"
#include "util.h"

#include <dirent.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>

#ifdef __PROSPERO__
#include <dlfcn.h>
#include <ps5/kernel.h>
#endif

#define MAX_JOBS       60
#define MAX_FOUND      200
#define SCAN_DEPTH     4
#define SCAN_ENTRIES   30000
#define JOBS_MAX_BYTES (512 * 1024)
#define PARAM_MAX      (256 * 1024)
#define ICON_MAX       (4 * 1024 * 1024)
#define GAMES_MAX      500       /* game folders said in one folder */
#define POLL_MS        3000
#define SILENT_POLLS   20        /* this many without an answer, and how it went is not known */
#define PLAYABLE_MS    30000     /* "playable" with everything copied for this long is the end */
#define ROOM_MARGIN    (512LL * 1024 * 1024)  /* left free on the console after an installation */

#define ERR_SPACE      0x80b21104u
#define ERR_SPACE_2    0x80a30002u
#define ERR_REFUSED    0x80b2116fu

enum { P_WAITING, P_INSTALLING, P_DONE, P_FAILED, P_UNKNOWN, P_COUNT };
static const char *const k_state[P_COUNT] = { "waiting", "installing", "done", "failed", "unknown" };

typedef struct {
    int id, state;
    char path[FS_PATH_MAX];
    char url[PKG_URL_MAX];       /* where the PS5 reads it while it arrives, "" for a package that is whole */
    pkg_info_t info;
    long long time, got, total;
    unsigned code;
    char error[192];
    int silent;                  /* polls in a row without an answer */
    long long playable;          /* since when, 0 for not yet */
} job_t;

typedef struct {
    char path[FS_PATH_MAX];
    pkg_info_t info;
} found_t;

typedef struct {
    char status[17];
    long long got, total;
    unsigned error;
} progress_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static job_t g_jobs[MAX_JOBS];   /* oldest first */
static int g_n;
static found_t g_found[MAX_FOUND];
static int g_nfound;
static volatile int g_scanning, g_scanned, g_running;
static char g_file[FS_PATH_MAX + 32], g_dir[FS_PATH_MAX];
static pthread_t g_thread, g_scan_thread;
static int g_has_scan;
static int (*g_skip)(const char *path);

/* ---------- what a package says about itself ---------- */

static uint32_t be32(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint32_t le32(const unsigned char *p)
{
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

/* A package's bytes: a file, or what is still arriving */
typedef struct {
    FILE *f;
    int (*bytes)(void *ctx, long long off, void *buf, size_t n);
    void *ctx;
    long long size;
} src_t;

static int read_at(const src_t *s, long long off, void *buf, size_t n)
{
    if (off < 0) return 0;
    if (s->bytes) return off + (long long)n <= s->size && s->bytes(s->ctx, off, buf, n);
    return fseeko(s->f, (off_t)off, SEEK_SET) == 0 && fread(buf, 1, n, s->f) == n;
}

/* Where the CNT header is: at the start (PS4), or where the PS5's wrapper says. -1 when it is not
 * found, -2 when the file is no package. */
static long long cnt_at(const src_t *f)
{
    unsigned char h[0x100], m[4];
    if (!read_at(f, 0, h, sizeof(h))) return -2;
    if (!memcmp(h, "\x7f" "CNT", 4)) return 0;
    size_t where = !memcmp(h, "\x7f" "FIH", 4) ? 0x58 : !memcmp(h, "\x7f" "LIH", 4) ? 0x30 : 0;
    if (!where) return -2;
    long long at = (long long)(((uint64_t)le32(h + where + 4) << 32) | le32(h + where));
    return at > 0 && read_at(f, at, m, 4) && !memcmp(m, "\x7f" "CNT", 4) ? at : -1;
}

/* A fixed field, without what pads it */
static void field(const unsigned char *p, size_t len, char *out, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < len && p[i] && o + 1 < n; i++) out[o++] = p[i] < 0x20 ? ' ' : (char)p[i];
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = 0;
}

/* param.sfo, the PS4's: a table of keys and one of values */
static void read_sfo(const unsigned char *s, size_t n, pkg_info_t *info, char *category, size_t catn)
{
    if (n < 20 || memcmp(s, "\0PSF", 4)) return;
    uint32_t keys = le32(s + 8), data = le32(s + 12), count = le32(s + 16);
    if (keys >= n || data >= n || count > 1024) return;
    for (uint32_t i = 0; i < count && 20 + (size_t)(i + 1) * 16 <= n; i++) {
        const unsigned char *e = s + 20 + (size_t)i * 16;
        size_t k = (size_t)keys + e[0] + ((size_t)e[1] << 8), v = (size_t)data + le32(e + 12), len = le32(e + 4);
        if (k >= n || v >= n || len > n - v || !memchr(s + k, 0, n - k)) continue;
        const char *key = (const char *)s + k;
        if (!strcmp(key, "TITLE")) field(s + v, len, info->name, sizeof(info->name));
        else if (!strcmp(key, "TITLE_ID")) field(s + v, len, info->title_id, sizeof(info->title_id));
        else if (!strcmp(key, "CATEGORY")) field(s + v, len, category, catn);
        else if (!strcmp(key, "APP_VER")) field(s + v, len, info->version, sizeof(info->version));
        else if (!strcmp(key, "VERSION") && !info->version[0]) field(s + v, len, info->version, sizeof(info->version));
    }
}

/* param.json, the PS5's: prefers localizedParameters.defaultLanguage, then en-US / en-GB, then the first titleName. */
static void read_param_json(const char *s, pkg_info_t *info)
{
    const char *p = strchr(s, '{');
    if (!p) return;
    const char *loc = json_get(p, "localizedParameters");
    if (loc && *loc == '{') {
        char def[32] = "";
        json_str(loc, "defaultLanguage", def, sizeof(def));
        const char *langs[] = { def, "en-US", "en-GB" };
        for (size_t i = 0; i < sizeof(langs) / sizeof(langs[0]) && !info->name[0]; i++) {
            if (!langs[i][0]) continue;
            const char *entry = json_get(loc, langs[i]);
            if (entry && *entry == '{') json_str(entry, "titleName", info->name, sizeof(info->name));
        }
    }
    if (!info->name[0]) {
        const char *name = strstr(s, "\"titleName\"");
        if (name && (name = strchr(name + 11, '"')) != NULL) json_str_at(name, info->name, sizeof(info->name));
    }
    json_str(p, "titleId", info->title_id, sizeof(info->title_id));
    json_str(p, "contentVersion", info->version, sizeof(info->version));
}

/* pkg_read of what is open, and where the package keeps its icon0.png (*icon_len 0 for nowhere) */
static int read_header(const src_t *f, pkg_info_t *info, long long *icon_at, long long *icon_len, char *err, size_t errn)
{
    unsigned char h[0x100];
    char category[8] = "";
    memset(info, 0, sizeof(*info));
    *icon_at = *icon_len = 0;
    snprintf(info->kind, sizeof(info->kind), "game");
    info->size = f->size;
    long long cnt = cnt_at(f);
    if (cnt == -2) {
        snprintf(err, errn, "this is not a PKG: the file is incomplete, or it is something else with that name");
        return 0;
    }
    /* A wrapper laid out in another way is still a package: the PS5 reads it by itself */
    if (cnt < 0 || !read_at(f, cnt, h, sizeof(h))) return 1;
    field(h + 0x40, 36, info->content_id, sizeof(info->content_id));
    uint32_t count = be32(h + 0x10), table = be32(h + 0x18);
    int delta = h[7] == 0x1e || (be32(h + 0x78) & 0x40100000u) != 0, base_meta = 0;
    char *names = NULL;
    size_t names_len = 0;
    /* First the names of the entries, when they have any, then the entries */
    for (int pass = 0; count <= 2048 && pass < 2; pass++) {
        for (uint32_t i = 0; i < count; i++) {
            unsigned char e[32];
            if (!read_at(f, cnt + table + (long long)i * 32, e, sizeof(e))) break;
            uint32_t id = be32(e), at = be32(e + 4), off = be32(e + 16), size = be32(e + 20);
            if (pass == 0) {
                if (id != 0x200 || size == 0 || size > 65536 || names) continue;
                names = calloc(1, (size_t)size + 1);
                if (names && read_at(f, cnt + off, names, size)) names_len = size;
                continue;
            }
            const char *nm = at < names_len ? names + at : "";
            if (id == 0x407 || id == 0x408 || !strcmp(nm, "target-deltainfo.dat") || !strcmp(nm, "origin-deltainfo.dat")) delta = 1;
            if ((id == 0x1200 || !strcmp(nm, "icon0.png")) && size > 8 && size <= ICON_MAX && !*icon_len) {
                *icon_at = cnt + off;
                *icon_len = size;
                info->icon = 1;
            }
            int sfo = id == 0x1000 || !strcmp(nm, "param.sfo"), js = id == 0x2000 || !strcmp(nm, "param.json");
            if ((!sfo && !js) || size == 0 || size > PARAM_MAX) continue;
            unsigned char *b = calloc(1, (size_t)size + 1);
            if (b && read_at(f, cnt + off, b, size)) {
                if (sfo) read_sfo(b, size, info, category, sizeof(category));
                if (js) {
                    read_param_json((const char *)b, info);
                    base_meta |= strstr((const char *)b, "applicationDrmType") || strstr((const char *)b, "applicationCategoryType");
                }
            }
            free(b);
        }
    }
    free(names);
    if (!info->title_id[0] && strlen(info->content_id) >= 16)
        snprintf(info->title_id, sizeof(info->title_id), "%.9s", info->content_id + 7);
    /* A PS4 package says what it is; a PS5 one is told by what is in it */
    if (!strncmp(category, "gp", 2) || (!category[0] && delta)) snprintf(info->kind, sizeof(info->kind), "update");
    else if (!strncmp(category, "ac", 2) || !strncmp(category, "al", 2) || (!category[0] && cnt > 0 && !base_meta && h[7] == 1))
        snprintf(info->kind, sizeof(info->kind), "dlc");
    return 1;
}

static int read_pkg(const char *path, pkg_info_t *info, long long *icon_at, long long *icon_len, char *err, size_t errn)
{
    struct stat st;
    FILE *f = fopen(path, "rb");
    if (!f || fstat(fileno(f), &st) != 0) {
        memset(info, 0, sizeof(*info));
        snprintf(err, errn, "the file cannot be read");
        if (f) fclose(f);
        return 0;
    }
    src_t s = { .f = f, .size = (long long)st.st_size };
    int ok = read_header(&s, info, icon_at, icon_len, err, errn);
    fclose(f);
    return ok;
}

int pkg_read(const char *path, pkg_info_t *info, char *err, size_t errn)
{
    long long at, len;
    return read_pkg(path, info, &at, &len, err, errn);
}

/* ---------- pictures and games on the drives ---------- */

static void info_json(jb_t *b, const char *path, const pkg_info_t *i);

/* PPSA01234, CUSA01234: four capitals and five digits */
static int title_id_ok(const char *id)
{
    for (int i = 0; i < 9; i++)
        if (i < 4 ? id[i] < 'A' || id[i] > 'Z' : id[i] < '0' || id[i] > '9') return 0;
    return id[9] == 0;
}

/* len bytes at `at` of a file, when they are a PNG. malloc'd, or NULL. */
static unsigned char *read_png(const char *path, long long at, long long len)
{
    if (len <= 8 || len > ICON_MAX) return NULL;
    FILE *f = fopen(path, "rb");
    unsigned char *b = f ? malloc((size_t)len) : NULL;
    int ok = b && read_at(&(src_t){ .f = f }, at, b, (size_t)len) && !memcmp(b, "\x89PNG\r\n\x1a\n", 8);
    if (f) fclose(f);
    if (!ok) {
        free(b);
        return NULL;
    }
    return b;
}

static unsigned char *read_png_file(const char *path, size_t *len)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return NULL;
    unsigned char *b = read_png(path, 0, (long long)st.st_size);
    if (b) *len = (size_t)st.st_size;
    return b;
}

/* Where the PS5 keeps the picture of an installed game or app. 0 when it has none. */
static int title_icon_path(const char *title_id, char *out, size_t n)
{
    static const char *const places[] = { "/user/appmeta/%s/icon0.png", "/user/appmeta/external/%s/icon0.png",
                                          "/system_data/priv/appmeta/%s/icon0.png", "/user/app/%s/sce_sys/icon0.png" };
    struct stat st;
    if (!title_id_ok(title_id)) return 0;
    for (size_t i = 0; i < sizeof(places) / sizeof(places[0]); i++) {
        snprintf(out, n, places[i], title_id);
        if (stat(out, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 8) return 1;
    }
    return 0;
}

static unsigned char *title_icon(const char *title_id, size_t *len)
{
    char path[96];
    return title_icon_path(title_id, path, sizeof(path)) ? read_png_file(path, len) : NULL;
}

/* What a game folder says about itself in sce_sys/param.json (PS5) or param.sfo (PS4). 0 when it is no game. */
static int read_game_dir(const char *dir, pkg_info_t *info)
{
    static const char *const names[] = { "param.json", "param.sfo" };
    char path[FS_PATH_MAX + 32], category[8];
    struct stat st;
    memset(info, 0, sizeof(*info));
    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/sce_sys/%s", dir, names[i]);
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > PARAM_MAX) continue;
        FILE *f = fopen(path, "rb");
        unsigned char *b = f ? calloc(1, (size_t)st.st_size + 1) : NULL;
        if (b && read_at(&(src_t){ .f = f }, 0, b, (size_t)st.st_size)) {
            if (i == 0) read_param_json((const char *)b, info);
            else read_sfo(b, (size_t)st.st_size, info, category, sizeof(category));
        }
        free(b);
        if (f) fclose(f);
        if (info->title_id[0]) break;
    }
    if (!info->title_id[0]) return 0;
    snprintf(path, sizeof(path), "%s/sce_sys/icon0.png", dir);
    info->icon = stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 8;
    return 1;
}

/* 1 when the game is installed on the PS5 (its own storage or an extended drive), with its version when it says */
static int installed_title(const char *title_id, char *version, size_t n)
{
    static const char *const bases[] = { "/user/app/", "/system_ex/app/", "/mnt/ext0/user/app/", "/mnt/ext1/user/app/" };
    char dir[64], path[96];
    struct stat st;
    version[0] = 0;
    if (!title_id_ok(title_id)) return 0;
    for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
        pkg_info_t info;
        snprintf(dir, sizeof(dir), "%s%s", bases[i], title_id);
        snprintf(path, sizeof(path), "%s/eboot.bin", dir);
        if (read_game_dir(dir, &info)) {
            snprintf(version, n, "%s", info.version);
            return 1;
        }
        if (stat(path, &st) == 0) return 1;
    }
    return 0;
}

unsigned char *pkg_icon(const char *path, size_t *len)
{
    char real[FS_PATH_MAX], icon[FS_PATH_MAX + 32], err[160];
    pkg_info_t info;
    long long at, n;
    struct stat st;
    *len = 0;
    if (!fs_resolve(path, real, sizeof(real)) || stat(real, &st) != 0) return NULL;
    unsigned char *b = NULL;
    if (S_ISDIR(st.st_mode)) {
        if (!read_game_dir(real, &info)) return NULL;
        snprintf(icon, sizeof(icon), "%s/sce_sys/icon0.png", real);
        b = read_png_file(icon, len);
    } else if (S_ISREG(st.st_mode) && read_pkg(real, &info, &at, &n, err, sizeof(err))) {
        b = read_png(real, at, n);
        if (b) *len = (size_t)n;
    } else {
        return NULL;
    }
    return b ? b : title_icon(info.title_id, len);
}

void pkg_games_json(const char *dir, jb_t *b)
{
    char real[FS_PATH_MAX], path[FS_PATH_MAX];
    struct stat st;
    int n = 0;
    jb_printf(b, "{\"games\":[");
    DIR *d = fs_resolve(dir, real, sizeof(real)) ? opendir(real) : NULL;
    struct dirent *e;
    while (d && n < GAMES_MAX && (e = readdir(d)) != NULL) {
        pkg_info_t info;
        if (e->d_name[0] == '.') continue;
        int k = snprintf(path, sizeof(path), "%s/%s", real, e->d_name);
        if (k < 0 || (size_t)k >= sizeof(path) || stat(path, &st) != 0 || !S_ISDIR(st.st_mode) || !read_game_dir(path, &info)) continue;
        /* A folder without its own picture shows the installed game's, when there is one */
        char icon[96];
        if (!info.icon) info.icon = title_icon_path(info.title_id, icon, sizeof(icon));
        jb_printf(b, "%s{", n++ ? "," : "");
        info_json(b, path, &info);
        jb_printf(b, "}");
    }
    if (d) closedir(d);
    jb_printf(b, "]}");
}

/* ---------- the PS5's installer ---------- */

#ifdef __PROSPERO__

#define AUTHID_SYSTEM    0x4801000000000013ULL
#define AUTHID_SHELLCORE 0x3800000000000010ULL

/* The layouts the homebrew community found for libSceAppInstUtil */
typedef struct {
    const char *uri, *ex_uri, *scenario, *content_id, *name, *icon;
    uint64_t rest[8];
} inst_meta_t;

typedef struct {
    char content_id[48];
    int type, platform;
} inst_info_t;

typedef struct {
    char bytes[0x2700];
} inst_playgo_t;

typedef struct {
    char status[16], source[8];
    uint32_t remaining;
    uint64_t got, first_chunk, total;
    uint32_t promote;
    struct {
        int32_t code, version;
        char text[512], type[9];
    } error;
    int32_t local_percent;
    _Bool copy_only;
    char rest[256];
} inst_status_t;

static int (*g_init)(void), (*g_term)(void), (*g_install)(inst_meta_t *, inst_info_t *, inst_playgo_t *);
static int (*g_status)(const char *, inst_status_t *);
static int g_ready;

/* Looked up at run time: a function missing on a firmware must not keep the payload from starting */
static void *symbol(const char *name)
{
    uint32_t handle;
    void *p = dlsym(RTLD_DEFAULT, name);
    if (!p && kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle) == 0) p = (void *)kernel_dynlib_dlsym(-1, handle, name);
    return p;
}

static int installer_ready(void)
{
    if (g_ready) return 0;
    if (!g_init) {
        g_init = (int (*)(void))symbol("sceAppInstUtilInitialize");
        g_term = (int (*)(void))symbol("sceAppInstUtilTerminate");
        g_install = (int (*)(inst_meta_t *, inst_info_t *, inst_playgo_t *))symbol("sceAppInstUtilInstallByPackage");
        g_status = (int (*)(const char *, inst_status_t *))symbol("sceAppInstUtilGetInstallStatus");
        log_line("pkg: installer functions: initialize %s, terminate %s, install %s, status %s", g_init ? "found" : "missing",
                 g_term ? "found" : "missing", g_install ? "found" : "missing", g_status ? "found" : "missing");
    }
    if (!g_init || !g_install || !g_status) return -1;
    int err = g_init();
    log_line("pkg: installer started (0x%08x)", (unsigned)err);
    g_ready = err == 0;
    return err;
}

static void installer_close(void)
{
    if (g_ready && g_term) log_line("pkg: installer stopped (0x%08x)", (unsigned)g_term());
    g_ready = 0;
}

/* One try, with the process's rights as authid while it lasts (0 for the ones it has) */
static int install_once(const job_t *j, uint64_t authid, char *content_id, size_t n)
{
    /* static: the system may read these after the call returned */
    static char uri[FS_PATH_MAX + 8], name[128];
    static inst_meta_t meta;
    static inst_info_t info;
    static inst_playgo_t playgo;
    int err = installer_ready();
    if (err) return err;
    memset(&meta, 0, sizeof(meta));
    memset(&info, 0, sizeof(info));
    memset(&playgo, 0, sizeof(playgo));
    /* The installer sees the payload's /data as /user/data */
    if (j->url[0]) snprintf(uri, sizeof(uri), "%s", j->url);
    else snprintf(uri, sizeof(uri), "%s%s", strncmp(j->path, "/data/", 6) ? "" : "/user", j->path);
    snprintf(name, sizeof(name), "%s", j->info.name[0] ? j->info.name : strrchr(j->path, '/') + 1);
    meta.uri = uri;
    meta.ex_uri = meta.scenario = meta.content_id = meta.icon = "";
    meta.name = name;
    uint64_t mine = authid ? kernel_get_ucred_authid(-1) : 0;
    if (mine) kernel_set_ucred_authid(-1, authid);
    err = g_install(&meta, &info, &playgo);
    if (mine) kernel_set_ucred_authid(-1, mine);
    log_line("pkg: install asked for with %s rights: 0x%08x", authid == AUTHID_SYSTEM ? "system" : authid ? "ShellCore" : "our own",
             (unsigned)err);
    if (!err) snprintf(content_id, n, "%.47s", info.content_id);
    return err;
}

static int installer_submit(const job_t *j, char *content_id, size_t n)
{
    /* The firmware is in decimal digits: 0x1360.... is 13.60. The older ones only take a local
     * package under ShellCore's rights (ProsperoMgr). An address needs the system's on all of them. */
    unsigned fw = (unsigned)kernel_get_fw_version() >> 24;
    int err = install_once(j, j->url[0] || (fw >> 4) * 10 + (fw & 15) >= 11 ? AUTHID_SYSTEM : AUTHID_SHELLCORE, content_id, n);
    if (!err) return 0;
    /* A refusal leaves the library useless in this process until it is started again (ProsperoMgr) */
    installer_close();
    if ((unsigned)err == ERR_SPACE || (unsigned)err == ERR_SPACE_2) return err;
    err = install_once(j, 0, content_id, n);
    if (err) installer_close();
    return err;
}

static int installer_poll(const char *content_id, progress_t *p)
{
    static inst_status_t s;
    memset(p, 0, sizeof(*p));
    int err = installer_ready();
    if (err) return err;
    memset(&s, 0, sizeof(s));
    err = g_status(content_id, &s);
    if (err) return err;
    snprintf(p->status, sizeof(p->status), "%.16s", s.status);
    p->got = (long long)s.got;
    p->total = (long long)s.total;
    p->error = (unsigned)s.error.code;
    return 0;
}

#else

/* On a PC: a stand-in that takes every package and finishes it in a few polls */
static int g_polls;

static int installer_submit(const job_t *j, char *content_id, size_t n)
{
    g_polls = 0;
    snprintf(content_id, n, "%s", j->info.content_id);
    return 0;
}

static int installer_poll(const char *content_id, progress_t *p)
{
    (void)content_id;
    memset(p, 0, sizeof(*p));
    g_polls++;
    p->total = 4;
    p->got = g_polls < 4 ? g_polls : 4;
    snprintf(p->status, sizeof(p->status), "%s", g_polls < 4 ? "installing" : "completed");
    return 0;
}

#endif

/* ---------- the queue ---------- */

static void info_json(jb_t *b, const char *path, const pkg_info_t *i)
{
    jb_printf(b, "\"path\":");
    jb_str(b, path);
    jb_printf(b, ",\"name\":");
    jb_str(b, i->name);
    jb_printf(b, ",\"title_id\":");
    jb_str(b, i->title_id);
    jb_printf(b, ",\"content_id\":");
    jb_str(b, i->content_id);
    jb_printf(b, ",\"version\":");
    jb_str(b, i->version);
    jb_printf(b, ",\"kind\":\"%s\",\"size\":%lld,\"icon\":%s", i->kind, i->size, i->icon ? "true" : "false");
}

/* Free bytes where games are installed: the console's own storage. -1 when it is not known. */
static long long install_free(void)
{
#ifdef __PROSPERO__
    long long f = fs_free_bytes("/user");
    return f >= 0 ? f : fs_free_bytes("/data");
#else
    return fs_free_bytes(g_dir);
#endif
}

/* 0, with the reason in err, when the package does not fit on the console */
static int room_for(long long size, char *err, size_t errn)
{
    long long have = install_free();
    if (have < 0 || size + ROOM_MARGIN <= have) return 1;
    snprintf(err, errn, "not enough space on the PS5: needs %.2f GB, %.2f GB free", (double)size / 1073741824.0,
             (double)have / 1073741824.0);
    return 0;
}

static void jobs_json(jb_t *b, int newest_first)
{
    jb_printf(b, "\"installs\":[");
    for (int i = 0; i < g_n; i++) {
        const job_t *j = &g_jobs[newest_first ? g_n - 1 - i : i];
        jb_printf(b, "%s{\"id\":%d,\"state\":\"%s\",", i ? "," : "", j->id, k_state[j->state]);
        info_json(b, j->path, &j->info);
        jb_printf(b, ",\"time\":%lld,\"got\":%lld,\"total\":%lld,\"code\":%lld,\"error\":", j->time, j->got, j->total, (long long)j->code);
        jb_str(b, j->error);
        jb_printf(b, ",\"url\":");
        jb_str(b, j->url);
        jb_printf(b, "}");
    }
    jb_printf(b, "]");
}

static void save_locked(void)
{
    char tmp[FS_PATH_MAX + 40];
    jb_t b;
    jb_init(&b);
    jb_printf(&b, "{");
    jobs_json(&b, 0);
    jb_printf(&b, "}\n");
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_file);
    FILE *f = b.failed ? NULL : fopen(tmp, "wb");
    int ok = f && fwrite(b.buf, 1, b.len, f) == b.len;
    if (f && fclose(f) != 0) ok = 0;
    if (!ok || rename(tmp, g_file) != 0) log_line("pkg: list not saved");
    jb_free(&b);
}

static void load_locked(void)
{
    g_n = 0;
    FILE *f = fopen(g_file, "rb");
    char *s = f ? calloc(1, JOBS_MAX_BYTES) : NULL;
    if (s && fread(s, 1, JOBS_MAX_BYTES - 1, f) > 0) {
        const char *p = json_get(s, "installs"), *item;
        char v[16];
        while (p && g_n < MAX_JOBS && (p = json_next(p, &item)) != NULL) {
            job_t *j = &g_jobs[g_n++];
            memset(j, 0, sizeof(*j));
            j->id = (int)json_num(item, "id", 0);
            json_str(item, "path", j->path, sizeof(j->path));
            json_str(item, "url", j->url, sizeof(j->url));
            json_str(item, "name", j->info.name, sizeof(j->info.name));
            json_str(item, "title_id", j->info.title_id, sizeof(j->info.title_id));
            json_str(item, "content_id", j->info.content_id, sizeof(j->info.content_id));
            json_str(item, "version", j->info.version, sizeof(j->info.version));
            json_str(item, "kind", j->info.kind, sizeof(j->info.kind));
            j->info.size = json_num(item, "size", 0);
            j->info.icon = json_bool(item, "icon", 0);
            j->time = json_num(item, "time", 0);
            j->got = json_num(item, "got", 0);
            j->total = json_num(item, "total", 0);
            j->code = (unsigned)json_num(item, "code", 0);
            json_str(item, "error", j->error, sizeof(j->error));
            json_str(item, "state", v, sizeof(v));
            for (int k = 0; k < P_COUNT; k++)
                if (!strcmp(v, k_state[k])) j->state = k;
            if (j->path[0] != '/') g_n--;
        }
    }
    free(s);
    if (f) fclose(f);
    log_line("pkg: %d record(s)", g_n);
}

static const char *file_name(const job_t *j)
{
    return strrchr(j->path, '/') + 1;
}

static job_t *find_locked(int id)
{
    for (int i = 0; i < g_n; i++)
        if (g_jobs[i].id == id) return &g_jobs[i];
    return NULL;
}

static int open_job(const job_t *j)
{
    return j->state == P_WAITING || j->state == P_INSTALLING;
}

static int rank(const job_t *j)
{
    return !strcmp(j->info.kind, "game") ? 0 : !strcmp(j->info.kind, "update") ? 1 : 2;
}

/* The one being installed, or else the next: the oldest waiting, but a game goes before its own
 * updates, and these before its DLC */
static job_t *current_locked(void)
{
    job_t *next = NULL;
    for (int i = 0; i < g_n; i++) {
        job_t *j = &g_jobs[i];
        if (j->state == P_INSTALLING) return j;
        if (j->state != P_WAITING) continue;
        if (!next || (j->info.title_id[0] && !strcmp(j->info.title_id, next->info.title_id) && rank(j) < rank(next))) next = j;
    }
    return next;
}

static void finish_locked(job_t *j, int state, const char *error, unsigned code)
{
    j->state = state;
    j->code = code;
    snprintf(j->error, sizeof(j->error), "%s", error);
    log_line("pkg: %s: %s%s%s (0x%08x)", file_name(j), k_state[state], error[0] ? ": " : "", error, code);
    if (state == P_DONE || state == P_FAILED)
        notify_ps5(ui_text(state == P_DONE ? UI_PKG_DONE : UI_PKG_FAILED), j->info.name[0] ? j->info.name : file_name(j));
    save_locked();
}

static const char *why(unsigned code)
{
    return code == ERR_SPACE || code == ERR_SPACE_2 ? "space" : code == ERR_REFUSED ? "refused" : "installer";
}

static void submit(const job_t *copy)
{
    char cid[49] = "";
    char err[160];
    struct stat st;
    /* Another installation may have taken the room since this one was queued */
    int gone = !copy->url[0] && stat(copy->path, &st) != 0, full = !gone && !room_for(copy->info.size, err, sizeof(err));
    int code = gone || full ? 0 : installer_submit(copy, cid, sizeof(cid));
    if (full) log_line("pkg: %s: %s", file_name(copy), err);
    pthread_mutex_lock(&g_lock);
    job_t *j = find_locked(copy->id);
    if (j && (gone || full || code)) {
        finish_locked(j, P_FAILED, gone ? "gone" : full ? "space" : why((unsigned)code), (unsigned)code);
    } else if (j) {
        if (cid[0]) snprintf(j->info.content_id, sizeof(j->info.content_id), "%s", cid);
        j->silent = 0;
        j->playable = 0;
        log_line("pkg: the PS5 took %s (%s)", file_name(j), j->info.content_id);
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

static void follow(const job_t *copy)
{
    static char said[17];
    progress_t p;
    int err = installer_poll(copy->info.content_id, &p);
    if (!err && strcmp(said, p.status)) {
        snprintf(said, sizeof(said), "%s", p.status);
        log_line("pkg: status %s, %lld of %lld bytes, error 0x%08x", p.status, p.got, p.total, p.error);
    }
    pthread_mutex_lock(&g_lock);
    job_t *j = find_locked(copy->id);
    if (!j || j->state != P_INSTALLING) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (err || !p.status[0] || !strcmp(p.status, "none")) {
        if (++j->silent >= SILENT_POLLS) finish_locked(j, P_UNKNOWN, "unknown", (unsigned)err);
    } else {
        j->silent = 0;
        j->got = p.got;
        j->total = p.total;
        /* A package can be "playable" before its installation ended */
        int played = !strcmp(p.status, "playable") && p.total > 0 && p.got >= p.total;
        if (!played) j->playable = 0;
        else if (!j->playable) j->playable = now_ms();
        if (p.error || !strcmp(p.status, "error")) finish_locked(j, P_FAILED, why(p.error), p.error);
        else if (!strcmp(p.status, "completed") || (j->playable && now_ms() - j->playable >= PLAYABLE_MS)) finish_locked(j, P_DONE, "", 0);
    }
    pthread_mutex_unlock(&g_lock);
}

static void *worker(void *arg)
{
    static job_t copy;
    (void)arg;
    while (g_running) {
        int fresh = 0, have = 0;
        pthread_mutex_lock(&g_lock);
        job_t *j = current_locked();
        if (j) {
            have = 1;
            fresh = j->state == P_WAITING;
            if (fresh) {
                j->state = P_INSTALLING;
                save_locked();
            }
            copy = *j;
        }
        pthread_mutex_unlock(&g_lock);
        if (have && fresh) submit(&copy);
        else if (have) follow(&copy);
        for (int i = 0; i < (have ? POLL_MS : 500) / 100 && g_running; i++) sleep_ms(100);
    }
    return NULL;
}

int pkg_init(const char *state_dir)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_file, sizeof(g_file), "%s/pkg.json", state_dir);
    snprintf(g_dir, sizeof(g_dir), "%s", state_dir);
    load_locked();
    pthread_mutex_unlock(&g_lock);
    g_running = 1;
    if (thread_start(&g_thread, worker, NULL, "pkg")) return 1;
    g_running = 0;
    return 0;
}

void pkg_stop(void)
{
    if (!g_running) return;
    g_running = 0;
    pthread_join(g_thread, NULL);
    if (g_has_scan) pthread_join(g_scan_thread, NULL);
    g_has_scan = 0;
}

int pkg_check(const char *path, jb_t *b, char *err, size_t errn)
{
    char real[FS_PATH_MAX];
    pkg_info_t info;
    struct stat st;
    if (!fs_resolve(path, real, sizeof(real)) || stat(real, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, errn, "the package was not found in the allowed drives");
        return 0;
    }
    if (!pkg_read(real, &info, err, errn)) return 0;
    char version[16], icon[96];
    int there = installed_title(info.title_id, version, sizeof(version));
    if (!info.icon) info.icon = title_icon_path(info.title_id, icon, sizeof(icon));
    jb_printf(b, "{");
    info_json(b, real, &info);
    jb_printf(b, ",\"installed\":%s,\"installed_version\":", there ? "true" : "false");
    jb_str(b, version);
    jb_printf(b, ",\"free\":%lld,\"margin\":%lld}", install_free(), ROOM_MARGIN);
    return 1;
}

/* Puts a package at the end of the queue */
static int queue_job(const char *path, const char *url, const pkg_info_t *info, char *err, size_t errn)
{
    if (!room_for(info->size, err, errn)) {
        log_line("pkg: %s refused: %s", strrchr(path, '/') + 1, err);
        return 0;
    }
    pthread_mutex_lock(&g_lock);
    int max = 0, there = 0;
    for (int i = 0; i < g_n; i++) {
        if (g_jobs[i].id > max) max = g_jobs[i].id;
        there |= open_job(&g_jobs[i]) && !strcmp(g_jobs[i].path, path);
    }
    /* Full: the oldest one that ended makes room */
    for (int i = 0; !there && g_n == MAX_JOBS && i < g_n; i++) {
        if (open_job(&g_jobs[i])) continue;
        g_n--;
        memmove(&g_jobs[i], &g_jobs[i + 1], sizeof(g_jobs[0]) * (size_t)(g_n - i));
    }
    int ok = !there && g_n < MAX_JOBS;
    if (ok) {
        job_t *j = &g_jobs[g_n++];
        memset(j, 0, sizeof(*j));
        j->id = max + 1;
        snprintf(j->path, sizeof(j->path), "%s", path);
        snprintf(j->url, sizeof(j->url), "%s", url);
        j->info = *info;
        j->time = (long long)time(NULL);
        log_line("pkg: queued %s (%s, %s, %lld bytes%s)", file_name(j), info->kind, info->content_id, info->size, url[0] ? ", while it arrives" : "");
        save_locked();
    } else {
        snprintf(err, errn, there ? "this package is already being installed" : "the list is full");
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int pkg_install(const char *path, char *err, size_t errn)
{
    char real[FS_PATH_MAX];
    pkg_info_t info;
    struct stat st;
    if (!fs_resolve(path, real, sizeof(real)) || stat(real, &st) != 0 || !S_ISREG(st.st_mode)) {
        snprintf(err, errn, "the package was not found in the allowed drives");
        return 0;
    }
    /* It has its whole size from the first piece on, with holes the PS5 would install as they are */
    if (g_skip && g_skip(real)) {
        snprintf(err, errn, "the download of this package has not finished");
        return 0;
    }
    return pkg_read(real, &info, err, errn) && queue_job(real, "", &info, err, errn);
}

int pkg_install_stream(const char *path, const char *url, long long size, int (*bytes)(void *ctx, long long off, void *buf, size_t n),
                       void *ctx, char *err, size_t errn)
{
    pkg_info_t info;
    long long at, len;
    char first[4];
    src_t s = { .bytes = bytes, .ctx = ctx, .size = size };
    err[0] = 0;
    if (!read_at(&s, 0, first, sizeof(first))) return 0;
    return read_header(&s, &info, &at, &len, err, errn) && queue_job(path, url, &info, err, errn);
}

const char *pkg_progress(const char *path, long long *got, long long *total, unsigned *code)
{
    const char *state = "";
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n; i++) {
        if (strcmp(g_jobs[i].path, path) != 0) continue;
        state = k_state[g_jobs[i].state];
        *got = g_jobs[i].got;
        *total = g_jobs[i].total;
        *code = g_jobs[i].code;
    }
    pthread_mutex_unlock(&g_lock);
    return state;
}

int pkg_job_meta(const char *path, char *name, size_t nn, char *kind, size_t nk, char *ver, size_t nv)
{
    int found = 0;
    if (name && nn) name[0] = 0;
    if (kind && nk) kind[0] = 0;
    if (ver && nv) ver[0] = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n; i++) {
        if (strcmp(g_jobs[i].path, path) != 0) continue;
        found = 1;
        if (name && nn) snprintf(name, nn, "%s", g_jobs[i].info.name);
        if (kind && nk) snprintf(kind, nk, "%s", g_jobs[i].info.kind);
        if (ver && nv) snprintf(ver, nv, "%s", g_jobs[i].info.version);
    }
    pthread_mutex_unlock(&g_lock);
    return found;
}

int pkg_remove(int id)
{
    pthread_mutex_lock(&g_lock);
    job_t *j = find_locked(id);
    int ok = j && j->state != P_INSTALLING;
    if (ok) {
        g_n--;
        memmove(j, j + 1, sizeof(*j) * (size_t)(g_n - (j - g_jobs)));
        save_locked();
    }
    pthread_mutex_unlock(&g_lock);
    return ok;
}

int pkg_is_active(void)
{
    pthread_mutex_lock(&g_lock);
    int on = current_locked() != NULL;
    pthread_mutex_unlock(&g_lock);
    return on;
}

static int inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    return strncmp(path, dir, n) == 0 && (path[n] == 0 || path[n] == '/');
}

int pkg_busy_path(const char *path)
{
    int busy = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n && !busy; i++) busy = open_job(&g_jobs[i]) && inside(g_jobs[i].path, path);
    pthread_mutex_unlock(&g_lock);
    return busy;
}

/* Returns 1 when the path is still there, at its new place */
static int moved_path(char *path, const char *from, const char *to)
{
    char now[FS_PATH_MAX * 2];
    if (!to) return 0;
    snprintf(now, sizeof(now), "%s%s", to, path + strlen(from));
    if (strlen(now) >= FS_PATH_MAX) return 0;
    memcpy(path, now, strlen(now) + 1);
    return 1;
}

void pkg_path_changed(const char *from, const char *to)
{
    pthread_mutex_lock(&g_lock);
    for (int i = g_nfound - 1; i >= 0; i--) {
        if (!inside(g_found[i].path, from) || moved_path(g_found[i].path, from, to)) continue;
        g_nfound--;
        memmove(&g_found[i], &g_found[i + 1], sizeof(g_found[0]) * (size_t)(g_nfound - i));
    }
    int changed = 0;
    for (int i = 0; i < g_n; i++)
        if (inside(g_jobs[i].path, from)) changed |= moved_path(g_jobs[i].path, from, to);
    if (changed) save_locked();
    pthread_mutex_unlock(&g_lock);
}

void pkg_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    jb_printf(b, "{");
    jobs_json(b, 1);
    jb_printf(b, ",\"free\":%lld,\"margin\":%lld", install_free(), ROOM_MARGIN);
    jb_printf(b, ",\"scanning\":%s,\"scanned\":%s,\"found\":[", g_scanning ? "true" : "false", g_scanned ? "true" : "false");
    for (int i = 0; i < g_nfound; i++) {
        jb_printf(b, "%s{", i ? "," : "");
        info_json(b, g_found[i].path, &g_found[i].info);
        jb_printf(b, "}");
    }
    jb_printf(b, "]}");
    pthread_mutex_unlock(&g_lock);
}

/* ---------- looking for packages ---------- */

static int is_pkg_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".pkg") || !strcasecmp(dot, ".fpkg"));
}

void pkg_set_skip(int (*skip)(const char *path))
{
    g_skip = skip;
}

static void scan_dir(const char *dir, int depth, int *left)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char path[FS_PATH_MAX], err[160];
    struct stat st;
    while (d && g_running && *left > 0 && (e = readdir(d)) != NULL) {
        (*left)--;
        if (e->d_name[0] == '.') continue;
        int k = snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (k < 0 || (size_t)k >= sizeof(path) || lstat(path, &st) != 0) continue;
        /* "user" is where the PS5 keeps the games installed on an extended drive */
        if (S_ISDIR(st.st_mode) && depth < SCAN_DEPTH && !(depth == 1 && !strcmp(e->d_name, "user"))) {
            scan_dir(path, depth + 1, left);
        } else if (S_ISREG(st.st_mode) && is_pkg_name(e->d_name)) {
            pkg_info_t info;
            if (!pkg_read(path, &info, err, sizeof(err))) continue;
            if (g_skip && g_skip(path)) continue;
            pthread_mutex_lock(&g_lock);
            if (g_nfound < MAX_FOUND) {
                snprintf(g_found[g_nfound].path, FS_PATH_MAX, "%s", path);
                g_found[g_nfound++].info = info;
            }
            pthread_mutex_unlock(&g_lock);
        }
    }
    if (d) closedir(d);
}

static void *scan_main(void *arg)
{
    jb_t b;
    char root[FS_PATH_MAX];
    const char *p, *item;
    int left = SCAN_ENTRIES;
    long long start = now_ms();
    (void)arg;
    jb_init(&b);
    fs_roots_json(&b);
    for (p = b.failed ? NULL : json_get(b.buf, "roots"); p && (p = json_next(p, &item)) != NULL;)
        if (json_str(item, "path", root, sizeof(root))) scan_dir(root, 1, &left);
    jb_free(&b);
    log_line("pkg: %d package(s) found in %lld ms, %d entries looked at", g_nfound, now_ms() - start, SCAN_ENTRIES - left);
    g_scanned = 1;
    g_scanning = 0;
    return NULL;
}

void pkg_scan(void)
{
    if (g_scanning) return;
    if (g_has_scan) pthread_join(g_scan_thread, NULL);
    g_scanning = 1;
    pthread_mutex_lock(&g_lock);
    g_nfound = 0;
    pthread_mutex_unlock(&g_lock);
    g_has_scan = thread_start(&g_scan_thread, scan_main, NULL, "pkg scan");
    if (!g_has_scan) g_scanning = 0;
}
