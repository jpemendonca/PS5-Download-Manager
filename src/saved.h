#ifndef SAVED_H
#define SAVED_H

#include "json.h"

#include <stddef.h>

#define SAVED_MAX       500
#define SAVED_NOTE_MAX  2000  /* bytes of a description */

/* Loads state_dir/saved.json. */
void saved_init(const char *state_dir);

/* Saves a link (http, https or magnet) with its description. Returns its id, or 0 with err set. */
int saved_add(const char *url, const char *note, char *err, size_t errn);

/* Changes a link and its description. Returns 1 on success, 0 with err set. */
int saved_edit(int id, const char *url, const char *note, char *err, size_t errn);

/* Marks a link as downloaded now; it stays in the list. Returns 1 if it existed. */
int saved_mark_downloaded(int id);

/* Drops a link. Returns 1 if it existed. */
int saved_remove(int id);

/* A copy of link i, counted from 0, to be freed; NULL past the last one. */
char *saved_link(int i);

/* {"saved":[{id,url,note,added,downloaded}]}, newest first; downloaded is 0 until it was. */
void saved_json(jb_t *b);

#endif /* SAVED_H */
