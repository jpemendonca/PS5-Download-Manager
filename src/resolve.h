#ifndef RESOLVE_H
#define RESOLVE_H

#include "http.h"

#include <stddef.h>

/* The link of the file itself, for the page links of the sites in docs/SPECS.md. Asks the site for its
 * page when that is the only way. Returns 0 for any other link, and when the page has no file. */
int resolve_link(const char *url, int insecure, const http_opts_t *opts, char *out, size_t n);

/* The same, without asking the site: for links that only need to be written another way. */
int resolve_rewrite(const char *url, char *out, size_t n);

/* The download button's link in a MediaFire page. Returns 1 if it is there. */
int resolve_mediafire_page(const char *html, char *out, size_t n);

#endif /* RESOLVE_H */
