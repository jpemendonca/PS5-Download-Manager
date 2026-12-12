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

/* Puts new_elf (that version) in place of every older copy of PS5 Download Manager in dirs[i] and
 * depths[i] levels of folders under it. Returns how many it replaced. */
int upd_replace_copies(const char *const *dirs, const int *depths, int n, const char *new_elf, const char *version);

/* The same for the payloads imported into Payload Manager (local_dir/<slot>/<file>). It is asked to store
 * the file itself, through the upload of its page on port: its folder is only read. */
int upd_replace_in_payload_manager(const char *local_dir, int port, const char *new_elf, const char *version);

/* 1 when the file at path is an ELF of a plausible size whose SHA-256 is sha (hex); 0 with err set. */
int upd_file_ok(const char *path, const char *sha, char *err, size_t errn);

#endif /* UPDATE_H */
