#ifndef TORRENT_H
#define TORRENT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#include "json.h"
#include "tor_rules.h"

/* The largest .torrent file taken */
#define TOR_FILE_MAX (10 * 1024 * 1024)
/* The most files a torrent may have */
#define TOR_FILES_MAX 20000

/* Loads the list from state_dir and starts the torrent thread. http_speed tells how fast the other downloads
 * are going, in bytes per second (NULL for none). Returns 1 on success. */
int tor_init(const char *state_dir, long long (*http_speed)(void));

/* Saves where every torrent is and closes the engine. */
void tor_stop(void);

/* Adds a magnet, or a link to a .torrent, to go to folder dir. Nothing is downloaded until tor_start. Returns its
 * id (the one it has when it already waits for the choice of files), or 0 with err set. */
int tor_add_link(const char *link, const char *dir, char *err, size_t errn);

/* The same with the bytes of a .torrent, and with one on a drive. */
int tor_add_data(const void *data, size_t len, const char *dir, char *err, size_t errn);
int tor_add_path(const char *path, const char *dir, char *err, size_t errn);

/* Starts a torrent that waits for the choice: files are the indexes wanted, dir is where to, stream is the package
 * the PS5 installs while it arrives (-1 for none). keep 0: that package is not kept, its data leaves the drive once the
 * PS5 has read it, and nothing is seeded. Returns 0 with err. */
int tor_start(int id, const int *files, int n, const char *dir, int stream, int keep, char *err, size_t errn);

/* Changes which files are wanted. Returns 0 with err set. */
int tor_set_files(int id, const int *files, int n, char *err, size_t errn);

/* Each returns 1 when it applies to the torrent's state. */
int tor_pause(int id);
int tor_resume(int id);
int tor_check(int id);

/* Seeds a finished torrent again, or stops it. goal is a ratio times 100, or a TOR_GOAL_ value. */
int tor_seed(int id, int on, int goal);

/* Takes it off the list; with files, deletes the ones that came from it too. */
int tor_remove(int id, int files);

/* The settings: a key that is absent keeps its value. up_limit, ratio, awake, map_port, accepted. */
int tor_settings(const char *json);

/* "torrents":[...],"torrent":{...} for /api/state. */
void tor_state_json(jb_t *b);

/* Files and trackers of one torrent. Returns 0 if there is none. */
int tor_detail_json(int id, jb_t *b);

/* 1 while a torrent gets data, or waited for it less than ten minutes ago. */
int tor_is_active(void);

/* 1 when the console should stay awake: tor_is_active, or seeding when the user asked for it. */
int tor_wants_awake(void);

/* 1 when a running torrent writes at path or inside it. */
int tor_busy_path(const char *path);

/* 1 when path belongs to a torrent that has not finished. */
int tor_unfinished_path(const char *path);

/* Before the file manager moves or deletes path: the seeding torrents there close their files. Returns a token for
 * tor_let_go_end, 0 when there was nothing to close, or -1 when they did not close in time. */
int tor_let_go(const char *path);
void tor_let_go_end(int token);

/* A path was moved or renamed (to), or deleted (to is NULL). */
void tor_path_changed(const char *from, const char *to);

/* The console woke from rest mode: its sockets are gone. */
void tor_woke(void);

/* ---- a package installed while it arrives (stream.c) ---- */

typedef struct {
    int id, file;          /* the torrent, and the package's index in it */
    char hash[80];
    char path[1024];       /* where the package is being written */
    long long size, ready; /* its size, and how much of it is here in a row from its start */
    int going;             /* 0 while the torrent is paused, failed or being checked */
    int handed;            /* the PS5's installer was given it */
    int keep;              /* it stays on the drive */
    int over;              /* not kept, and its data is gone: nothing more can be read */
    char error[192];       /* why it was not, "" for no problem */
} tor_stream_t;

/* The i-th of the torrents whose package is installed while it arrives. Returns 0 when there are no more. */
int tor_stream_at(int i, tor_stream_t *out);

/* The package was given to the PS5's installer, or error says why not. */
void tor_stream_handed(const char *hash, const char *error);

/* How the installation of a package that is not kept stands, told again and again once it is no longer going on: 1 for
 * installed, 0 for failed, -1 when the PS5 does not say. The torrent ends, and what was left of the package goes. */
void tor_stream_ended(const char *hash, int how);

/* How an extra package of a streamed torrent stands */
enum { TOR_EXTRA_NONE = 0, TOR_EXTRA_QUEUED = 1, TOR_EXTRA_DONE = 2 };

typedef struct {
    int id, file;          /* the torrent, and this extra package's index in it */
    char hash[80];
    char path[1024];       /* where the package is on the drive */
    int keep;              /* 1: stays on the drive; 0: delete once the PS5 has installed it */
    int queued;            /* 1: already given to pkg_install, waiting for the PS5 to finish */
    int state;             /* TOR_EXTRA_* */
    int gone;              /* 1: removed from the drive after installing */
} tor_extra_t;

/* The next extra package (after after_file, -1 for the first). With all 0, only those ready to be queued or followed
 * once the streamed package is installed and the torrent finished or seeding. With all 1, every wanted extra package
 * for status display, including done or removed ones. Returns 0 when there are no more. */
int tor_extra_next(const char *hash, int after_file, int all, tor_extra_t *out);

/* Records an extra package's state (TOR_EXTRA_*). With remove on a torrent that does not keep its package, deletes the
 * file and empty parent folders inside the torrent's folder. */
void tor_extra_state(const char *hash, int file, int state, int remove);

/* Reads up to n bytes of that package at off, waiting for them to arrive. want is how many the caller needs from off
 * on: they are asked for before the rest of the torrent. gone (called every quarter of a second, with the list locked)
 * returns 1 to give up. Returns how many bytes were read, or -1. */
int tor_read(const char *hash, int file, long long off, void *buf, size_t n, long long want, int (*gone)(void *), void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* TORRENT_H */
