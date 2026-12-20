#ifndef HTTP_H
#define HTTP_H

#include <stddef.h>

#define HTTP_URL_MAX 4096

typedef struct http_conn http_conn_t;
typedef struct http_sess http_sess_t;

/* What the user's browser sends with a link, "" for none */
typedef struct {
    char cookie[4096];
    char auth[2048];       /* the Authorization header's value */
    char referer[1024];
    char agent[256];
} http_opts_t;

/* What a GET answered */
typedef struct {
    int status;              /* the final HTTP status, 0 when there was no answer */
    long long length;        /* Content-Length, -1 when not sent */
    long long range_start;   /* from Content-Range, -1 when not sent */
    long long range_total;   /* from Content-Range, -1 when not sent or "*" */
    char etag[128];
    char last_modified[64];
    char filename[256];      /* from Content-Disposition, "" when not sent */
    int page;                /* it is a web page, not a file */
    int typed;               /* the server said what kind of content it is */
    int cert_error;          /* the server's certificate was not trusted */
    char error[192];         /* why it failed, without the URL */
} http_info_t;

/* Starts the HTTP library and loads the embedded root certificates (PS5). Returns 1 on success. */
int http_init(void);

/* How many root certificates were loaded, or -1 when loading them failed. */
int http_roots_loaded(void);

/* Sends a GET to url, following redirects; final_url gets where it ended. start < 0 sends no Range
 * header; end < 0 asks from start to the end. insecure accepts any certificate. opts (NULL for none)
 * belong to the link site: its cookie and auth are sent to that link's own host only. Returns an open
 * response when the status is 2xx, otherwise NULL with info->status and info->error set. */
http_conn_t *http_get(const char *url, long long start, long long end, int insecure, const http_opts_t *opts,
                      const char *site, http_info_t *info, char *final_url, size_t final_n);

/* One request to an API, without redirects: method, whether any certificate is accepted, the Authorization value (NULL for none), and a body
 * of type (NULL for none). out gets the answer's body, cut at n - 1 bytes, whatever the status. Returns 1
 * when there was an answer, with *status set; 0 with err set when there was none. */
int http_call(const char *method, const char *url, int insecure, const char *auth, const char *type, const char *body, size_t body_len,
              char *out, size_t n, int *status, char *err, size_t errn);

/* 1 when both links have the same host and port, and b is not plain HTTP for an HTTPS a. */
int http_same_site(const char *a, const char *b);

/* 1 when no field holds a control character, which could forge another header. */
int http_opts_ok(const http_opts_t *opts);

/* Reads body bytes. Returns how many, 0 at the end of the body, or -1 on an error. */
int http_read(http_conn_t *c, void *buf, size_t n);

/* From another thread: makes a blocked http_read return. */
void http_abort(http_conn_t *c);

/* Creates a reusable HTTP/HTTPS keep-alive session owned by one worker thread. */
http_sess_t *http_sess_new(void);

/* Closes and frees a reusable session and any cached connection. */
void http_sess_free(http_sess_t *s);

/* Like http_get, but tries to reuse the keep-alive connection in s (NULL disables reuse). */
http_conn_t *http_get_reuse(http_sess_t *s, const char *url, long long start, long long end, int insecure,
                            const http_opts_t *opts, const char *site, http_info_t *info, char *final_url,
                            size_t final_n);

/* Closes the response; keeps the underlying socket in s when reusable is 1 and EOF was reached cleanly. */
void http_close_reuse(http_conn_t *c, int reusable);

/* Closes the response. */
void http_close(http_conn_t *c);

/* Logs how much of the library's memory pools has been used at most (PS5). */
void http_log_pools(void);

/* 1 when the first bytes of a body are those of a web page. */
int http_looks_like_page(const char *body, size_t len);

/* Copies header `name` (case-insensitive) from a raw header block. Returns 1 if found. */
int http_header(const char *headers, size_t len, const char *name, char *out, size_t n);

/* Parses "bytes a-b/total" (a star for the range or the total). Unknown parts are -1. Returns 1 on success. */
int http_content_range(const char *value, long long *start, long long *end, long long *total);

/* Resolves a Location header against the URL that sent it. Returns 1 on success. */
int http_url_resolve(const char *base, const char *location, char *out, size_t n);

/* The URL without its query and fragment, safe to log. */
void http_url_for_log(const char *url, char *out, size_t n);

/* The file name in a Content-Disposition value (filename* first). Returns 1 if there is one. */
int http_disposition_name(const char *value, char *out, size_t n);

/* The last path segment of url, percent-decoded. Returns 1 if it is not empty. */
int http_url_name(const char *url, char *out, size_t n);

#endif /* HTTP_H */
