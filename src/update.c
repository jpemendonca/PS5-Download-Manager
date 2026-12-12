#include "update.h"
#include "http.h"
#include "log.h"
#include "ui_text.h"
#include "util.h"
#include "version.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <mbedtls/sha256.h>

#define RELEASE_API   "https://api.github.com/repos/jpemendonca/PS5-Download-Manager/releases/latest"
#define ASSET_NAME    "PS5-Download-Manager.elf"
#define ELFLDR_PORT   9021
#define PLDMGR_PORT   8084
#define PLDMGR_LOCAL  "/data/pldmgr/payloads/local"
#define ANSWER_MAX    (512 * 1024)
#define ELF_MIN       (100 * 1024)
#define ELF_MAX       (64 * 1024 * 1024)
#define FIRST_CHECK_S 10
#define CHECK_EVERY_S (6 * 3600)
#define MARK_PREFIX   "ps5dm-version:"

/* In the binary so that a later update can tell this copy's version from its file */
static const char MARK[] = MARK_PREFIX PSDM_VERSION;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_thread;
static int g_started, g_stop, g_install_now;
static int (*g_busy)(void);
static char g_dir[300];
static char g_latest[64], g_url[HTTP_URL_MAX], g_sha[65], g_state[16] = "idle", g_error[192];
static long long g_loaded, g_total = -1;

/* ---------------------------------------------------------------- versions and answers */

static const char *skip_v(const char *s)
{
    return (s[0] == 'v' || s[0] == 'V') ? s + 1 : s;
}

int upd_version_cmp(const char *a, const char *b)
{
    a = skip_v(a);
    b = skip_v(b);
    for (int i = 0; i < 3; i++) {
        long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    return 0;
}

int upd_parse_release(const char *json, char *tag, size_t tn, char *url, size_t un, char *sha, size_t sn, char *err, size_t errn)
{
    char name[128], digest[96];
    const char *p, *item;
    if (!json_str(json, "tag_name", tag, tn) || !tag[0]) {
        snprintf(err, errn, "the answer has no release");
        return 0;
    }
    for (p = json_get(json, "assets"); p && (p = json_next(p, &item)) != NULL;) {
        if (!json_str(item, "name", name, sizeof(name)) || strcmp(name, ASSET_NAME) != 0) continue;
        if (!json_str(item, "browser_download_url", url, un) || strncmp(url, "https://", 8) != 0) break;
        if (!json_str(item, "digest", digest, sizeof(digest)) || strncmp(digest, "sha256:", 7) != 0 || strlen(digest + 7) != 64 || sn < 65) {
            snprintf(err, errn, "the release gives no SHA-256 for %s", ASSET_NAME);
            return 0;
        }
        for (int i = 0; i < 64; i++) sha[i] = (char)tolower((unsigned char)digest[7 + i]);
        sha[64] = 0;
        return 1;
    }
    snprintf(err, errn, "the release has no %s", ASSET_NAME);
    return 0;
}

static void hex(const unsigned char *in, size_t n, char *out)
{
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = d[in[i] >> 4];
        out[2 * i + 1] = d[in[i] & 15];
    }
    out[2 * n] = 0;
}

int upd_file_ok(const char *path, const char *sha, char *err, size_t errn)
{
    static unsigned char buf[16384];
    unsigned char sum[32];
    char got[65];
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size < ELF_MIN || st.st_size > ELF_MAX) {
        snprintf(err, errn, "the file has the wrong size");
        return 0;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        snprintf(err, errn, "the file cannot be read");
        return 0;
    }
    mbedtls_sha256_context h;
    mbedtls_sha256_init(&h);
    mbedtls_sha256_starts(&h, 0);
    size_t n, total = 0;
    int elf = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (!total) elf = n >= 4 && !memcmp(buf, "\x7f" "ELF", 4);
        mbedtls_sha256_update(&h, buf, n);
        total += n;
    }
    fclose(f);
    mbedtls_sha256_finish(&h, sum);
    mbedtls_sha256_free(&h);
    hex(sum, sizeof(sum), got);
    if (!elf) {
        snprintf(err, errn, "the file is not an ELF");
        return 0;
    }
    if (strcmp(got, sha) != 0) {
        snprintf(err, errn, "the file's SHA-256 does not match the release");
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- the user's own copies */

static const unsigned char *find(const unsigned char *h, size_t hn, const char *needle)
{
    size_t nn = strlen(needle);
    for (size_t i = 0; nn && i + nn <= hn; i++)
        if (h[i] == (unsigned char)needle[0] && !memcmp(h + i, needle, nn)) return h + i;
    return NULL;
}

/* 1 when path is a copy of PS5 Download Manager, with its version in out: every build answers "ps5dm-ok"
 * to /ping and carries its name. Builds after 1.3.0 also carry MARK; out is "" for the ones before it. */
static int copy_version(const char *path, char *out, size_t outn)
{
    enum { CHUNK = 65536, OVER = 64 };
    struct stat st;
    out[0] = 0;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < ELF_MIN || st.st_size > ELF_MAX) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char *buf = malloc(CHUNK);
    if (!buf) {
        fclose(f);
        return 0;
    }
    size_t pn = strlen(MARK_PREFIX), have = fread(buf, 1, CHUNK, f);
    int has_sig = 0, has_name = 0, eof = have < CHUNK;
    if (have >= 4 && !memcmp(buf, "\x7f" "ELF", 4)) {
        for (;;) {
            if (!has_sig && find(buf, have, "ps5dm-ok")) has_sig = 1;
            if (!has_name && find(buf, have, PSDM_NAME)) has_name = 1;
            if (!out[0]) {
                /* The prefix is also in the binary on its own, for this search: the mark is the one with a version.
                 * Wait for the next chunk if a match starts too close to the end, so the version is not cut in half. */
                const unsigned char *m = find(buf, have, MARK_PREFIX);
                while (m && !(m + pn < buf + have && isdigit(m[pn])))
                    m = find(m + 1, (size_t)(buf + have - m - 1), MARK_PREFIX);
                if (m && (eof || m + pn + outn <= buf + have)) {
                    size_t i = 0;
                    for (m += pn; i < outn - 1 && m + i < buf + have && (isalnum(m[i]) || m[i] == '.' || m[i] == '-'); i++)
                        out[i] = (char)m[i];
                    out[i] = 0;
                }
            }
            if ((has_sig && has_name && out[0]) || eof) break;
            size_t keep = have > OVER ? OVER : have;
            memmove(buf, buf + have - keep, keep);
            size_t r = fread(buf + keep, 1, CHUNK - keep, f);
            have = keep + r;
            eof = r < CHUNK - keep;
        }
    }
    fclose(f);
    free(buf);
    if (!(has_sig && has_name)) out[0] = 0;
    return has_sig && has_name;
}

static int same_file(const char *a, const char *b)
{
    struct stat sa, sb;
    if (stat(a, &sa) != 0 || stat(b, &sb) != 0 || sa.st_size != sb.st_size) return 0;
    FILE *fa = fopen(a, "rb"), *fb = fa ? fopen(b, "rb") : NULL;
    if (!fb) {
        if (fa) fclose(fa);
        return 0;
    }
    unsigned char *ba = malloc(16384), *bb = ba ? malloc(16384) : NULL;
    int eq = ba && bb;
    size_t na;
    while (eq && (na = fread(ba, 1, 16384, fa)) > 0)
        if (fread(bb, 1, na, fb) != na || memcmp(ba, bb, na) != 0) eq = 0;
    free(ba);
    free(bb);
    fclose(fa);
    fclose(fb);
    return eq;
}

/* A copy without a mark is from 1.3.0 or before, so older than anything that looks for it */
static int older_copy(const char *path, const char *version)
{
    char v[32];
    return copy_version(path, v, sizeof(v)) && (!v[0] || upd_version_cmp(v, version) < 0);
}

static int copy_file(const char *from, const char *to)
{
    static char buf[16384];
    FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
    size_t n;
    int ok = out != NULL;
    while (ok && (n = fread(buf, 1, sizeof(buf), in)) > 0) ok = fwrite(buf, 1, n, out) == n;
    if (in) fclose(in);
    if (out && fclose(out) != 0) ok = 0;
    return ok;
}

/* Written beside it and renamed over it, so a cut leaves the old copy whole */
static int replace_with(const char *path, const char *src)
{
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.ps5dm-new", path);
    if (copy_file(src, tmp) && rename(tmp, path) == 0) return 1;
    unlink(tmp);
    return copy_file(src, path);
}

/* Payload Manager asks payloads to leave its own folders and the autoloader's alone (PAYLOAD_API.md) */
static int left_alone(const char *path)
{
    return (!strncmp(path, "/data/pldmgr", 12) && (path[12] == 0 || path[12] == '/')) ||
           strstr(path, "ps5_autoloader") != NULL;
}

static int has_elf_name(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && !strcasecmp(name + n - 4, ".elf");
}

static int replace_in(const char *dir, int depth, const char *src, const char *version)
{
    if (left_alone(dir)) return 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    int done = 0;
    struct dirent *e;
    char path[600];
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (depth > 0) done += replace_in(path, depth - 1, src, version);
        } else if (has_elf_name(e->d_name) && !left_alone(path) && older_copy(path, version)) {
            if (replace_with(path, src)) {
                log_line("update: %s now holds %s", path, version);
                done++;
            } else {
                log_line("update: %s could not be replaced (%s)", path, strerror(errno));
            }
        }
    }
    closedir(d);
    return done;
}

int upd_replace_copies(const char *const *dirs, const int *depths, int n, const char *new_elf, const char *version)
{
    int done = 0;
    for (int i = 0; i < n; i++) done += replace_in(dirs[i], depths[i], new_elf, version);
    return done;
}

static int send_all(int s, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = send(s, p, n, 0);
        if (w <= 0) return 0;
        p += w;
        n -= (size_t)w;
    }
    return 1;
}

/* Hands src to Payload Manager under the name of a payload it already has, as its page does with an upload */
static int pldmgr_upload(int port, const char *name, const char *src)
{
    static char buf[16384];
    char enc[800], req[1100], answer[64] = "";
    size_t k = 0, n;
    for (const unsigned char *c = (const unsigned char *)name; *c && k + 4 < sizeof(enc); c++)
        k += (size_t)snprintf(enc + k, sizeof(enc) - k, isalnum(*c) || strchr("-_.", *c) ? "%c" : "%%%02X", *c);
    enc[k] = 0;
    struct stat st;
    FILE *f = stat(src, &st) == 0 ? fopen(src, "rb") : NULL;
    if (!f) return 0;
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct timeval tv = { .tv_sec = 30 };
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int ok = s >= 0 && setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
             setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0 && connect(s, (struct sockaddr *)&a, sizeof(a)) == 0;
    if (!ok) log_line("update: Payload Manager does not answer on port %d (%s)", port, strerror(errno));
    int len = snprintf(req, sizeof(req),
                       "POST /manage:upload?filename=%s&mode=replace HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nX-PLDMGR-Request: 1\r\n"
                       "Content-Type: application/octet-stream\r\nContent-Length: %lld\r\nConnection: close\r\n\r\n",
                       enc, port, (long long)st.st_size);
    ok = ok && len > 0 && (size_t)len < sizeof(req) && send_all(s, req, (size_t)len);
    while (ok && (n = fread(buf, 1, sizeof(buf), f)) > 0) ok = send_all(s, buf, n);
    fclose(f);
    for (k = 0; ok && k < sizeof(answer) - 1;) {
        ssize_t r = recv(s, answer + k, sizeof(answer) - 1 - k, 0);
        if (r <= 0) break;
        k += (size_t)r;
        if (memchr(answer, '\n', k)) break;
    }
    if (s >= 0) close(s);
    answer[k] = 0;
    answer[strcspn(answer, "\r\n")] = 0;
    if (ok) log_line("update: Payload Manager answered \"%s\" for %s", answer, name);
    return ok && !strncmp(answer, "HTTP/1.", 7) && answer[8] == ' ' && answer[9] == '2' && isdigit((unsigned char)answer[10]) &&
           isdigit((unsigned char)answer[11]);
}

/* 1 for "<slot>-2" beside "<slot>": a second copy of one name, which an upload cannot reach */
static int second_copy(const char *slot)
{
    char first[400];
    struct stat st;
    snprintf(first, sizeof(first), "%s", slot);
    char *dash = strrchr(first, '-');
    if (!dash || !dash[1] || dash[1 + strspn(dash + 1, "0123456789")]) return 0;
    *dash = 0;
    return stat(first, &st) == 0;
}

int upd_replace_in_payload_manager(const char *local_dir, int port, const char *new_elf, const char *version)
{
    DIR *d = opendir(local_dir);
    if (!d) return 0;
    int done = 0;
    struct dirent *e, *f;
    char slot[400], path[700], name[256];
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        snprintf(slot, sizeof(slot), "%s/%s", local_dir, e->d_name);
        DIR *sd = second_copy(slot) ? NULL : opendir(slot);
        if (!sd) continue;
        name[0] = 0;
        while (!name[0] && (f = readdir(sd)) != NULL) {
            snprintf(path, sizeof(path), "%s/%s", slot, f->d_name);
            if (f->d_name[0] != '.' && has_elf_name(f->d_name) && older_copy(path, version)) snprintf(name, sizeof(name), "%s", f->d_name);
        }
        closedir(sd);
        if (!name[0]) continue;
        if (pldmgr_upload(port, name, new_elf) && same_file(path, new_elf)) {
            log_line("update: %s now holds %s", path, version);
            done++;
        } else {
            log_line("update: %s was not replaced", path);
        }
    }
    closedir(d);
    return done;
}

/* Where people keep this payload to start it again: the root of a USB drive, Payload Manager's
 * USB library and internal storage, /data/payloads, and ProsperoMgr's payloads folder or the one in its settings */
static int replace_known_copies(const char *new_elf, const char *version)
{
    static char paths[20][300];
    const char *dirs[20];
    int depths[20], n = 0;
    for (int i = 0; i < 8; i++) {
        snprintf(paths[n], sizeof(paths[n]), "/mnt/usb%d", i);
        depths[n++] = 0;
        snprintf(paths[n], sizeof(paths[n]), "/mnt/usb%d/pldmgr", i);
        depths[n++] = 2;
    }
    snprintf(paths[n], sizeof(paths[n]), "/data/payloads");
    depths[n++] = 2;
    snprintf(paths[n], sizeof(paths[n]), "/data/ProsperoMgr/payloads");
    depths[n++] = 2;
    FILE *f = fopen("/data/ProsperoMgr/payloads_dir.txt", "rb");
    if (f) {
        size_t k = fread(paths[n], 1, sizeof(paths[n]) - 1, f);
        fclose(f);
        paths[n][k] = 0;
        paths[n][strcspn(paths[n], "\r\n")] = 0;
        k = strlen(paths[n]);
        while (k > 1 && (paths[n][k - 1] == ' ' || paths[n][k - 1] == '\t' || paths[n][k - 1] == '/')) paths[n][--k] = 0;
        int dup = 0;
        for (int i = 0; i < n; i++)
            if (strcmp(paths[n], paths[i]) == 0) dup = 1;
        if (paths[n][0] == '/' && !dup) depths[n++] = 2;
    }
    for (int i = 0; i < n; i++) dirs[i] = paths[i];
    return upd_replace_copies(dirs, depths, n, new_elf, version) +
           upd_replace_in_payload_manager(PLDMGR_LOCAL, PLDMGR_PORT, new_elf, version);
}

/* At start, when this copy is the one an update left in the update folder: replaces what the version before
 * could not, as 1.3.0 did not do it at all, and a USB drive may have been out */
static void finish_update(void)
{
    char elf[400], v[32];
    snprintf(elf, sizeof(elf), "%s/%s", g_dir, ASSET_NAME);
    if (!copy_version(elf, v, sizeof(v)) || strcmp(v, PSDM_VERSION) != 0) return;
    int copies = replace_known_copies(elf, v);
    if (copies) log_line("update: %d older copy(ies) replaced after the start", copies);
}

/* ---------------------------------------------------------------- state */

static void set_state(const char *state, const char *error)
{
    pthread_mutex_lock(&g_lock);
    snprintf(g_state, sizeof(g_state), "%s", state);
    snprintf(g_error, sizeof(g_error), "%s", error ? error : "");
    pthread_mutex_unlock(&g_lock);
}

static int newer_locked(void)
{
    return g_latest[0] && upd_version_cmp(g_latest, PSDM_VERSION) > 0;
}

void upd_json(jb_t *b)
{
    pthread_mutex_lock(&g_lock);
    jb_printf(b, "\"update\":{\"current\":");
    jb_str(b, PSDM_VERSION);
    jb_printf(b, ",\"latest\":");
    jb_str(b, g_latest);
    jb_printf(b, ",\"available\":%s,\"state\":\"%s\",\"error\":", newer_locked() ? "true" : "false", g_state);
    jb_str(b, g_error);
    jb_printf(b, ",\"loaded\":%lld,\"total\":%lld}", g_loaded, g_total);
    pthread_mutex_unlock(&g_lock);
}

/* ---------------------------------------------------------------- the work */

static void check(void)
{
    static char url[HTTP_URL_MAX];
    char *answer = malloc(ANSWER_MAX), err[192] = "", tag[64], sha[65];
    int status = 0;
    if (!answer) return;
    set_state("checking", NULL);
    if (!http_call("GET", RELEASE_API, 0, NULL, NULL, NULL, 0, answer, ANSWER_MAX, &status, err, sizeof(err))) {
        log_line("update: GitHub did not answer (%s)", err);
        set_state("idle", NULL);
    } else if (status != 200) {
        log_line("update: GitHub answered HTTP %d", status);
        set_state("idle", NULL);
    } else if (!upd_parse_release(answer, tag, sizeof(tag), url, sizeof(url), sha, sizeof(sha), err, sizeof(err))) {
        log_line("update: %s", err);
        set_state("idle", NULL);
    } else {
        pthread_mutex_lock(&g_lock);
        int changed = strcmp(g_latest, skip_v(tag)) != 0;
        snprintf(g_latest, sizeof(g_latest), "%s", skip_v(tag));
        snprintf(g_url, sizeof(g_url), "%s", url);
        snprintf(g_sha, sizeof(g_sha), "%s", sha);
        int newer = newer_locked();
        snprintf(g_state, sizeof(g_state), "idle");
        g_error[0] = 0;
        pthread_mutex_unlock(&g_lock);
        if (changed) log_line("update: latest release %s, this is %s%s", skip_v(tag), PSDM_VERSION, newer ? ": newer one found" : "");
    }
    free(answer);
}

/* Sends the ELF to the loader's elfldr, which starts it; the new copy then stops this one */
static int launch(const char *path, char *err, size_t errn)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons(ELFLDR_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (s < 0 || connect(s, (struct sockaddr *)&a, sizeof(a)) != 0) {
        snprintf(err, errn, "no loader answers on port %d (%s)", ELFLDR_PORT, strerror(errno));
        if (s >= 0) close(s);
        return 0;
    }
    FILE *f = fopen(path, "rb");
    static char buf[16384];
    size_t n;
    int ok = f != NULL;
    while (ok && (n = fread(buf, 1, sizeof(buf), f)) > 0) {
        for (size_t off = 0; ok && off < n;) {
            ssize_t w = send(s, buf + off, n - off, 0);
            if (w <= 0) ok = 0;
            else off += (size_t)w;
        }
    }
    if (f) fclose(f);
    close(s);
    if (!ok) snprintf(err, errn, "the loader did not take the file");
    return ok;
}

static void install(void)
{
    static char url[HTTP_URL_MAX], buf[16384];
    char sha[65], version[64], part[400], elf[400], err[192] = "", where[300];
    pthread_mutex_lock(&g_lock);
    snprintf(url, sizeof(url), "%s", g_url);
    snprintf(sha, sizeof(sha), "%s", g_sha);
    snprintf(version, sizeof(version), "%s", g_latest);
    g_loaded = 0;
    g_total = -1;
    snprintf(g_state, sizeof(g_state), "downloading");
    g_error[0] = 0;
    pthread_mutex_unlock(&g_lock);
    mkdir(g_dir, 0777);
    snprintf(part, sizeof(part), "%s/%s.part", g_dir, ASSET_NAME);
    snprintf(elf, sizeof(elf), "%s/%s", g_dir, ASSET_NAME);
    http_url_for_log(url, where, sizeof(where));
    log_line("update: downloading %s from %s", version, where);

    /* The file's certificate is not checked: the PS5 does not verify with the embedded roots, and its own
     * list failed release-assets.githubusercontent.com (PS5, 10 Dec). The SHA-256 it must match came from
     * api.github.com, which is checked, so a changed file is still refused (maintainer, 10 Dec). */
    http_info_t info;
    http_conn_t *c = http_get(url, -1, -1, 1, NULL, NULL, &info, NULL, 0);
    FILE *f = c ? fopen(part, "wb") : NULL;
    int ok = f != NULL;
    if (!c) snprintf(err, sizeof(err), "download failed: %s", info.error[0] ? info.error : "no answer");
    else if (!f) snprintf(err, sizeof(err), "cannot write %s", part);
    if (c) {
        pthread_mutex_lock(&g_lock);
        g_total = info.length;
        pthread_mutex_unlock(&g_lock);
    }
    int n;
    long long got = 0;
    while (ok && (n = http_read(c, buf, sizeof(buf))) > 0) {
        got += n;
        if (got > ELF_MAX || fwrite(buf, 1, (size_t)n, f) != (size_t)n) ok = 0;
        pthread_mutex_lock(&g_lock);
        g_loaded = got;
        pthread_mutex_unlock(&g_lock);
    }
    if (ok && n < 0) ok = 0;
    if (f && fclose(f) != 0) ok = 0;
    if (c) http_close(c);
    if (c && f && !ok && !err[0]) snprintf(err, sizeof(err), "the download stopped");
    if (ok && (!upd_file_ok(part, sha, err, sizeof(err)) || rename(part, elf) != 0)) {
        if (!err[0]) snprintf(err, sizeof(err), "cannot keep the file");
        ok = 0;
    }
    if (!ok) {
        unlink(part);
        log_line("update: %s not installed: %s", version, err);
        set_state("error", err);
        return;
    }

    log_line("update: %s checked (SHA-256 matches)", version);
    set_state("launching", NULL);
    /* Before the launch: the new copy stops this one a moment after it starts. A copy the user starts
     * from their loader later would otherwise be the old version again (maintainer, 10 Dec). */
    int copies = replace_known_copies(elf, version);
    log_line("update: %d older copy(ies) replaced, starting %s", copies, version);
    notify_ps5(ui_text(UI_UPDATING), version);
    if (!launch(elf, err, sizeof(err))) {
        log_line("update: %s; it waits in %s", err, elf);
        set_state("manual", err);
        notify_ps5(ui_text(UI_UPDATE_MANUAL), version);
    }
    /* On success the new copy stops this one within seconds */
}

/* Only the user starts an update, from the page (maintainer, 10 Dec) */
static void *loop(void *arg)
{
    (void)arg;
    finish_update();
    long long next_check = now_ms() + FIRST_CHECK_S * 1000LL;
    while (!__atomic_load_n(&g_stop, __ATOMIC_RELAXED)) {
        sleep_ms(1000);
        long long now = now_ms();
        if (now >= next_check) {
            next_check = now + CHECK_EVERY_S * 1000LL;
            check();
        }
        if (__atomic_exchange_n(&g_install_now, 0, __ATOMIC_RELAXED)) install();
    }
    return NULL;
}

void upd_init(const char *state_dir, int (*busy)(void))
{
    g_busy = busy;
    snprintf(g_dir, sizeof(g_dir), "%s/update", state_dir);
    mkdir(g_dir, 0777);
    log_line("update: this is %s", MARK + strlen(MARK_PREFIX));
#ifdef __PROSPERO__
    g_started = thread_start(&g_thread, loop, NULL, "update");
#else
    /* The host build has no HTTPS: GitHub is not asked */
    (void)loop;
#endif
}

void upd_stop(void)
{
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELAXED);
    if (g_started) pthread_join(g_thread, NULL);
    g_started = 0;
}

int upd_start(char *err, size_t errn)
{
    pthread_mutex_lock(&g_lock);
    int newer = newer_locked(), busy = !strcmp(g_state, "downloading") || !strcmp(g_state, "launching");
    pthread_mutex_unlock(&g_lock);
    if (!g_started) {
        snprintf(err, errn, "updates work on the PS5 only");
        return 0;
    }
    if (!newer || busy) {
        snprintf(err, errn, busy ? "an update is already running" : "this is the newest version");
        return 0;
    }
    if (g_busy && g_busy()) {
        snprintf(err, errn, "busy");
        log_line("update: refused, the console is working");
        return 0;
    }
    __atomic_store_n(&g_install_now, 1, __ATOMIC_RELAXED);
    return 1;
}
