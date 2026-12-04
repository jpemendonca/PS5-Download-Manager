/* The newer-version rule, and an update walked end to end against a stand-in GitHub and loader */
#include "update.h"
#include "util.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_checks, g_failures;

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static char g_elf[4096];
static int g_web_fd, g_loader_fd;
static long long g_loader_got;
static int g_loader_elf;

static int listen_on(int port, int *bound)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    struct sockaddr_in a;
    socklen_t n = sizeof(a);
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_port = htons((unsigned short)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 8) != 0) return -1;
    getsockname(fd, (struct sockaddr *)&a, &n);
    if (bound) *bound = ntohs(a.sin_port);
    return fd;
}

/* GitHub: the latest release's JSON and its ELF */
static void *web_thread(void *arg)
{
    (void)arg;
    int c;
    while ((c = accept(g_web_fd, NULL, NULL)) >= 0) {
        char req[2048] = "", head[256];
        ssize_t r = recv(c, req, sizeof(req) - 1, 0);
        if (r > 0) req[r] = 0;
        const char *body = "not found";
        size_t len = strlen(body);
        int status = 404;
        if (!strncmp(req, "GET /latest ", 12)) {
            body = "{\"url\":\"x\",\"author\":{\"tag_name\":\"v0.0.1\"},\"tag_name\":\"v9.9.9\",\"assets\":[]}";
            len = strlen(body);
            status = 200;
        } else if (!strncmp(req, "GET /download/v9.9.9/PS5-Download-Manager.elf ", 46)) {
            body = g_elf;
            len = sizeof(g_elf);
            status = 200;
        }
        int n = snprintf(head, sizeof(head), "HTTP/1.1 %d X\r\nContent-Length: %zu\r\nContent-Type: application/octet-stream\r\nConnection: close\r\n\r\n",
                         status, len);
        if (send(c, head, (size_t)n, 0) == n) {
            size_t off = 0;
            ssize_t w;
            while (off < len && (w = send(c, body + off, len - off, 0)) > 0) off += (size_t)w;
        }
        close(c);
    }
    return NULL;
}

/* The payload loader on port 9021: reads one payload to its end */
static void *loader_thread(void *arg)
{
    (void)arg;
    int c = accept(g_loader_fd, NULL, NULL);
    char buf[1024];
    ssize_t r;
    while (c >= 0 && (r = recv(c, buf, sizeof(buf), 0)) > 0) {
        if (g_loader_got == 0) g_loader_elf = r >= 4 && !memcmp(buf, "\177ELF", 4);
        g_loader_got += r;
    }
    if (c >= 0) close(c);
    return NULL;
}

static int says(const char *text)
{
    jb_t b;
    jb_init(&b);
    upd_json(&b);
    int found = strstr(b.buf, text) != NULL;
    jb_free(&b);
    return found;
}

static int wait_for(const char *text, int ms)
{
    for (int t = 0; t < ms; t += 100) {
        if (says(text)) return 1;
        sleep_ms(100);
    }
    return 0;
}

static void test_upd_newer_compares_numbers_not_text(void)
{
    /* arrange, act, assert */
    check(upd_newer("v1.0.10", "1.0.9"), "1.0.10 is newer than 1.0.9");
    check(upd_newer("v2.0.0", "1.9.9-test"), "a major step is newer, the label ignored");
    check(!upd_newer("v1.0.2", "1.0.2"), "the same version is not newer");
    check(!upd_newer("v1.0.2", "1.0.2-test"), "a test build of the same version is not behind");
    check(!upd_newer("v1.0.1", "1.0.2"), "an older release is not newer");
    check(!upd_newer("", "1.0.2"), "no version is not newer");
}

static void test_upd_install_new_release_reaches_the_loader(void)
{
    /* arrange */
    char base[64], err[200] = "";
    int port = 0;
    pthread_t web, loader;
    memset(g_elf, 'x', sizeof(g_elf));
    memcpy(g_elf, "\177ELF", 4);
    g_web_fd = listen_on(0, &port);
    g_loader_fd = listen_on(9021, NULL);
    snprintf(base, sizeof(base), "http://127.0.0.1:%d", port);
    setenv("PS5DM_UPDATE_BASE", base, 1);
    pthread_create(&web, NULL, web_thread, NULL);
    if (g_loader_fd >= 0) pthread_create(&loader, NULL, loader_thread, NULL);
    upd_init();
    int early = upd_install(err, sizeof(err));
    /* act */
    upd_check();
    int seen = wait_for("\"latest\":\"9.9.9\",\"newer\":true", 5000);
    int asked = upd_install(err, sizeof(err));
    int sent = wait_for("\"state\":\"sent\"", 5000);
    if (g_loader_fd >= 0) pthread_join(loader, NULL);
    int again = upd_install(err, sizeof(err));
    /* assert */
    check(!early, "nothing is installed before a newer release is known");
    check(seen, "the release's tag is read, not the one nested in author");
    check(asked && sent, "the update is downloaded and sent");
    check(g_loader_fd >= 0 && g_loader_elf && g_loader_got == (long long)sizeof(g_elf), "the loader gets the whole ELF");
    check(!again && strstr(err, "already"), "a second update is refused while the first is on its way");
    upd_stop();
    shutdown(g_web_fd, SHUT_RDWR);
    close(g_web_fd);
    pthread_join(web, NULL);
    if (g_loader_fd >= 0) close(g_loader_fd);
}

int main(void)
{
    test_upd_newer_compares_numbers_not_text();
    test_upd_install_new_release_reaches_the_loader();
    printf("test_update: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
