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

/* Tells who knows the packages that are not whole yet: the search leaves them out. */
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
