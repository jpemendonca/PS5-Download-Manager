#ifndef HISTORY_H
#define HISTORY_H

#include "json.h"

/* Loads state_dir/history.json. */
void history_init(const char *state_dir);

/* Records a finished (done = 1) or cancelled download. A known id is ignored. */
void history_add(int id, const char *name, const char *path, long long size, int done);

/* A file or folder was moved to `to`, or deleted when to is NULL: the records inside it follow. */
void history_path_changed(const char *from, const char *to);

/* Drops a record; the file stays. Returns 1 if it existed. */
int history_remove(int id);

/* {"history":[{id,name,path,size,time,state}]}, newest first. state: done, missing, deleted, cancelled. */
void history_json(jb_t *b);

/* 1 when a download with this name and size is in the history. */
int history_has_file(const char *name, long long size);

/* How many records are finished downloads (the file kept or deleted since), not cancelled ones. */
int history_done_count(void);

#endif /* HISTORY_H */
