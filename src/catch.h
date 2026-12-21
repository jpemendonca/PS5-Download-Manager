#ifndef CATCH_H
#define CATCH_H

#include "json.h"

#include <stddef.h>

/* Opens the page of a failed (or paused) download in the PS5's browser and watches for the file's
 * link, which then becomes the download's own. Returns 0 with err set. */
int catch_start(int download, int port, char *err, size_t errn);

/* Stops watching. */
void catch_cancel(void);

/* Takes link n of the ones found. Returns 0 with err set. */
int catch_pick(int n, char *err, size_t errn);

/* "catch":{...} or "catch":null, for /api/state. */
void catch_json(jb_t *b);

/* 1 while it watches. */
int catch_is_active(void);

/* Stops watching and waits for it to end. */
void catch_stop(void);

/* Calls each(ctx, link) for every http(s) link that is whole inside bytes: plain, in UTF-16, or with
 * the slashes escaped as in JSON. */
void catch_links(const unsigned char *bytes, size_t len, void (*each)(void *ctx, const char *link), void *ctx);

/* How much link looks like the file the page leads to: 2 by its name, 1 by its place on the page's
 * own site, 0 not at all. */
int catch_score(const char *page, const char *link);

/* Notes that link was the file found on page. */
void catch_taken(const char *page, const char *link);

/* 1 when link, already in the browser before page opened, was found on that same page before. */
int catch_old_kept(const char *page, const char *link);

/* 1 when link is known, the link of a file, with its end written over by something else. */
int catch_damaged(const char *known, const char *link);

#endif /* CATCH_H */
