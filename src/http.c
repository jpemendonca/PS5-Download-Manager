#include "http.h"
#include "log.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define MAX_HOPS    10
#define USER_AGENT  "PS5-Download-Manager"
#define HDR_MAX     (64 * 1024)

/* ---------------------------------------------------------------- parsing (both builds) */

int http_header(const char *headers, size_t len, const char *name, char *out, size_t n)
{
    size_t nlen = strlen(name), i = 0;
    if (n == 0) return 0;
    out[0] = 0;
    while (i < len) {
        size_t end = i;
        while (end < len && headers[end] != '\n') end++;
        if (end - i > nlen && strncasecmp(headers + i, name, nlen) == 0 && headers[i + nlen] == ':') {
            size_t v = i + nlen + 1, e = end;
            while (v < e && (headers[v] == ' ' || headers[v] == '\t')) v++;
            while (e > v && (headers[e - 1] == '\r' || headers[e - 1] == ' ' || headers[e - 1] == '\t')) e--;
            size_t k = e - v < n - 1 ? e - v : n - 1;
            memcpy(out, headers + v, k);
            out[k] = 0;
            return 1;
        }
        i = end + 1;
    }
    return 0;
}

int http_content_range(const char *value, long long *start, long long *end, long long *total)
{
    const char *p = value;
    char *q;
    *start = *end = *total = -1;
    while (*p == ' ') p++;
    if (strncasecmp(p, "bytes", 5) != 0) return 0;
    p += 5;
    while (*p == ' ') p++;
    if (*p == '*') {
        p++;
    } else {
        if (!isdigit((unsigned char)*p)) return 0;
        *start = strtoll(p, &q, 10);
        if (*q != '-' || !isdigit((unsigned char)q[1])) return 0;
        *end = strtoll(q + 1, &q, 10);
        p = q;
        if (*end < *start) return 0;
    }
    if (*p != '/') return 0;
    p++;
    if (*p == '*') return *start >= 0;
    if (!isdigit((unsigned char)*p)) return 0;
    *total = strtoll(p, &q, 10);
    return 1;
}

/* Length of "scheme://host[:port]", or 0 when url has no scheme */
static size_t origin_len(const char *url)
{
    const char *s = strstr(url, "://");
    if (!s || s == url) return 0;
    for (const char *c = url; c < s; c++)
        if (!isalpha((unsigned char)*c)) return 0;
    s += 3;
    return (size_t)(s - url) + strcspn(s, "/?#");
}

int http_url_resolve(const char *base, const char *location, char *out, size_t n)
{
    size_t olen = origin_len(base);
    int k;
    if (origin_len(location) > 0) {
        k = snprintf(out, n, "%s", location);
    } else if (olen == 0) {
        return 0;
    } else if (location[0] == '/' && location[1] == '/') {
        k = snprintf(out, n, "%.*s%s", (int)(strstr(base, "://") - base + 1), base, location);
    } else if (location[0] == '/') {
        k = snprintf(out, n, "%.*s%s", (int)olen, base, location);
    } else {
        size_t path_end = olen + strcspn(base + olen, "?#"), dir_end = olen;
        for (size_t i = olen; i < path_end; i++)
            if (base[i] == '/') dir_end = i + 1;
        if (dir_end == olen) k = snprintf(out, n, "%.*s/%s", (int)olen, base, location);
        else k = snprintf(out, n, "%.*s%s", (int)dir_end, base, location);
    }
    return k > 0 && (size_t)k < n;
}

void http_url_for_log(const char *url, char *out, size_t n)
{
    size_t k = strcspn(url, "?#");
    if (n) snprintf(out, n, "%.*s%s", (int)k, url, url[k] ? " (+query)" : "");
}

/* strcasestr, which is not in every libc */
static const char *find_ci(const char *s, const char *word)
{
    size_t n = strlen(word);
    for (; *s; s++)
        if (strncasecmp(s, word, n) == 0) return s;
    return NULL;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decodes in[0..len) into out */
static void pct_decode(const char *in, size_t len, char *out, size_t n)
{
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < n; i++) {
        if (in[i] == '%' && i + 2 < len && hexval(in[i + 1]) >= 0 && hexval(in[i + 2]) >= 0) {
            out[o++] = (char)(hexval(in[i + 1]) * 16 + hexval(in[i + 2]));
            i += 2;
        } else {
            out[o++] = in[i];
        }
    }
    if (n) out[o] = 0;
}

int http_disposition_name(const char *value, char *out, size_t n)
{
    const char *p;
    out[0] = 0;
    /* filename*=UTF-8''name%20here */
    for (p = value; (p = find_ci(p, "filename*=")) != NULL; p++) {
        const char *v = p + 10, *q = strstr(v, "''");
        if (!q) break;
        q += 2;
        size_t len = strcspn(q, "; \t");
        pct_decode(q, len, out, n);
        if (out[0]) return 1;
    }
    for (p = value; (p = find_ci(p, "filename=")) != NULL; p++) {
        if (p > value && p[-1] == '*') continue;
        const char *v = p + 9;
        size_t o = 0;
        if (*v == '"') {
            for (v++; *v && *v != '"' && o + 1 < n; v++) {
                if (*v == '\\' && v[1]) v++;
                out[o++] = *v;
            }
        } else {
            size_t len = strcspn(v, "; \t");
            for (size_t i = 0; i < len && o + 1 < n; i++) out[o++] = v[i];
        }
        out[o] = 0;
        if (out[0]) return 1;
    }
    return 0;
}

int http_url_name(const char *url, char *out, size_t n)
{
    size_t o = origin_len(url);
    size_t end = o + strcspn(url + o, "?#"), start = end;
    while (start > o && url[start - 1] != '/') start--;
    pct_decode(url + start, end - start, out, n);
    return out[0] != 0;
}

/* The scheme, host and port of a URL, for errors and logs */
static void url_host(const char *url, char *out, size_t n)
{
    const char *s = strstr(url, "://");
    s = s ? s + 3 : url;
    snprintf(out, n, "%.*s", (int)strcspn(s, "/?#"), s);
}

int http_same_site(const char *a, const char *b)
{
    size_t la = origin_len(a), lb = origin_len(b);
    const char *ha = strstr(a, "://"), *hb = strstr(b, "://");
    if (!la || !lb) return 0;
    if (!strncasecmp(a, "https:", 6) && strncasecmp(b, "https:", 6)) return 0;
    la -= (size_t)(ha + 3 - a);
    lb -= (size_t)(hb + 3 - b);
    return la > 0 && la == lb && !strncasecmp(ha + 3, hb + 3, la);
}

static int plain_text(const char *s)
{
    for (; *s; s++)
        if ((unsigned char)*s < ' ' || *s == 127) return 0;
    return 1;
}

int http_opts_ok(const http_opts_t *o)
{
    return plain_text(o->cookie) && plain_text(o->auth) && plain_text(o->referer) && plain_text(o->agent);
}

/* The headers of one request */
typedef struct {
    const char *agent, *cookie, *auth;   /* the last two NULL when not sent */
    char referer[1024];                  /* "" when not sent */
    const char *method;                  /* NULL for GET */
    const char *type, *body;             /* Content-Type and body, NULL for none */
    size_t body_len;
} sent_t;

/* What of opts goes to url: a redirect to another host gets no cookie and no login, and only the
 * site of the referring page, as in a browser */
static void pick_headers(const http_opts_t *opts, const char *site, const char *url, sent_t *h)
{
    memset(h, 0, sizeof(*h));
    h->agent = USER_AGENT;
    if (!opts) return;
    int own = site && http_same_site(site, url);
    if (opts->agent[0]) h->agent = opts->agent;
    if (own && opts->cookie[0]) h->cookie = opts->cookie;
    if (own && opts->auth[0]) h->auth = opts->auth;
    if (!opts->referer[0]) return;
    if (own) snprintf(h->referer, sizeof(h->referer), "%s", opts->referer);
    else if (origin_len(opts->referer)) snprintf(h->referer, sizeof(h->referer), "%.*s/", (int)origin_len(opts->referer), opts->referer);
}

int http_looks_like_page(const char *body, size_t len)
{
    size_t i = len >= 3 && !memcmp(body, "\xef\xbb\xbf", 3) ? 3 : 0;
    while (i < len && isspace((unsigned char)body[i])) i++;
    return (len - i >= 14 && !strncasecmp(body + i, "<!doctype html", 14)) || (len - i >= 5 && !strncasecmp(body + i, "<html", 5));
}

static int is_html_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    return dot && (!strcasecmp(dot, ".html") || !strcasecmp(dot, ".htm"));
}

/* A web page: HTML, unless it is sent as a file with another kind of name (some download scripts
 * forget to say the type and their server fills in HTML) */
static void read_kind(const char *hdrs, size_t len, http_info_t *info)
{
    char type[128], v[512], name[256] = "";
    info->typed = http_header(hdrs, len, "Content-Type", type, sizeof(type)) && type[0];
    if (!info->typed || (strncasecmp(type, "text/html", 9) && strncasecmp(type, "application/xhtml", 17))) return;
    if (http_header(hdrs, len, "Content-Disposition", v, sizeof(v))) http_disposition_name(v, name, sizeof(name));
    info->page = !name[0] || is_html_name(name);
}

/* Fills info from a 2xx response's headers */
static void read_info(const char *hdrs, size_t len, http_info_t *info)
{
    char v[512];
    if (http_header(hdrs, len, "Content-Length", v, sizeof(v))) info->length = strtoll(v, NULL, 10);
    if (http_header(hdrs, len, "Content-Range", v, sizeof(v))) {
        long long s, e, t;
        if (http_content_range(v, &s, &e, &t)) {
            info->range_start = s;
            info->range_total = t;
        }
    }
    read_kind(hdrs, len, info);
    http_header(hdrs, len, "ETag", info->etag, sizeof(info->etag));
    http_header(hdrs, len, "Last-Modified", info->last_modified, sizeof(info->last_modified));
    if (http_header(hdrs, len, "Content-Disposition", v, sizeof(v)))
        http_disposition_name(v, info->filename, sizeof(info->filename));
}

#define REUSE_SESS_FAILS   3
#define REUSE_GLOBAL_FAILS 16

static long long g_reuse_ok, g_reuse_fresh, g_reuse_fallbacks;
static int g_reuse_fails, g_reuse_disabled;

static void url_origin(const char *url, char *out, size_t n)
{
    const char *p = strstr(url, "://");
    if (!p) {
        out[0] = 0;
        return;
    }
    p += 3;
    size_t len = (size_t)(p - url) + strcspn(p, "/?#");
    if (len >= n) len = n - 1;
    memcpy(out, url, len);
    out[len] = 0;
}

static int header_says_close(const char *hdrs, size_t len)
{
    char v[128];
    if (!http_header(hdrs, len, "Connection", v, sizeof(v))) return 0;
    for (char *p = v; *p; p++) {
        if (!strncasecmp(p, "close", 5) && (p == v || p[-1] == ' ' || p[-1] == ',' || p[-1] == '\t') &&
            (p[5] == 0 || p[5] == ' ' || p[5] == ',' || p[5] == '\t'))
            return 1;
    }
    return 0;
}

static void reuse_record_fallback(int *sess_fails, int *sess_no_reuse, const char *err)
{
    int sf = ++(*sess_fails);
    int gf = __atomic_add_fetch(&g_reuse_fails, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&g_reuse_fallbacks, 1, __ATOMIC_RELAXED);
    if (gf <= 5) log_line("http: keep-alive reuse failed (%s), fresh retry succeeded (fallback %d)", err, gf);
    if (sf >= REUSE_SESS_FAILS) *sess_no_reuse = 1;
    if (gf >= REUSE_GLOBAL_FAILS && !__atomic_exchange_n(&g_reuse_disabled, 1, __ATOMIC_RELAXED))
        log_line("http: keep-alive reuse disabled after %d fallbacks; using fresh connections", gf);
}

/* ---------------------------------------------------------------- PS5: libSceHttp */

#ifdef __PROSPERO__

#include "certs_pem.h"  /* generated from assets/certs/mozilla-roots.pem by tools/embed_web.py */

int sceNetInit(void);
int sceNetPoolCreate(const char *name, int size, int flags);
int sceSslInit(size_t pool_size);
int sceHttpInit(int net_pool, int ssl_ctx, size_t pool_size);
int sceHttpCreateTemplate(int http_ctx, const char *user_agent, int http_ver, int auto_proxy);
int sceHttpDeleteTemplate(int tmpl);
int sceHttpCreateConnectionWithURL(int tmpl, const char *url, int keepalive);
int sceHttpDeleteConnection(int conn);
int sceHttpCreateRequestWithURL2(int conn, const char *method, const char *url, uint64_t content_length);
int sceHttpDeleteRequest(int req);
int sceHttpSetCookieEnabled(int id, int enable);
int sceHttpAbortRequest(int req);
int sceHttpAddRequestHeader(int id, const char *name, const char *value, uint32_t mode);
int sceHttpSendRequest(int req, const void *data, size_t size);
int sceHttpGetStatusCode(int req, int *status);
int sceHttpGetAllResponseHeaders(int req, char **headers, size_t *size);
int sceHttpReadData(int req, void *data, size_t size);
int sceHttpSetAutoRedirect(int id, int enable);
int sceHttpSetConnectTimeOut(int id, uint32_t usec);
int sceHttpSetRecvTimeOut(int id, uint32_t usec);
int sceHttpSetSendTimeOut(int id, uint32_t usec);
int sceHttpSetResolveTimeOut(int id, uint32_t usec);
int sceHttpSetResponseHeaderMaxSize(int id, size_t size);
int sceHttpsGetSslError(int req, int *err, uint32_t *detail);
typedef int (*https_cb_t)(int ssl_ctx, unsigned int verify_err, void *const certs[], int cert_num, void *arg);
int sceHttpsSetSslCallback(int id, https_cb_t cb, void *arg);
typedef struct {
    const char *ptr;
    size_t size;
} ssl_data_t;
int sceHttpsLoadCert(int http_ctx, int ca_num, const ssl_data_t **ca_list, const ssl_data_t *cert,
                     const ssl_data_t *key);
typedef struct {
    void **certs;
    int num;
    char pad[32];
} ca_list_t;
int sceHttpsGetCaList(int http_ctx, ca_list_t *list);
/* Three size_t and an int in the PS4 SDK; padded in case the PS5 struct grew */
typedef struct {
    size_t pool_size, max_inuse, cur_inuse;
    int32_t reserved;
    char pad[64];
} pool_stats_t;
int sceHttpGetMemoryPoolStats(int http_ctx, pool_stats_t *st);
int sceSslGetMemoryPoolStats(int ssl_ctx, pool_stats_t *st);
int sceHttpsFreeCaList(int http_ctx, ca_list_t *list);

/* Never sceHttpsDisableOption: on the console it does not return and takes the process with it
 * (PS5 13.60, spike, 1 Dec). Skipping verification is an SSL callback that accepts. */

#include <sys/socket.h>

#define HTTP_VER_1_1      2
#define HEADER_OVERWRITE  0
#define NET_POOL   (256 * 1024)
/* The SSL pool used about 75 KB per connection (16 connections: 1.2 MB, PS5, 1 Dec); 64 need about 5 MB */
#define SSL_POOL   (16 * 1024 * 1024)
#define HTTP_POOL  (8 * 1024 * 1024)

struct http_sess {
    int tmpl, conn;
    int insecure, has_cookie;
    char origin[288];
    char agent[256];
    int reuse_fails, no_reuse;
};

struct http_conn {
    http_sess_t *sess;
    int reused;
    volatile int aborted;
    int tmpl, conn, req;
    int status;
    const char *hdrs;
    size_t hdr_len;
};

static int g_http_ctx = -1;
static int g_ssl_ctx = -1;
static int g_roots = -1;
static int g_roots_der_tried;
static pthread_mutex_t g_roots_lock = PTHREAD_MUTEX_INITIALIZER;

/* The receive buffer each connection asks for. The PS5 gives 64 KB, which held a connection near
 * 1 MB/s from a far server (PS5 13.60, 1 Dec), and grants at most 512 KB (ps5-patchdl
 * issue 17, 13.60, Oct). */
#define RCVBUF_WANT  (512 * 1024)

static int g_rcvbuf_logs;
static pthread_mutex_t g_scan_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_scan_epoch;

/* libSceHttp opens its sockets itself and how to reach them before connect is not known, so the
 * connected TCP sockets of this process get the larger buffer right after the request is sent.
 * Only the receive buffer of our own sockets is touched, and only upwards. */
static void raise_rcvbuf(void)
{
    /* Requests already sent before another scan starts share its result.
     * A socket connected during a scan still gets a subsequent full pass. */
    unsigned epoch = __atomic_load_n(&g_scan_epoch, __ATOMIC_ACQUIRE);
    pthread_mutex_lock(&g_scan_lock);
    if (epoch != __atomic_load_n(&g_scan_epoch, __ATOMIC_RELAXED)) {
        pthread_mutex_unlock(&g_scan_lock);
        return;
    }
    __atomic_add_fetch(&g_scan_epoch, 1, __ATOMIC_RELEASE);
    int found = 0, raised = 0, before = 0, after = 0;
    for (int fd = 3; fd < 1024; fd++) {
        int type = 0, cur = 0;
        socklen_t len = sizeof(type);
        struct sockaddr_storage peer;
        socklen_t plen = sizeof(peer);
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0 || type != SOCK_STREAM) continue;
        if (getpeername(fd, (struct sockaddr *)&peer, &plen) != 0) continue;
        found++;
        len = sizeof(cur);
        if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &cur, &len) != 0 || cur >= RCVBUF_WANT) continue;
        int want = RCVBUF_WANT;
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want));
        int now = 0;
        len = sizeof(now);
        getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &now, &len);
        if (now > cur) raised++;
        before = cur;
        after = now;
    }
    int report = g_rcvbuf_logs < 4;
    if (report) g_rcvbuf_logs++;
    pthread_mutex_unlock(&g_scan_lock);
    if (report) {
        log_line("http: receive buffers: %d connected socket(s), %d raised (last %d KB -> %d KB)", found, raised,
                 before / 1024, after / 1024);
    }
}

static int accept_any(int ssl_ctx, unsigned int verify_err, void *const certs[], int cert_num, void *arg)
{
    (void)ssl_ctx;
    (void)verify_err;
    (void)certs;
    (void)cert_num;
    (void)arg;
    return 0;
}

/* The certificates of the embedded PEM bundle, as PEM blocks or decoded to DER */
typedef struct {
    ssl_data_t *items;
    const ssl_data_t **ptrs;
    char *pool;
    int count;
} cert_set_t;

static int b64(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int cert_set_build(cert_set_t *s, int der)
{
    static const char begin[] = "-----BEGIN CERTIFICATE-----", end_mark[] = "-----END CERTIFICATE-----";
    const char *p = CERTS_PEM;
    int count = 0;
    for (const char *q = p; (q = strstr(q, begin)) != NULL; q++) count++;
    memset(s, 0, sizeof(*s));
    s->items = calloc((size_t)count, sizeof(*s->items));
    s->ptrs = calloc((size_t)count, sizeof(*s->ptrs));
    s->pool = malloc(CERTS_PEM_LEN + (size_t)count + 1);
    if (!s->items || !s->ptrs || !s->pool) return 0;
    char *o = s->pool;
    for (const char *b; (b = strstr(p, begin)) != NULL && s->count < count;) {
        const char *e = strstr(b, end_mark);
        if (!e) break;
        e += sizeof(end_mark) - 1;
        ssl_data_t *it = &s->items[s->count];
        it->ptr = o;
        if (!der) {
            memcpy(o, b, (size_t)(e - b));
            o += e - b;
            *o++ = '\n';
            it->size = (size_t)(o - it->ptr);
            *o++ = 0;
        } else {
            unsigned acc = 0;
            int bits = 0;
            for (const char *c = b + sizeof(begin) - 1; c < e - (sizeof(end_mark) - 1); c++) {
                int v = b64(*c);
                if (v < 0) continue;
                acc = (acc << 6) | (unsigned)v;
                bits += 6;
                if (bits >= 8) {
                    bits -= 8;
                    *o++ = (char)((acc >> bits) & 0xFF);
                }
            }
            it->size = (size_t)(o - it->ptr);
        }
        s->ptrs[s->count] = it;
        s->count++;
        p = e;
    }
    return s->count > 0;
}

static void cert_set_free(cert_set_t *s)
{
    free(s->items);
    free(s->ptrs);
    free(s->pool);
}

static int ca_list_count(void)
{
    ca_list_t list;
    memset(&list, 0, sizeof(list));
    if (sceHttpsGetCaList(g_http_ctx, &list) != 0) return -1;
    int n = list.num;
    sceHttpsFreeCaList(g_http_ctx, &list);
    return n;
}

/* Loads the roots as PEM or DER: all at once, or one by one when that is refused. Returns how many. */
static int load_roots(int der)
{
    cert_set_t s;
    const char *fmt = der ? "DER" : "PEM";
    if (!cert_set_build(&s, der)) {
        log_line("http: could not prepare the %s roots", fmt);
        cert_set_free(&s);
        return 0;
    }
    int r = sceHttpsLoadCert(g_http_ctx, s.count, s.ptrs, NULL, NULL);
    int loaded = 0;
    if (r == 0) {
        loaded = s.count;
        log_line("http: %d roots loaded as %s in one call", s.count, fmt);
    } else {
        int first_err = 0;
        for (int i = 0; i < s.count; i++) {
            int ri = sceHttpsLoadCert(g_http_ctx, 1, &s.ptrs[i], NULL, NULL);
            if (ri == 0) loaded++;
            else if (!first_err) first_err = ri;
        }
        log_line("http: loading the %d %s roots in one call failed (0x%08x); one by one: %d loaded, first error 0x%08x",
                 s.count, fmt, (unsigned)r, loaded, (unsigned)first_err);
    }
    log_line("http: the library now lists %d CA certificate(s)", ca_list_count());
    cert_set_free(&s);
    return loaded;
}

int http_init(void)
{
    int r = sceNetInit();
    if (r < 0) log_line("http: sceNetInit 0x%08x", (unsigned)r);
    int net = sceNetPoolCreate("ps5dm", NET_POOL, 0);
    if (net < 0) {
        log_line("http: sceNetPoolCreate failed 0x%08x", (unsigned)net);
        return 0;
    }
    g_ssl_ctx = sceSslInit(SSL_POOL);
    if (g_ssl_ctx < 0) {
        log_line("http: sceSslInit(%d MB) failed 0x%08x, trying 4 MB", SSL_POOL >> 20, (unsigned)g_ssl_ctx);
        g_ssl_ctx = sceSslInit(4 * 1024 * 1024);
    }
    if (g_ssl_ctx < 0) {
        log_line("http: sceSslInit failed 0x%08x", (unsigned)g_ssl_ctx);
        return 0;
    }
    g_http_ctx = sceHttpInit(net, g_ssl_ctx, HTTP_POOL);
    if (g_http_ctx < 0) {
        log_line("http: sceHttpInit failed 0x%08x", (unsigned)g_http_ctx);
        return 0;
    }
    log_line("http: library ready (context %d); system CA list: %d", g_http_ctx, ca_list_count());
    int n = load_roots(0);
    if (n == 0) {
        n = load_roots(1);
        g_roots_der_tried = 1;
    }
    g_roots = n > 0 ? n : -1;
    return 1;
}

int http_roots_loaded(void)
{
    return g_roots;
}

void http_log_pools(void)
{
    pool_stats_t h, s;
    memset(&h, 0, sizeof(h));
    memset(&s, 0, sizeof(s));
    sceHttpGetMemoryPoolStats(g_http_ctx, &h);
    sceSslGetMemoryPoolStats(g_ssl_ctx, &s);
    log_line("http: pools used at most: http %zu of %zu KB, ssl %zu of %zu KB", h.max_inuse / 1024, h.pool_size / 1024,
             s.max_inuse / 1024, s.pool_size / 1024);
    log_line("http: connections: %lld reused, %lld fresh, %lld fallback(s)%s",
             __atomic_load_n(&g_reuse_ok, __ATOMIC_RELAXED),
             __atomic_load_n(&g_reuse_fresh, __ATOMIC_RELAXED),
             __atomic_load_n(&g_reuse_fallbacks, __ATOMIC_RELAXED),
             __atomic_load_n(&g_reuse_disabled, __ATOMIC_RELAXED) ? " (reuse disabled)" : "");
}

static void sess_close_conn(http_sess_t *s)
{
    if (s->conn >= 0) {
        sceHttpDeleteConnection(s->conn);
        s->conn = -1;
    }
    if (s->tmpl >= 0) {
        sceHttpDeleteTemplate(s->tmpl);
        s->tmpl = -1;
    }
    s->origin[0] = 0;
}

http_sess_t *http_sess_new(void)
{
    http_sess_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->tmpl = s->conn = -1;
    return s;
}

void http_sess_free(http_sess_t *s)
{
    if (!s) return;
    sess_close_conn(s);
    free(s);
}

static void conn_free(http_conn_t *c, int keep)
{
    if (c->req >= 0) sceHttpDeleteRequest(c->req);
    if (c->sess) {
        if (!keep) sess_close_conn(c->sess);
    } else {
        if (c->conn >= 0) sceHttpDeleteConnection(c->conn);
        if (c->tmpl >= 0) sceHttpDeleteTemplate(c->tmpl);
    }
    free(c);
}

/* One request, no redirects. NULL when there was no answer (info->error says why). */
static http_conn_t *open_once(http_sess_t *s, const char *url, const char *range, int insecure, const sent_t *h, http_info_t *info)
{
    char host[256], origin[288];
    int use_sess = s && !s->no_reuse && !__atomic_load_n(&g_reuse_disabled, __ATOMIC_RELAXED) && !h->method;
    url_host(url, host, sizeof(host));
    url_origin(url, origin, sizeof(origin));

    for (int attempt = 0; attempt < 2; attempt++) {
        http_conn_t *c = calloc(1, sizeof(*c));
        int r, reused = 0;
        if (!c) {
            snprintf(info->error, sizeof(info->error), "out of memory");
            return NULL;
        }
        c->sess = use_sess ? s : NULL;
        c->tmpl = c->conn = c->req = -1;
        if (use_sess && s->conn >= 0) {
            int same = !strcmp(s->origin, origin) && s->insecure == insecure && s->has_cookie == (h->cookie != NULL) &&
                       !strcmp(s->agent, h->agent);
            if (same) {
                c->tmpl = s->tmpl;
                c->conn = s->conn;
                reused = 1;
            } else {
                sess_close_conn(s);
            }
        }
        if (!reused) {
            int tmpl = sceHttpCreateTemplate(g_http_ctx, h->agent, HTTP_VER_1_1, 0);
            if (tmpl < 0) {
                snprintf(info->error, sizeof(info->error), "the HTTP library refused a new request (0x%08x)", (unsigned)tmpl);
                free(c);
                return NULL;
            }
            sceHttpSetResolveTimeOut(tmpl, 15 * 1000000);
            sceHttpSetConnectTimeOut(tmpl, 20 * 1000000);
            sceHttpSetSendTimeOut(tmpl, 20 * 1000000);
            sceHttpSetRecvTimeOut(tmpl, 30 * 1000000);
            sceHttpSetAutoRedirect(tmpl, 0);
            /* GitHub's answers were "header too large" (0x80431073) with the default (PS5, spike, 1 Dec) */
            sceHttpSetResponseHeaderMaxSize(tmpl, HDR_MAX);
            if (h->cookie) sceHttpSetCookieEnabled(tmpl, 0);  /* the given cookie, not the library's own */
            if (insecure) sceHttpsSetSslCallback(tmpl, accept_any, NULL);
            int conn = sceHttpCreateConnectionWithURL(tmpl, url, 1);
            if (conn < 0) {
                snprintf(info->error, sizeof(info->error), "bad URL or no connection slot (0x%08x)", (unsigned)conn);
                sceHttpDeleteTemplate(tmpl);
                free(c);
                return NULL;
            }
            c->tmpl = tmpl;
            c->conn = conn;
            if (use_sess) {
                s->tmpl = tmpl;
                s->conn = conn;
                s->insecure = insecure;
                s->has_cookie = h->cookie != NULL;
                snprintf(s->origin, sizeof(s->origin), "%s", origin);
                snprintf(s->agent, sizeof(s->agent), "%s", h->agent);
            }
        }
        c->reused = reused;
        c->req = sceHttpCreateRequestWithURL2(c->conn, h->method ? h->method : "GET", url, h->body ? h->body_len : 0);
        if (c->req < 0) {
            snprintf(info->error, sizeof(info->error), "the HTTP library refused the request (0x%08x)", (unsigned)c->req);
            conn_free(c, 0);
            if (reused && attempt == 0) continue;
            return NULL;
        }
        if (range) sceHttpAddRequestHeader(c->req, "Range", range, HEADER_OVERWRITE);
        if (h->cookie) sceHttpAddRequestHeader(c->req, "Cookie", h->cookie, HEADER_OVERWRITE);
        if (h->auth) sceHttpAddRequestHeader(c->req, "Authorization", h->auth, HEADER_OVERWRITE);
        if (h->referer[0]) sceHttpAddRequestHeader(c->req, "Referer", h->referer, HEADER_OVERWRITE);
        if (h->type) sceHttpAddRequestHeader(c->req, "Content-Type", h->type, HEADER_OVERWRITE);
        r = sceHttpSendRequest(c->req, h->body, h->body ? h->body_len : 0);
        if (r < 0) {
            int ssl_err = 0;
            uint32_t detail = 0;
            int aborted = c->aborted;
            if (sceHttpsGetSslError(c->req, &ssl_err, &detail) == 0 && (ssl_err || detail)) {
                info->cert_error = (detail & 0x3E) != 0;
                snprintf(info->error, sizeof(info->error), "%s: %s (ssl 0x%08x, detail 0x%x)", host,
                         info->cert_error ? "certificate not trusted" : "secure connection failed", (unsigned)ssl_err,
                         (unsigned)detail);
            } else {
                snprintf(info->error, sizeof(info->error), "%s: no answer (0x%08x)", host, (unsigned)r);
            }
            conn_free(c, 0);
            if (reused && attempt == 0 && !aborted) continue;
            return NULL;
        }
        if (!reused) raise_rcvbuf();
        r = sceHttpGetStatusCode(c->req, &c->status);
        if (r < 0) {
            int aborted = c->aborted;
            snprintf(info->error, sizeof(info->error), "%s: bad answer (0x%08x)", host, (unsigned)r);
            conn_free(c, 0);
            if (reused && attempt == 0 && !aborted) continue;
            return NULL;
        }
        char *got = NULL;
        size_t got_len = 0;
        if (sceHttpGetAllResponseHeaders(c->req, &got, &got_len) == 0 && got) {
            c->hdrs = got;
            c->hdr_len = got_len;
        } else {
            c->hdrs = "";
            c->hdr_len = 0;
        }
        if (reused) __atomic_add_fetch(&g_reuse_ok, 1, __ATOMIC_RELAXED);
        else __atomic_add_fetch(&g_reuse_fresh, 1, __ATOMIC_RELAXED);
        if (attempt == 1 && use_sess) reuse_record_fallback(&s->reuse_fails, &s->no_reuse, info->error);
        return c;
    }
    return NULL;
}

int http_read(http_conn_t *c, void *buf, size_t n)
{
    int r = sceHttpReadData(c->req, buf, n);
    return r < 0 ? -1 : r;
}

void http_abort(http_conn_t *c)
{
    if (!c) return;
    c->aborted = 1;
    if (c->req >= 0) sceHttpAbortRequest(c->req);
}

void http_close_reuse(http_conn_t *c, int reusable)
{
    if (!c) return;
    int keep = reusable && c->sess && !c->aborted && !c->sess->no_reuse &&
               !__atomic_load_n(&g_reuse_disabled, __ATOMIC_RELAXED) &&
               (c->status == 200 || c->status == 206) && !header_says_close(c->hdrs, c->hdr_len);
    conn_free(c, keep);
}

void http_close(http_conn_t *c)
{
    http_close_reuse(c, 0);
}

/* A certificate failure with PEM roots loaded: the DER form is loaded once and the request retried */
static int retry_with_der(void)
{
    int again = 0;
    pthread_mutex_lock(&g_roots_lock);
    if (!g_roots_der_tried) {
        g_roots_der_tried = 1;
        log_line("http: a certificate was not trusted with the PEM roots; loading them as DER too");
        int n = load_roots(1);
        if (n > 0 && g_roots < 0) g_roots = n;
        again = n > 0;
    }
    pthread_mutex_unlock(&g_roots_lock);
    return again;
}

#else /* ---------------------------------------------------------------- host: plain sockets, HTTP only */

#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

struct http_sess {
    int fd;
    char origin[288];
    int reuse_fails, no_reuse;
};

struct http_conn {
    http_sess_t *sess;
    int reused;
    volatile int aborted;
    int fd;
    int status;
    char *buf;           /* headers, then the body bytes read with them */
    size_t hdr_len;      /* header block length in buf */
    const char *hdrs;
    size_t body_off, body_len;
    long long remaining; /* body bytes still to read, -1 until the server closes */
};

int http_init(void)
{
    return 1;
}

int http_roots_loaded(void)
{
    return 0;
}

void http_log_pools(void)
{
    log_line("http: connections: %lld reused, %lld fresh, %lld fallback(s)%s",
             __atomic_load_n(&g_reuse_ok, __ATOMIC_RELAXED),
             __atomic_load_n(&g_reuse_fresh, __ATOMIC_RELAXED),
             __atomic_load_n(&g_reuse_fallbacks, __ATOMIC_RELAXED),
             __atomic_load_n(&g_reuse_disabled, __ATOMIC_RELAXED) ? " (reuse disabled)" : "");
}

http_sess_t *http_sess_new(void)
{
    http_sess_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->fd = -1;
    return s;
}

void http_sess_free(http_sess_t *s)
{
    if (!s) return;
    if (s->fd >= 0) close(s->fd);
    free(s);
}

static void conn_free(http_conn_t *c, int keep)
{
    if (c->sess) {
        if (keep) c->sess->fd = c->fd;
        else {
            if (c->fd >= 0) close(c->fd);
            c->sess->fd = -1;
            c->sess->origin[0] = 0;
        }
    } else if (c->fd >= 0) {
        close(c->fd);
    }
    free(c->buf);
    free(c);
}

#define REQ_MAX  (HTTP_URL_MAX + sizeof(http_opts_t) + 512)

static http_conn_t *open_once(http_sess_t *s, const char *url, const char *range, int insecure, const sent_t *sent, http_info_t *info)
{
    char host[256], port[8] = "80", origin[288];
    (void)insecure;
    if (strncmp(url, "http://", 7) != 0) {
        snprintf(info->error, sizeof(info->error), "the PC build speaks plain HTTP only");
        return NULL;
    }
    url_origin(url, origin, sizeof(origin));
    const char *h = url + 7;
    size_t hl = strcspn(h, "/?#");
    const char *path = h + hl;
    snprintf(host, sizeof(host), "%.*s", (int)hl, h);
    char *colon = strchr(host, ':');
    if (colon) {
        snprintf(port, sizeof(port), "%s", colon + 1);
        *colon = 0;
    }
    int use_sess = s && !s->no_reuse && !__atomic_load_n(&g_reuse_disabled, __ATOMIC_RELAXED) && !sent->method;
    for (int attempt = 0; attempt < 2; attempt++) {
        int fd = -1, reused = 0;
        if (use_sess && s->fd >= 0) {
            if (!strcmp(s->origin, origin)) {
                fd = s->fd;
                reused = 1;
            } else {
                close(s->fd);
                s->fd = -1;
                s->origin[0] = 0;
            }
        }
        if (!reused) {
            struct addrinfo hints, *ai = NULL;
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;
            if (getaddrinfo(host, port, &hints, &ai) != 0 || !ai) {
                snprintf(info->error, sizeof(info->error), "%s: name not found", host);
                return NULL;
            }
            fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
            struct timeval tv = { 10, 0 };
            if (fd >= 0) setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            if (fd < 0 || connect(fd, ai->ai_addr, ai->ai_addrlen) != 0) {
                snprintf(info->error, sizeof(info->error), "%s: no connection (%s)", host, strerror(errno));
                if (fd >= 0) close(fd);
                freeaddrinfo(ai);
                return NULL;
            }
            freeaddrinfo(ai);
            if (use_sess) {
                s->fd = fd;
                snprintf(s->origin, sizeof(s->origin), "%s", origin);
            }
        }
        char *req = malloc(REQ_MAX);
        char body_hdr[200] = "";
        if (sent->body)
            snprintf(body_hdr, sizeof(body_hdr), "Content-Type: %s\r\nContent-Length: %zu\r\n", sent->type ? sent->type : "application/octet-stream",
                     sent->body_len);
        int n = !req ? -1 : snprintf(req, REQ_MAX, "%s %s%s HTTP/1.1\r\nHost: %.*s\r\nUser-Agent: %s\r\n%s%s%s%s%s%s%s%s%s%s%s%s%sConnection: %s\r\n\r\n",
                         sent->method ? sent->method : "GET", *path == '/' ? "" : "/", path, (int)hl, h, sent->agent, range ? "Range: " : "", range ? range : "",
                         range ? "\r\n" : "", sent->cookie ? "Cookie: " : "", sent->cookie ? sent->cookie : "", sent->cookie ? "\r\n" : "",
                         sent->auth ? "Authorization: " : "", sent->auth ? sent->auth : "", sent->auth ? "\r\n" : "",
                         sent->referer[0] ? "Referer: " : "", sent->referer, sent->referer[0] ? "\r\n" : "", body_hdr,
                         use_sess ? "keep-alive" : "close");
        int went = n > 0 && n < (int)REQ_MAX && send(fd, req, (size_t)n, MSG_NOSIGNAL) == n &&
                   (!sent->body || send(fd, sent->body, sent->body_len, MSG_NOSIGNAL) == (ssize_t)sent->body_len);
        free(req);
        if (!went) {
            snprintf(info->error, sizeof(info->error), "%s: send failed", host);
            close(fd);
            if (use_sess) {
                s->fd = -1;
                s->origin[0] = 0;
            }
            if (reused && attempt == 0) continue;
            return NULL;
        }
        http_conn_t *c = calloc(1, sizeof(*c));
        if (c) c->buf = malloc(HDR_MAX + 1);
        if (!c || !c->buf) {
            free(c);
            close(fd);
            if (use_sess) {
                s->fd = -1;
                s->origin[0] = 0;
            }
            snprintf(info->error, sizeof(info->error), "out of memory");
            return NULL;
        }
        c->sess = use_sess ? s : NULL;
        c->reused = reused;
        c->fd = fd;
        size_t got = 0;
        char *end = NULL;
        while (got < HDR_MAX) {
            ssize_t r = recv(fd, c->buf + got, HDR_MAX - got, 0);
            if (r <= 0) break;
            got += (size_t)r;
            c->buf[got] = 0;
            if ((end = strstr(c->buf, "\r\n\r\n")) != NULL) break;
        }
        if (!end || sscanf(c->buf, "HTTP/%*s %d", &c->status) != 1) {
            int aborted = c->aborted;
            snprintf(info->error, sizeof(info->error), "%s: %s", host, got ? "bad answer" : "connection closed");
            conn_free(c, 0);
            if (reused && attempt == 0 && !aborted) continue;
            return NULL;
        }
        c->hdrs = c->buf;
        c->hdr_len = (size_t)(end - c->buf) + 2;
        c->body_off = (size_t)(end - c->buf) + 4;
        c->body_len = got - c->body_off;
        char v[64];
        c->remaining = http_header(c->hdrs, c->hdr_len, "Content-Length", v, sizeof(v)) ? strtoll(v, NULL, 10) : -1;
        if (reused) __atomic_add_fetch(&g_reuse_ok, 1, __ATOMIC_RELAXED);
        else __atomic_add_fetch(&g_reuse_fresh, 1, __ATOMIC_RELAXED);
        if (attempt == 1 && use_sess) reuse_record_fallback(&s->reuse_fails, &s->no_reuse, info->error);
        return c;
    }
    return NULL;
}

int http_read(http_conn_t *c, void *buf, size_t n)
{
    if (c->remaining == 0) return 0;
    if (c->remaining > 0 && (long long)n > c->remaining) n = (size_t)c->remaining;
    size_t k;
    if (c->body_len > 0) {
        k = c->body_len < n ? c->body_len : n;
        memcpy(buf, c->buf + c->body_off, k);
        c->body_off += k;
        c->body_len -= k;
    } else {
        ssize_t r = recv(c->fd, buf, n, 0);
        if (r < 0) return -1;
        if (r == 0) return c->remaining > 0 ? -1 : 0;
        k = (size_t)r;
    }
    if (c->remaining > 0) c->remaining -= (long long)k;
    return (int)k;
}

void http_abort(http_conn_t *c)
{
    if (!c) return;
    c->aborted = 1;
    if (c->fd >= 0) shutdown(c->fd, SHUT_RDWR);
}

void http_close_reuse(http_conn_t *c, int reusable)
{
    if (!c) return;
    int keep = reusable && c->sess && !c->aborted && c->remaining == 0 && !c->sess->no_reuse &&
               !__atomic_load_n(&g_reuse_disabled, __ATOMIC_RELAXED) &&
               (c->status == 200 || c->status == 206) && !header_says_close(c->hdrs, c->hdr_len);
    conn_free(c, keep);
}

void http_close(http_conn_t *c)
{
    http_close_reuse(c, 0);
}

static int retry_with_der(void)
{
    return 0;
}

#endif

/* ---------------------------------------------------------------- redirects (both builds) */

static uint64_t url_hash(const char *s)
{
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211ULL;
    return h;
}

http_conn_t *http_get_reuse(http_sess_t *s, const char *url, long long start, long long end, int insecure,
                            const http_opts_t *opts, const char *site, http_info_t *info, char *final_url,
                            size_t final_n)
{
    char range[64], where[256];
    sent_t sent;
    char *cur = malloc(3 * HTTP_URL_MAX), *next = cur + HTTP_URL_MAX, *loc = next + HTTP_URL_MAX;
    http_conn_t *c = NULL;
    memset(info, 0, sizeof(*info));
    if (!cur) {
        snprintf(info->error, sizeof(info->error), "out of memory");
        return NULL;
    }
    info->length = info->range_start = info->range_total = -1;
    if (start >= 0) {
        if (end >= 0) snprintf(range, sizeof(range), "bytes=%lld-%lld", start, end);
        else snprintf(range, sizeof(range), "bytes=%lld-", start);
    }
    snprintf(cur, HTTP_URL_MAX, "%s", url);
    /* The addresses of this chain: one that comes back answers the same again, and only spent the hops
     * while a link of an open page was looked for (PS5, 17 Dec) */
    uint64_t seen[MAX_HOPS + 2];
    int nseen = 0;
    seen[nseen++] = url_hash(cur);
    int retried = 0, hop = 0;
    for (;;) {
        if (hop++ > MAX_HOPS) {
            snprintf(info->error, sizeof(info->error), "more than %d redirects", MAX_HOPS);
            break;
        }
        pick_headers(opts, site, cur, &sent);
        c = open_once(s, cur, start >= 0 ? range : NULL, insecure, &sent, info);
        if (!c) {
            if (info->cert_error && !insecure && !retried && retry_with_der()) {
                retried = 1;
                hop--;
                memset(info->error, 0, sizeof(info->error));
                info->cert_error = 0;
                continue;
            }
            break;
        }
        info->status = c->status;
        if (c->status >= 300 && c->status < 400 && http_header(c->hdrs, c->hdr_len, "Location", loc, HTTP_URL_MAX)) {
            http_close(c);
            c = NULL;
            if (!http_url_resolve(cur, loc, next, HTTP_URL_MAX)) {
                snprintf(info->error, sizeof(info->error), "redirect to an unusable address");
                break;
            }
            http_url_for_log(next, where, sizeof(where));
            uint64_t h = url_hash(next);
            int again = 0;
            for (int i = 0; i < nseen; i++) again |= seen[i] == h;
            if (again) {
                log_line("http: %d redirect back to %s, a loop: stopped", info->status, where);
                snprintf(info->error, sizeof(info->error), "the redirects go round in a loop");
                break;
            }
            if (nseen < MAX_HOPS + 2) seen[nseen++] = h;
            log_line("http: %d redirect to %s", info->status, where);
            memmove(cur, next, HTTP_URL_MAX);
            continue;
        }
        if (c->status < 200 || c->status >= 300) {
            url_host(cur, where, sizeof(where));
            /* Sites that check for a browser answer a page's link with a page and one of these */
            if (c->status == 401 || c->status == 403 || c->status == 503) read_kind(c->hdrs, c->hdr_len, info);
            snprintf(info->error, sizeof(info->error), "%s answered HTTP %d", where, c->status);
            http_close(c);
            c = NULL;
            break;
        }
        read_info(c->hdrs, c->hdr_len, info);
        if (final_url) snprintf(final_url, final_n, "%s", cur);
        break;
    }
    free(cur);
    return c;
}

http_conn_t *http_get(const char *url, long long start, long long end, int insecure, const http_opts_t *opts,
                      const char *site, http_info_t *info, char *final_url, size_t final_n)
{
    return http_get_reuse(NULL, url, start, end, insecure, opts, site, info, final_url, final_n);
}

int http_call(const char *method, const char *url, int insecure, const char *auth, const char *type, const char *body, size_t body_len,
              char *out, size_t n, int *status, char *err, size_t errn)
{
    http_info_t info;
    sent_t sent;
    memset(&info, 0, sizeof(info));
    memset(&sent, 0, sizeof(sent));
    sent.agent = USER_AGENT;
    sent.auth = auth && auth[0] ? auth : NULL;
    sent.method = method;
    sent.type = type;
    sent.body = body;
    sent.body_len = body_len;
    out[0] = 0;
    *status = 0;
    http_conn_t *c = open_once(NULL, url, NULL, insecure, &sent, &info);
    if (!c && info.cert_error && !insecure && retry_with_der()) c = open_once(NULL, url, NULL, insecure, &sent, &info);
    if (!c) {
        snprintf(err, errn, "%s", info.error);
        return 0;
    }
    *status = c->status;
    size_t got = 0;
    int r;
    while (got + 1 < n && (r = http_read(c, out + got, n - 1 - got)) > 0) got += (size_t)r;
    out[got] = 0;
    http_close(c);
    return 1;
}
