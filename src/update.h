#ifndef UPDATE_H
#define UPDATE_H

#include "json.h"

#include <stddef.h>

/* Starts the thread that looks for a newer release on GitHub. busy says whether the console is
 * working (downloads, file jobs, installs); an update is refused while it is. */
void upd_init(const char *state_dir, int (*busy)(void));

/* Stops that thread. */
void upd_stop(void);

/* "update":{current,latest,available,state,error,loaded,total} for /api/state.
 * state: idle, checking, downloading, launching, manual (no loader to start it), error. */
void upd_json(jb_t *b);

/* Downloads the newer release now and starts it. Returns 0 with err set when there is none, or
 * with err "busy" while the console works. */
int upd_start(char *err, size_t errn);

/* Compares two versions ("v1.2.0", "1.10.3-label"): <0, 0 or >0. Labels are not compared. */
int upd_version_cmp(const char *a, const char *b);

/* Reads GitHub's latest release: its tag, and the link and SHA-256 (64 hex) of the payload asset.
 * Returns 1, or 0 with err set. */
int upd_parse_release(const char *json, char *tag, size_t tn, char *url, size_t un, char *sha, size_t sn, char *err, size_t errn);

/* On the PS5, if a newer release is waiting in state_dir/update/, sends it to the loader on port
 * 9021 and returns 1 so this older copy can exit. */
int upd_handoff(const char *state_dir);

/* Same as upd_handoff, with an explicit update folder and loader port. */
int upd_handoff_to(const char *update_dir, int port);

/* 1 when the file at path is an ELF of a plausible size whose SHA-256 is sha (hex); 0 with err set. */
int upd_file_ok(const char *path, const char *sha, char *err, size_t errn);

#endif /* UPDATE_H */
