#include "fs.h"
#include "log.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <sys/mount.h>
#include <sys/param.h>
#endif

#define MAX_ROOTS 16
#define COPY_BUF  (1024 * 1024)
#define JOB_MAX   256

static const char *g_default_roots[] = {
    "/data", "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3", "/mnt/usb4", "/mnt/usb5", "/mnt/usb6", "/mnt/usb7",
    "/mnt/ext0", "/mnt/ext1",
};
static char g_roots[MAX_ROOTS][FS_PATH_MAX];
static int g_nroots = -1;
static int (*g_busy)(const char *path);
static void (*g_changed)(const char *from, const char *to);
static int (*g_let_go)(const char *path);
static void (*g_let_go_end)(int token);

void fs_set_roots(const char *const *roots, int n)
{
    g_nroots = 0;
    for (int i = 0; i < n && i < MAX_ROOTS; i++) snprintf(g_roots[g_nroots++], FS_PATH_MAX, "%s", roots[i]);
}

void fs_set_busy_check(int (*busy)(const char *path))
{
    g_busy = busy;
}

void fs_set_changed(void (*changed)(const char *from, const char *to))
{
    g_changed = changed;
}

void fs_set_let_go(int (*let_go)(const char *path), void (*end)(int token))
{
    g_let_go = let_go;
    g_let_go_end = end;
}

static int let_go(const char *path)
{
    return g_let_go ? g_let_go(path) : 0;
}

static void let_go_end(int token)
{
    if (g_let_go_end) g_let_go_end(token);
}

void fs_tell_changed(const char *from, const char *to)
{
    if (g_changed) g_changed(from, to);
}

static void ensure_roots(void)
{
    if (g_nroots < 0)
        fs_set_roots(g_default_roots, (int)(sizeof(g_default_roots) / sizeof(g_default_roots[0])));
}

/* A root counts when it exists and, for the drives, is a mount point of its own: an empty
 * /mnt/usb0 left on the system drive is not a USB drive */
static int root_mounted(const char *root)
{
    struct stat st;
    if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) return 0;
#ifdef __PROSPERO__
    if (strcmp(root, "/data") != 0) {
        struct statfs sf;
        if (statfs(root, &sf) != 0 || strcmp(sf.f_mntonname, root) != 0) return 0;
    }
#endif
    return 1;
}

/* path inside (or equal to) dir, both resolved */
static int inside(const char *path, const char *dir)
{
    size_t n = strlen(dir);
    if (n > 1 && dir[n - 1] == '/') n--;
    return strncmp(path, dir, n) == 0 && (path[n] == 0 || path[n] == '/');
}

/* The resolved root holding a resolved path, or NULL */
static const char *root_of(const char *resolved)
{
    static char real[FS_PATH_MAX];
    ensure_roots();
    for (int i = 0; i < g_nroots; i++) {
        if (!root_mounted(g_roots[i]) || !realpath(g_roots[i], real)) continue;
        if (inside(resolved, real)) return g_roots[i];
    }
    return NULL;
}

int fs_resolve(const char *path, char *out, size_t n)
{
    char real[PATH_MAX];
    if (!path || !*path || strlen(path) >= FS_PATH_MAX || !realpath(path, real)) return 0;
    if (!root_of(real)) return 0;
    snprintf(out, n, "%s", real);
    return 1;
}

int fs_name_ok(const char *name)
{
    if (!name || !*name || strlen(name) > 255 || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 0x20 || strchr("/\\:*?\"<>|", *p)) return 0;
    return 1;
}

void fs_clean_name(const char *name, char *out, size_t n)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p && o + 1 < n; p++)
        out[o++] = (*p < 0x20 || strchr("/\\:*?\"<>|", *p)) ? '_' : (char)*p;
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.')) o--;  /* exFAT drops them */
    out[o] = 0;
    if (!out[0] || !strcmp(out, ".") || !strcmp(out, "..")) snprintf(out, n, "download");
}

int fs_resolve_new(const char *path, char *out, size_t n)
{
    char dir[FS_PATH_MAX], real[PATH_MAX];
    if (!path || strlen(path) >= FS_PATH_MAX) return 0;
    const char *slash = strrchr(path, '/');
    if (!slash || !fs_name_ok(slash + 1)) return 0;
    snprintf(dir, sizeof(dir), "%.*s", (int)(slash - path), path);
    if (!dir[0]) return 0;
    if (!realpath(dir, real) || !root_of(real)) return 0;
    int k = snprintf(out, n, "%s/%s", strcmp(real, "/") ? real : "", slash + 1);
    return k > 0 && (size_t)k < n;
}

int fs_is_root(const char *resolved)
{
    char real[PATH_MAX];
    ensure_roots();
    for (int i = 0; i < g_nroots; i++)
        if (realpath(g_roots[i], real) && !strcmp(real, resolved)) return 1;
    return 0;
}

long long fs_free_bytes(const char *path)
{
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) return -1;
    return (long long)sv.f_bavail * (long long)sv.f_frsize;
}

void fs_roots_json(jb_t *b)
{
    ensure_roots();
    jb_printf(b, "{\"roots\":[");
    int first = 1;
    for (int i = 0; i < g_nroots; i++) {
        struct statvfs sv;
        if (!root_mounted(g_roots[i]) || statvfs(g_roots[i], &sv) != 0) continue;
        jb_printf(b, "%s{\"path\":", first ? "" : ",");
        jb_str(b, g_roots[i]);
        jb_printf(b, ",\"free\":%lld,\"total\":%lld}", (long long)sv.f_bavail * (long long)sv.f_frsize,
                  (long long)sv.f_blocks * (long long)sv.f_frsize);
        first = 0;
    }
    jb_printf(b, "]}");
}

typedef struct {
    char name[256];
    int dir;
    long long size, mtime;
} entry_t;

static int entry_cmp(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    if (x->dir != y->dir) return y->dir - x->dir;
    return strcasecmp(x->name, y->name);
}

int fs_list_json(const char *path, jb_t *b, char *err, size_t errn)
{
    char dir[FS_PATH_MAX];
    if (!fs_resolve(path, dir, sizeof(dir))) {
        snprintf(err, errn, "folder outside the allowed drives");
        return 0;
    }
    DIR *d = opendir(dir);
    if (!d) {
        snprintf(err, errn, "cannot open the folder (%s)", strerror(errno));
        return 0;
    }
    int cap = 256, n = 0;
    entry_t *list = malloc(sizeof(*list) * (size_t)cap);
    struct dirent *e;
    while (list && (e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char full[FS_PATH_MAX * 2];
        struct stat st;
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        if (stat(full, &st) != 0) continue;
        if (n == cap) {
            entry_t *nl = realloc(list, sizeof(*list) * (size_t)cap * 2);
            if (!nl) break;
            list = nl;
            cap *= 2;
        }
        snprintf(list[n].name, sizeof(list[n].name), "%s", e->d_name);
        list[n].dir = S_ISDIR(st.st_mode);
        list[n].size = list[n].dir ? 0 : (long long)st.st_size;
        list[n].mtime = (long long)st.st_mtime;
        n++;
    }
    closedir(d);
    if (list) qsort(list, (size_t)n, sizeof(*list), entry_cmp);
    jb_printf(b, "{\"path\":");
    jb_str(b, dir);
    jb_printf(b, ",\"root\":%s,\"entries\":[", fs_is_root(dir) ? "true" : "false");
    for (int i = 0; i < n; i++) {
        jb_printf(b, "%s{\"name\":", i ? "," : "");
        jb_str(b, list[i].name);
        jb_printf(b, ",\"dir\":%s,\"size\":%lld,\"mtime\":%lld}", list[i].dir ? "true" : "false", list[i].size,
                  list[i].mtime);
    }
    jb_printf(b, "]}");
    free(list);
    return 1;
}

int fs_mkdir(const char *path, char *err, size_t errn)
{
    char target[FS_PATH_MAX];
    if (!fs_resolve_new(path, target, sizeof(target))) {
        snprintf(err, errn, "invalid name or folder outside the allowed drives");
        return 0;
    }
    if (mkdir(target, 0777) != 0) {
        snprintf(err, errn, "%s", errno == EEXIST ? "a file or folder with that name exists" : strerror(errno));
        return 0;
    }
    log_line("fs: folder %s created", target);
    return 1;
}

static int busy(const char *resolved)
{
    return g_busy && g_busy(resolved);
}

int fs_rename(const char *path, const char *name, char *err, size_t errn)
{
    char src[FS_PATH_MAX], dst[FS_PATH_MAX * 2];
    struct stat st;
    if (!fs_resolve(path, src, sizeof(src)) || fs_is_root(src)) {
        snprintf(err, errn, "this item cannot be renamed");
        return 0;
    }
    if (!fs_name_ok(name)) {
        snprintf(err, errn, "invalid name");
        return 0;
    }
    if (busy(src)) {
        snprintf(err, errn, "a download or an installation is using it");
        return 0;
    }
    snprintf(dst, sizeof(dst), "%.*s/%s", (int)(strrchr(src, '/') - src), src, name);
    if (lstat(dst, &st) == 0) {
        snprintf(err, errn, "a file or folder with that name exists");
        return 0;
    }
    int token = let_go(src);
    if (token < 0) {
        snprintf(err, errn, "a torrent is using it");
        return 0;
    }
    int done = rename(src, dst) == 0, why = errno;
    if (done) fs_tell_changed(src, dst);
    let_go_end(token);
    if (!done) {
        snprintf(err, errn, "%s", strerror(why));
        return 0;
    }
    log_line("fs: renamed %s to %s", src, name);
    return 1;
}

/* ---------------------------------------------------------------- jobs */

enum { JOB_COPY, JOB_MOVE, JOB_DELETE, JOB_EXTRACT };
enum { JS_RUNNING, JS_DONE, JS_FAILED, JS_CANCELLED };

static struct {
    pthread_mutex_t lock;
    int present, state, op;
    char paths[JOB_MAX][FS_PATH_MAX];
    int n;
    char to[FS_PATH_MAX];
    long long total, done;     /* bytes for copy and move, items for delete */
    char current[256];
    char error[192], code[24];
    int (*fn)(void);
    volatile int cancel;
    char created[JOB_MAX][FS_PATH_MAX * 2];  /* what a copy made, removed if it is cancelled */
    int ncreated;
    pthread_t thread;
    int has_thread;
} g_job = { .lock = PTHREAD_MUTEX_INITIALIZER };

static void job_set_current(const char *path)
{
    const char *base = strrchr(path, '/');
    pthread_mutex_lock(&g_job.lock);
    snprintf(g_job.current, sizeof(g_job.current), "%s", base ? base + 1 : path);
    pthread_mutex_unlock(&g_job.lock);
}

static void job_add_done(long long k)
{
    pthread_mutex_lock(&g_job.lock);
    g_job.done += k;
    pthread_mutex_unlock(&g_job.lock);
}

static void job_fail(const char *fmt, const char *a, const char *b)
{
    pthread_mutex_lock(&g_job.lock);
    if (!g_job.error[0]) snprintf(g_job.error, sizeof(g_job.error), fmt, a, b);
    pthread_mutex_unlock(&g_job.lock);
}

/* Bytes (or items, for delete) under path */
static long long measure(const char *path, int items)
{
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return items ? 1 : (long long)st.st_size;
    long long sum = items ? 1 : 0;
    DIR *d = opendir(path);
    struct dirent *e;
    if (!d) return sum;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sub[FS_PATH_MAX * 2];
        snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
        sum += measure(sub, items);
    }
    closedir(d);
    return sum;
}

/* Recursive delete. count adds each removed item to the job's progress. */
static int remove_tree(const char *path, int count)
{
    struct stat st;
    int ok = 1;
    if (lstat(path, &st) != 0) return errno == ENOENT;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        struct dirent *e;
        if (!d) {
            job_fail("cannot open %s (%s)", path, strerror(errno));
            return 0;
        }
        while ((e = readdir(d)) != NULL && (!count || !g_job.cancel)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[FS_PATH_MAX * 2];
            snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
            ok &= remove_tree(sub, count);
        }
        closedir(d);
        if (count && g_job.cancel) return 0;
        if (rmdir(path) != 0) {
            job_fail("cannot remove %s (%s)", path, strerror(errno));
            return 0;
        }
    } else {
        if (count) job_set_current(path);
        if (unlink(path) != 0) {
            job_fail("cannot remove %s (%s)", path, strerror(errno));
            return 0;
        }
    }
    if (count) job_add_done(1);
    return ok;
}

static int copy_file(const char *src, const char *dst, char *buf)
{
    int in = open(src, O_RDONLY), out = -1, ok = 0;
    struct stat st;
    if (in < 0 || fstat(in, &st) != 0) {
        job_fail("cannot read %s (%s)", src, strerror(errno));
        if (in >= 0) close(in);
        return 0;
    }
    out = open(dst, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (out < 0) {
        job_fail("cannot write %s (%s)", dst, strerror(errno));
        close(in);
        return 0;
    }
    job_set_current(src);
    for (;;) {
        if (g_job.cancel) break;
        ssize_t r = read(in, buf, COPY_BUF);
        if (r < 0) {
            job_fail("cannot read %s (%s)", src, strerror(errno));
            break;
        }
        if (r == 0) {
            ok = 1;
            break;
        }
        ssize_t w = 0;
        while (w < r) {
            ssize_t k = write(out, buf + w, (size_t)(r - w));
            if (k <= 0) break;
            w += k;
        }
        if (w < r) {
            job_fail("cannot write %s (%s)", dst, errno == ENOSPC ? "drive full" : strerror(errno));
            break;
        }
        job_add_done(r);
    }
    close(in);
    if (close(out) != 0) ok = 0;
    return ok;
}

static int copy_tree(const char *src, const char *dst, char *buf)
{
    struct stat st;
    if (lstat(src, &st) != 0) {
        job_fail("%s is gone (%s)", src, strerror(errno));
        return 0;
    }
    if (!S_ISDIR(st.st_mode)) return copy_file(src, dst, buf);
    if (mkdir(dst, 0777) != 0) {
        job_fail("cannot create %s (%s)", dst, strerror(errno));
        return 0;
    }
    DIR *d = opendir(src);
    struct dirent *e;
    int ok = d != NULL;
    while (d && ok && !g_job.cancel && (e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char s[FS_PATH_MAX * 2], t[FS_PATH_MAX * 2];
        snprintf(s, sizeof(s), "%s/%s", src, e->d_name);
        snprintf(t, sizeof(t), "%s/%s", dst, e->d_name);
        ok = copy_tree(s, t, buf);
    }
    if (d) closedir(d);
    return ok && !g_job.cancel;
}

/* A free name for base in dir: "name", then "name (1).ext", "name (2).ext"... */
static void free_target(const char *dir, const char *base, char *out, size_t n)
{
    struct stat st;
    snprintf(out, n, "%s/%s", dir, base);
    if (lstat(out, &st) != 0) return;
    const char *dot = strrchr(base, '.');
    size_t stem = dot && dot != base ? (size_t)(dot - base) : strlen(base);
    for (int i = 1; i < 10000; i++) {
        snprintf(out, n, "%s/%.*s (%d)%s", dir, (int)stem, base, i, base + stem);
        if (lstat(out, &st) != 0) return;
    }
}

/* One item of a copy, a move or a deletion */
static int job_item(const char *src, char *buf)
{
    if (g_job.op == JOB_DELETE) {
        int ok = remove_tree(src, 1);
        if (ok) fs_tell_changed(src, NULL);
        return ok;
    }
    const char *base = strrchr(src, '/') + 1;
    char dst[FS_PATH_MAX * 2];
    free_target(g_job.to, base, dst, sizeof(dst));
    struct stat s1, s2;
    if (g_job.op == JOB_MOVE && stat(src, &s1) == 0 && stat(g_job.to, &s2) == 0 && s1.st_dev == s2.st_dev) {
        job_set_current(src);
        if (rename(src, dst) == 0) {
            job_add_done(measure(dst, 0));
            fs_tell_changed(src, dst);
            return 1;
        }
    }
    snprintf(g_job.created[g_job.ncreated++], sizeof(g_job.created[0]), "%s", dst);
    int ok = copy_tree(src, dst, buf);
    if (ok && g_job.op == JOB_MOVE) {
        ok = remove_tree(src, 0);
        fs_tell_changed(src, dst);
        g_job.ncreated--;  /* the copy is now the only one: keep it */
    }
    return ok;
}

static void *job_main(void *arg)
{
    (void)arg;
    char *buf = g_job.op == JOB_DELETE ? NULL : malloc(COPY_BUF);
    int ok = 1;
    if (g_job.op == JOB_EXTRACT) ok = g_job.fn();
    if (g_job.op != JOB_DELETE && !buf) {
        job_fail("out of memory%s%s", "", "");
        ok = 0;
    }
    for (int i = 0; ok && g_job.op != JOB_EXTRACT && i < g_job.n && !g_job.cancel; i++) {
        const char *src = g_job.paths[i];
        int token = g_job.op == JOB_COPY ? 0 : let_go(src);
        if (token < 0) {
            job_fail("a torrent is using %s%s", src, "");
            ok = 0;
        } else {
            ok = job_item(src, buf);
        }
        let_go_end(token);
    }
    if (g_job.cancel && g_job.op != JOB_DELETE && g_job.op != JOB_EXTRACT)
        for (int i = 0; i < g_job.ncreated; i++) remove_tree(g_job.created[i], 0);
    free(buf);
    pthread_mutex_lock(&g_job.lock);
    g_job.state = g_job.cancel ? JS_CANCELLED : ok && !g_job.error[0] ? JS_DONE : JS_FAILED;
    g_job.current[0] = 0;
    pthread_mutex_unlock(&g_job.lock);
    static const char *names[] = { "copy", "move", "delete", "extraction" }, *states[] = { "", "done", "failed", "cancelled" };
    log_line("fs: %s of %d item(s) %s%s%s", names[g_job.op], g_job.n, states[g_job.state], g_job.error[0] ? ": " : "",
             g_job.error);
    return NULL;
}

static int job_start(int op, const char *const *paths, int n, const char *to, char *err, size_t errn)
{
    char resolved[FS_PATH_MAX], dir[FS_PATH_MAX] = "";
    if (n <= 0 || n > JOB_MAX) {
        snprintf(err, errn, "nothing selected, or too many items");
        return 0;
    }
    pthread_mutex_lock(&g_job.lock);
    int running = g_job.present && g_job.state == JS_RUNNING;
    pthread_mutex_unlock(&g_job.lock);
    if (running) {
        snprintf(err, errn, "another file operation is running");
        return 0;
    }
    if (op != JOB_DELETE) {
        struct stat st;
        if (!fs_resolve(to, dir, sizeof(dir)) || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
            snprintf(err, errn, "the target folder is outside the allowed drives");
            return 0;
        }
    }
    if (g_job.has_thread) {
        pthread_join(g_job.thread, NULL);
        g_job.has_thread = 0;
    }
    static char checked[JOB_MAX][FS_PATH_MAX];
    for (int i = 0; i < n; i++) {
        if (!fs_resolve(paths[i], resolved, sizeof(resolved))) {
            snprintf(err, errn, "an item is outside the allowed drives");
            return 0;
        }
        if (op != JOB_COPY && fs_is_root(resolved)) {
            snprintf(err, errn, "a drive itself cannot be moved or deleted");
            return 0;
        }
        if (op != JOB_COPY && busy(resolved)) {
            snprintf(err, errn, "a download or an installation is using %s", resolved);
            return 0;
        }
        if (op != JOB_DELETE && inside(dir, resolved)) {
            snprintf(err, errn, "a folder cannot go inside itself");
            return 0;
        }
        snprintf(checked[i], FS_PATH_MAX, "%s", resolved);
    }
    pthread_mutex_lock(&g_job.lock);
    g_job.present = 1;
    g_job.state = JS_RUNNING;
    g_job.op = op;
    g_job.n = n;
    for (int i = 0; i < n; i++) memcpy(g_job.paths[i], checked[i], FS_PATH_MAX);
    snprintf(g_job.to, sizeof(g_job.to), "%s", dir);
    g_job.done = 0;
    g_job.total = 0;
    g_job.current[0] = g_job.error[0] = g_job.code[0] = 0;
    g_job.cancel = 0;
    g_job.ncreated = 0;
    pthread_mutex_unlock(&g_job.lock);
    long long total = 0;
    for (int i = 0; i < n; i++) total += measure(checked[i], op == JOB_DELETE);
    g_job.total = total;
    if (!thread_start(&g_job.thread, job_main, NULL, "file job")) {
        g_job.state = JS_FAILED;
        snprintf(err, errn, "could not start the job");
        return 0;
    }
    g_job.has_thread = 1;
    log_line("fs: %s of %d item(s)%s%s started", op == JOB_COPY ? "copy" : op == JOB_MOVE ? "move" : "delete", n,
             op == JOB_DELETE ? "" : " to ", op == JOB_DELETE ? "" : dir);
    return 1;
}

int fs_job_begin(const char *path, const char *to, char *err, size_t errn)
{
    pthread_mutex_lock(&g_job.lock);
    int running = g_job.present && g_job.state == JS_RUNNING;
    pthread_mutex_unlock(&g_job.lock);
    if (running) {
        snprintf(err, errn, "another file operation is running");
        return 0;
    }
    if (g_job.has_thread) pthread_join(g_job.thread, NULL);
    g_job.has_thread = 0;
    pthread_mutex_lock(&g_job.lock);
    g_job.present = 1;
    g_job.state = JS_RUNNING;
    g_job.op = JOB_EXTRACT;
    g_job.n = 1;
    snprintf(g_job.paths[0], FS_PATH_MAX, "%s", path);
    snprintf(g_job.to, sizeof(g_job.to), "%s", to);
    g_job.done = g_job.total = 0;
    g_job.current[0] = g_job.error[0] = g_job.code[0] = 0;
    g_job.cancel = g_job.ncreated = 0;
    pthread_mutex_unlock(&g_job.lock);
    return 1;
}

int fs_job_launch(int (*fn)(void), char *err, size_t errn)
{
    g_job.fn = fn;
    if (!thread_start(&g_job.thread, job_main, NULL, "file job")) {
        g_job.state = JS_FAILED;
        snprintf(err, errn, "could not start the job");
        return 0;
    }
    g_job.has_thread = 1;
    return 1;
}

void fs_job_total(long long total)
{
    pthread_mutex_lock(&g_job.lock);
    g_job.total = total;
    pthread_mutex_unlock(&g_job.lock);
}

void fs_job_add(long long n)
{
    job_add_done(n);
}

void fs_job_current(const char *path)
{
    job_set_current(path);
}

int fs_job_cancelled(void)
{
    return g_job.cancel;
}

void fs_job_error(const char *code, const char *msg)
{
    pthread_mutex_lock(&g_job.lock);
    if (!g_job.error[0]) {
        snprintf(g_job.error, sizeof(g_job.error), "%s", msg);
        snprintf(g_job.code, sizeof(g_job.code), "%s", code);
    }
    pthread_mutex_unlock(&g_job.lock);
}

void fs_job_failure(char *code, size_t coden, char *msg, size_t msgn)
{
    pthread_mutex_lock(&g_job.lock);
    snprintf(code, coden, "%s", g_job.code);
    snprintf(msg, msgn, "%s", g_job.error);
    pthread_mutex_unlock(&g_job.lock);
}

int fs_job_running(void)
{
    pthread_mutex_lock(&g_job.lock);
    int running = g_job.present && g_job.state == JS_RUNNING;
    pthread_mutex_unlock(&g_job.lock);
    return running;
}

int fs_path_busy(const char *path)
{
    return busy(path);
}

int fs_is_fat32(const char *path)
{
#ifdef __PROSPERO__
    struct statfs sf;
    return statfs(path, &sf) == 0 && strstr(sf.f_fstypename, "msdos") != NULL;
#else
    (void)path;
    return 0;
#endif
}

int fs_writes_in_order(const char *path, char *type, size_t n)
{
    /* USB drives on the PS5 are exFAT or FAT32, whatever their type is called */
    int usb = !strncmp(path, "/mnt/usb", 8);
#ifdef __PROSPERO__
    struct statfs sf;
    snprintf(type, n, "%s", statfs(path, &sf) == 0 ? sf.f_fstypename : "unknown");
#else
    snprintf(type, n, "%s", "host");
    if (getenv("PS5DM_IN_ORDER")) usb = 1;
#endif
    return usb || strstr(type, "exfat") || strstr(type, "msdos");
}

void fs_free_name(const char *dir, const char *base, char *out, size_t n)
{
    free_target(dir, base, out, n);
}

void fs_remove_tree(const char *path)
{
    remove_tree(path, 0);
}

int fs_paste(int move, const char *const *paths, int n, const char *to, char *err, size_t errn)
{
    return job_start(move ? JOB_MOVE : JOB_COPY, paths, n, to, err, errn);
}

int fs_delete(const char *const *paths, int n, char *err, size_t errn)
{
    return job_start(JOB_DELETE, paths, n, NULL, err, errn);
}

void fs_job_cancel(void)
{
    g_job.cancel = 1;
}

void fs_job_json(jb_t *b)
{
    static const char *ops[] = { "copy", "move", "delete", "extract" }, *states[] = { "running", "done", "failed", "cancelled" };
    pthread_mutex_lock(&g_job.lock);
    if (!g_job.present) {
        jb_printf(b, "\"job\":null");
    } else {
        jb_printf(b, "\"job\":{\"op\":\"%s\",\"state\":\"%s\",\"count\":%d,\"total\":%lld,\"done\":%lld,\"current\":",
                  ops[g_job.op], states[g_job.state], g_job.n, g_job.total, g_job.done);
        jb_str(b, g_job.current);
        jb_printf(b, ",\"to\":");
        jb_str(b, g_job.to);
        jb_printf(b, ",\"path\":");
        jb_str(b, g_job.n ? g_job.paths[0] : "");
        jb_printf(b, ",\"code\":\"%s\",\"error\":", g_job.code);
        jb_str(b, g_job.error);
        jb_printf(b, "}");
    }
    pthread_mutex_unlock(&g_job.lock);
}

void fs_stop(void)
{
    g_job.cancel = 1;
    if (g_job.has_thread) {
        pthread_join(g_job.thread, NULL);
        g_job.has_thread = 0;
    }
}
