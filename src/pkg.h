#ifndef PKG_H
#define PKG_H

#include "json.h"

#include <stddef.h>

typedef struct {
    char content_id[49];
    char title_id[16];
    char name[128];      /* the game's own name, "" when the package does not say */
    char version[16];
    char kind[8];        /* "game", "update" or "dlc" */
    long long size;
    int icon;            /* 1 when the package holds its icon0.png */
} pkg_info_t;

/* The longest address a package is installed from */
#define PKG_URL_MAX 192

/* Reads what a package says about itself. Returns 0 with err set when it is not a package. */
int pkg_read(const char *path, pkg_info_t *info, char *err, size_t errn);

/* Loads state_dir/pkg.json and starts the thread that hands packages to the PS5. Returns 1 on success. */
int pkg_init(const char *state_dir);

/* Stops that thread. */
void pkg_stop(void);

/* The picture of a package or of a game folder (its sce_sys/icon0.png), or else the installed game's own.
 * path must be in the allowed drives. A malloc'd PNG the caller frees, or NULL. */
unsigned char *pkg_icon(const char *path, size_t *len);

/* {"games":[{path,name,title_id,version,icon}]}: the folders in dir that hold a game or an app (sce_sys/param.*). */
void pkg_games_json(const char *dir, jb_t *b);

/* Writes what the package at path is, whether its game is on the PS5 already, and the free space for it, for the
 * page to confirm. Returns 0 with err set. */
int pkg_check(const char *path, jb_t *b, char *err, size_t errn);

/* Queues a package for the PS5's own installer. Returns 0 with err set. */
int pkg_install(const char *path, char *err, size_t errn);

/* Queues a package that is still arriving at path: the PS5 reads it from url. bytes gives n of its bytes at off, waiting
 * for them, or returns 0. Returns 0 with err set, "" when bytes gave up. */
int pkg_install_stream(const char *path, const char *url, long long size, int (*bytes)(void *ctx, long long off, void *buf, size_t n),
                       void *ctx, char *err, size_t errn);

/* How the last installation of the package at path goes: "waiting", "installing", "done", "failed", "unknown", or ""
 * when there is none, with the bytes copied and the PS5's error code. */
const char *pkg_progress(const char *path, long long *got, long long *total, unsigned *code);

/* Copies the display name, kind ("game", "update", "dlc") and version of the last installation job for path into the
 * given buffers (any may be NULL). Returns 1 when a job for path was found. */
int pkg_job_meta(const char *path, char *name, size_t nn, char *kind, size_t nk, char *ver, size_t nv);

/* Tells who knows the packages that are not whole yet: the search leaves them out, and pkg_install refuses them. */
void pkg_set_skip(int (*skip)(const char *path));

/* Looks for packages on the drives, in the background. */
void pkg_scan(void);

/* Drops a record that is not being installed; the file stays. Returns 1 if it did. */
int pkg_remove(int id);

/* {"installs":[...],"found":[...],"scanning":...}, newest installs first. */
void pkg_json(jb_t *b);

/* 1 while a package waits or is being installed. */
int pkg_is_active(void);

/* 1 when the PS5 is reading, or will read, a package at or inside path. */
int pkg_busy_path(const char *path);

/* A file or folder was moved to `to`, or deleted when to is NULL. */
void pkg_path_changed(const char *from, const char *to);

#endif /* PKG_H */
