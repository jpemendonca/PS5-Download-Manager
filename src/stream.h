#ifndef STREAM_H
#define STREAM_H

#include "json.h"

/* A package installed while its torrent downloads: an HTTP server that only this console reaches gives the PS5's
 * installer the bytes as they arrive. See docs/SPECS.md, "Installing while a torrent downloads". */

/* Called over and over: starts the server on port, and the thread that gives the packages to the installer, once a
 * torrent has a package to install while it arrives. Until then nothing runs. */
void stream_tick(int port);

/* Hangs up on the installer and stops both. */
void stream_stop(void);

/* "streams":[{torrent, state, ready, size, got, total, code, error}] for /api/state. */
void stream_json(jb_t *b);

#endif /* STREAM_H */
