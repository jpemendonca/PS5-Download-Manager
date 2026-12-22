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

/* Starts a torrent that waits for the choice: files are the indexes wanted, dir is where to. Returns 0 with err. */
int tor_start(int id, const int *files, int n, const char *dir, char *err, size_t errn);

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

#ifdef __cplusplus
}
#endif

#endif /* TORRENT_H */
