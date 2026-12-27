#ifndef TORRENT_H
#define TORRENT_H

#include "json.h"

#include <stddef.h>

#define TORRENT_MAX_JOBS 16
#define TORRENT_FILE_MAX (8 * 1024 * 1024)

typedef struct {
    int id, peers;
    long long size, done, speed;
    char name[256], dir[1024], state[24], error[192];
} torrent_view_t;

/* Loads saved torrent jobs and starts the local BitTorrent session. */
int torrent_init(const char *state_dir);

/* Stops the local BitTorrent session and saves its queue. */
void torrent_stop(void);

/* Adds a magnet link to the local BitTorrent queue. Returns its id or 0 with err set. */
int torrent_add_magnet(const char *magnet, const char *dir, char *err, size_t errn);

/* Adds a .torrent file from a browser upload to the local queue. Returns its id or 0 with err set. */
int torrent_add_file(const void *data, size_t len, const char *dir, char *err, size_t errn);

/* Pauses or resumes one torrent. */
int torrent_pause(int id);
int torrent_resume(int id);

/* Removes one torrent from the queue and leaves its downloaded files in place. */
int torrent_remove(int id);

/* Appends "torrents":[...] to /api/state. */
void torrent_state_json(jb_t *b);

/* 1 while a torrent is queued or downloading. */
int torrent_is_active(void);

/* 1 when an active torrent may write inside path. */
int torrent_busy_path(const char *path);

#endif /* TORRENT_H */
