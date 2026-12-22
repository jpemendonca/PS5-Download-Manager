#ifndef FS_H
#define FS_H

#include "json.h"

#include <stddef.h>

#define FS_PATH_MAX 1024

/* Replaces the allowed roots (host tests). The PS5 uses /data, /mnt/usb0-7 and /mnt/ext0-1. */
void fs_set_roots(const char *const *roots, int n);

/* Tells the file manager which paths a running download writes in; such paths are not moved,
 * renamed or deleted. */
void fs_set_busy_check(int (*busy)(const char *path));

/* Tells who to call when something is moved or renamed (to) or deleted (to is NULL). */
void fs_set_changed(void (*changed)(const char *from, const char *to));

/* Tells who has files open that can be let go: let_go is called before something is moved, renamed or deleted, and
 * end with what it returned once that is over. let_go returns -1 when the files are still in use. */
void fs_set_let_go(int (*let_go)(const char *path), void (*end)(int token));

/* Resolves an existing path into out. Returns 1 only if it is inside a mounted root. */
int fs_resolve(const char *path, char *out, size_t n);

/* Resolves a path that may not exist yet: its folder must exist inside a root and its name must be
 * valid. Returns 1 on success. */
int fs_resolve_new(const char *path, char *out, size_t n);

/* 1 when the resolved path is one of the roots. */
int fs_is_root(const char *resolved);

/* Free bytes on the drive holding path, or -1. */
long long fs_free_bytes(const char *path);

/* 1 when name is usable as a file name on every drive (exFAT rules). */
int fs_name_ok(const char *name);

/* Copies name with the characters exFAT refuses replaced by '_'. */
void fs_clean_name(const char *name, char *out, size_t n);

/* {"roots":[{path,free,total}]} of the mounted roots. */
void fs_roots_json(jb_t *b);

/* {"path","parent","entries":[{name,dir,size,mtime}]} for a folder. Returns 0 with err set on failure. */
int fs_list_json(const char *path, jb_t *b, char *err, size_t errn);

/* Creates a folder. Returns 0 with err set on failure. */
int fs_mkdir(const char *path, char *err, size_t errn);

/* Renames path to name in the same folder. Returns 0 with err set on failure. */
int fs_rename(const char *path, const char *name, char *err, size_t errn);

/* Starts a job copying (move = 0) or moving paths into the folder to. Returns 0 with err set. */
int fs_paste(int move, const char *const *paths, int n, const char *to, char *err, size_t errn);

/* Starts a job deleting paths, folders with what is inside. Returns 0 with err set. */
int fs_delete(const char *const *paths, int n, char *err, size_t errn);

/* Asks the running job to stop. A cancelled copy removes what it wrote. */
void fs_job_cancel(void);

/* "job":{...} or "job":null, for /api/state. */
void fs_job_json(jb_t *b);

/* 1 while a job runs. */
int fs_job_running(void);

/* ---- for the extraction job (extract.c) ---- */

/* Reserves the job for an extraction of path into to. Returns 0 with err set when one is running. */
int fs_job_begin(const char *path, const char *to, char *err, size_t errn);
/* Runs fn as the reserved job; it returns 1 on success. */
int fs_job_launch(int (*fn)(void), char *err, size_t errn);
/* From the job: its total, what was done, what it is on, whether to stop, and why it failed. */
void fs_job_total(long long total);
void fs_job_add(long long n);
void fs_job_current(const char *path);
int fs_job_cancelled(void);
void fs_job_error(const char *code, const char *msg);
void fs_job_failure(char *code, size_t coden, char *msg, size_t msgn);

/* 1 when a download is writing path or the PS5 is installing from it. */
int fs_path_busy(const char *path);

/* 1 when path is on a FAT32 drive. */
int fs_is_fat32(const char *path);

/* 1 when a file in path must be written from start to end (exFAT and FAT32 have no sparse files); type gets
 * the filesystem's name. */
int fs_writes_in_order(const char *path, char *type, size_t n);

/* A name for base that is free in dir. */
void fs_free_name(const char *dir, const char *base, char *out, size_t n);

/* Deletes a folder and what is inside. */
void fs_remove_tree(const char *path);

/* Tells that path was moved or deleted (to is NULL). */
void fs_tell_changed(const char *from, const char *to);

/* Waits for a running job to stop (cancelling it). */
void fs_stop(void);

#endif /* FS_H */
