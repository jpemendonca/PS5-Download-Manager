#ifndef UPDATE_H
#define UPDATE_H

#include "json.h"

#include <stddef.h>

/* Starts the thread that looks for a newer release on GitHub. busy says whether the console is
 * working (downloads, file jobs, installs); an automatic update waits until it is not. */
void upd_init(const char *state_dir, int (*busy)(void));

/* Stops that thread. */
void upd_stop(void);

/* "update":{current,latest,available,auto,state,error,loaded,total} for /api/state.
 * state: idle, checking, downloading, launching, manual (no loader to start it), error. */
void upd_json(jb_t *b);

/* Downloads the newer release now and starts it. Returns 0 with err set when there is none. */
int upd_start(char *err, size_t errn);

/* Looks for a newer release now. */
void upd_check_now(void);

/* Compares two versions ("v1.2.0", "1.10.3-label"): <0, 0 or >0. Labels are not compared. */
int upd_version_cmp(const char *a, const char *b);

/* 1 for a test build: a version with a label after its numbers ("1.2.0-report"). */
int upd_is_test_build(const char *version);

/* Reads GitHub's latest release: its tag, and the link and SHA-256 (64 hex) of the payload asset.
 * Returns 1, or 0 with err set. */
int upd_parse_release(const char *json, char *tag, size_t tn, char *url, size_t un, char *sha, size_t sn, char *err, size_t errn);

/* 1 when the file at path is an ELF of a plausible size whose SHA-256 is sha (hex); 0 with err set. */
int upd_file_ok(const char *path, const char *sha, char *err, size_t errn);

#endif /* UPDATE_H */
