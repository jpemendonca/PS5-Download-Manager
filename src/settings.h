#ifndef SETTINGS_H
#define SETTINGS_H

#include "json.h"

#include <stddef.h>

#define SETTINGS_KEY_MAX 128

/* Loads state_dir/settings.json. */
void settings_init(const char *state_dir);

/* The speed limit of all downloads together, in bytes a second; 0 for none. */
long long settings_limit(void);

/* Changes and saves it. */
void settings_set_limit(long long bytes);

/* Adds a folder to the favourites, or takes it out. Returns 0 with err set. */
int settings_favorite(const char *path, int on, char *err, size_t errn);

/* A folder was moved to `to`, or deleted when to is NULL: the favourites inside it follow. */
void settings_path_changed(const char *from, const char *to);

/* "settings":{"limit","favorites":[...]} for /api/state. */
void settings_json(jb_t *b);

/* Copies the TorBox key ("" for none). Returns 1 when there is one. */
int settings_torbox_key(char *out, size_t n);

/* Saves the TorBox key; "" removes it. */
void settings_set_torbox_key(const char *key);

/* 1 when the page should ask for support: after `downloads` finished downloads, and not before the date last set. now in seconds. */
int settings_support_due(int downloads, long long now);

/* The user closed the support balloon (supported = 0) or opened the ways to support (1): it waits 7 or 30 days. */
void settings_support_answered(int supported, long long now);

#endif /* SETTINGS_H */
