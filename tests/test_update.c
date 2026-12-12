/* Self-update: versions, GitHub's answer and the file check */
#include "log.h"
#include "update.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_checks, g_failures;
static char g_root[256];

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static const char *k_release =
    "{\"tag_name\":\"v1.3.0\",\"name\":\"1.3.0\",\"body\":\"notes\",\"author\":{\"name\":\"x\"},\"assets\":["
    "{\"name\":\"notes.txt\",\"browser_download_url\":\"https://github.com/o/r/releases/download/v1.3.0/notes.txt\",\"digest\":\"sha256:00\"},"
    "{\"name\":\"PS5-Download-Manager.elf\",\"size\":1381768,\"digest\":\"sha256:20EB94631A785F6D88048E96E4695C24887E9307FD4A6910333FF864613AC31B\","
    "\"browser_download_url\":\"https://github.com/o/r/releases/download/v1.3.0/PS5-Download-Manager.elf\"}]}";

static void test_upd_version_cmp_numbers_compare_as_numbers(void)
{
    /* arrange, act, assert */
    check(upd_version_cmp("v1.10.0", "1.9.9") > 0, "1.10.0 is newer than 1.9.9");
    check(upd_version_cmp("1.2.0", "v1.2.0") == 0, "a leading v does not count");
    check(upd_version_cmp("1.2.0-report", "1.2.0") == 0, "a label is not compared");
    check(upd_version_cmp("1.2", "1.2.1") < 0, "a missing number is 0");
}

static void test_upd_parse_release_finds_the_payload_asset(void)
{
    /* arrange */
    char tag[64], url[512], sha[65], err[192];
    /* act */
    int ok = upd_parse_release(k_release, tag, sizeof(tag), url, sizeof(url), sha, sizeof(sha), err, sizeof(err));
    /* assert */
    check(ok && !strcmp(tag, "v1.3.0"), "the tag is read");
    check(ok && strstr(url, "/PS5-Download-Manager.elf") != NULL, "the ELF's link is taken, not another asset's");
    check(ok && !strcmp(sha, "20eb94631a785f6d88048e96e4695c24887e9307fd4a6910333ff864613ac31b"), "the SHA-256 is read in lower case");
}

static void test_upd_parse_release_without_digest_is_refused(void)
{
    /* arrange */
    char tag[64], url[512], sha[65], err[192] = "";
    const char *no_digest = "{\"tag_name\":\"v1.3.0\",\"assets\":[{\"name\":\"PS5-Download-Manager.elf\","
                            "\"browser_download_url\":\"https://github.com/o/r/releases/download/v1.3.0/PS5-Download-Manager.elf\"}]}";
    const char *no_asset = "{\"tag_name\":\"v1.3.0\",\"assets\":[]}";
    /* act */
    int a = upd_parse_release(no_digest, tag, sizeof(tag), url, sizeof(url), sha, sizeof(sha), err, sizeof(err));
    int b = upd_parse_release(no_asset, tag, sizeof(tag), url, sizeof(url), sha, sizeof(sha), err, sizeof(err));
    /* assert */
    check(!a, "a release without a SHA-256 is not used");
    check(!b && strstr(err, "no PS5-Download-Manager.elf"), "a release without the ELF says so");
}

static void test_upd_file_ok_checks_magic_size_and_sum(void)
{
    /* arrange */
    char path[300], err[192];
    snprintf(path, sizeof(path), "%s/p.elf", g_root);
    FILE *f = fopen(path, "wb");
    static unsigned char data[200 * 1024];
    memset(data, 0x5a, sizeof(data));
    memcpy(data, "\x7f" "ELF", 4);
    fwrite(data, 1, sizeof(data), f);
    fclose(f);
    char cmd[400], sum[80] = "";
    snprintf(cmd, sizeof(cmd), "sha256sum '%s'", path);
    FILE *p = popen(cmd, "r");
    if (p && fgets(sum, sizeof(sum), p)) sum[64] = 0;
    if (p) pclose(p);
    /* act */
    int good = upd_file_ok(path, sum, err, sizeof(err));
    int wrong_sum = upd_file_ok(path, "0000000000000000000000000000000000000000000000000000000000000000", err, sizeof(err));
    data[0] = 'X';
    f = fopen(path, "wb");
    fwrite(data, 1, sizeof(data), f);
    fclose(f);
    int not_elf = upd_file_ok(path, sum, err, sizeof(err));
    /* assert */
    check(strlen(sum) == 64, "sha256sum gave a sum");
    check(good, "an ELF with the right SHA-256 is accepted");
    check(!wrong_sum, "a wrong SHA-256 is refused");
    check(!not_elf && strstr(err, "not an ELF"), "a file that is not an ELF is refused");
}

/* An ELF of 120 KB holding the given strings */
static void make_elf(const char *path, const char *a, const char *b)
{
    static char buf[120 * 1024];
    memset(buf, 'x', sizeof(buf));
    memcpy(buf, "\x7f" "ELF", 4);
    if (a) memcpy(buf + 1000, a, strlen(a));
    if (b) memcpy(buf + 5000, b, strlen(b));
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fwrite(buf, 1, sizeof(buf), f);
    fclose(f);
}

/* Fake elfldr: accepts raw ELF bytes on TCP and writes the last received copy to g_received */
static char g_received[400];
static int g_listen, g_launches;

static void *fake_elfldr(void *arg)
{
    (void)arg;
    static char buf[16384];
    int fd;
    while ((fd = accept(g_listen, NULL, NULL)) >= 0) {
        FILE *f = fopen(g_received, "wb");
        ssize_t r;
        while ((r = recv(fd, buf, sizeof(buf), 0)) > 0)
            if (f) fwrite(buf, 1, (size_t)r, f);
        if (f) fclose(f);
        close(fd);
        g_launches++;
    }
    return NULL;
}

static void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static void test_upd_handoff_to_sends_newer_staged_copy_to_loader(void)
{
    /* arrange */
    char udir[300], elf[400], vpath[400], cmd[1000];
    snprintf(udir, sizeof(udir), "%s/update", g_root);
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", udir);
    if (system(cmd) != 0) return;
    snprintf(elf, sizeof(elf), "%s/PS5-Download-Manager.elf", udir);
    snprintf(vpath, sizeof(vpath), "%s/version.txt", udir);
    snprintf(g_received, sizeof(g_received), "%s/received.elf", g_root);

    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_listen = socket(AF_INET, SOCK_STREAM, 0);
    pthread_t th;
    if (bind(g_listen, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(g_listen, 4) != 0 ||
        getsockname(g_listen, (struct sockaddr *)&a, &al) != 0) {
        check(0, "the fake elfldr listens");
        return;
    }
    int port = ntohs(a.sin_port);
    pthread_create(&th, NULL, fake_elfldr, NULL);

    /* act & assert: empty update dir does nothing */
    check(upd_handoff_to(udir, port) == 0, "empty update dir does not hand over");

    /* newer copy with embedded version mark straddling the 64 KB chunk boundary */
    make_elf(elf, "ps5dm-ok", "PS5 Download Manager");
    {
        FILE *bf = fopen(elf, "r+b");
        if (bf) {
            fseek(bf, 65536 - 10, SEEK_SET);
            fwrite("ps5dm-version:9.0.0", 1, 19, bf);
            fclose(bf);
        }
    }
    check(upd_handoff_to(udir, port) == 1, "a newer marked copy hands over");
    snprintf(cmd, sizeof(cmd), "cmp -s '%s' '%s'", elf, g_received);
    check(system(cmd) == 0, "the exact ELF reaches the loader");

    /* newer copy without embedded mark (1.3.0), identified by version.txt */
    make_elf(elf, "ps5dm-ok", "PS5 Download Manager");
    write_text(vpath, "9.1.0\n");
    check(upd_handoff_to(udir, port) == 1, "a newer unmarked copy uses version.txt");

    /* loader unavailable does not fail startup */
    check(upd_handoff_to(udir, 1) == 0, "without a loader on the port, startup continues");

    /* foreign ELF is ignored even with version.txt */
    make_elf(elf, "not-ours", "PS5 Download Manager");
    check(upd_handoff_to(udir, port) == 0, "another payload is never handed over");

    /* same version does not loop */
    make_elf(elf, "ps5dm-ok", "PS5 Download Manager ps5dm-version:1.3.0");
    write_text(vpath, "9.9.9\n");
    check(upd_handoff_to(udir, port) == 0, "embedded version takes precedence and same version does not hand over");

    /* stale older staged copy is cleaned up */
    make_elf(elf, "ps5dm-ok", "PS5 Download Manager ps5dm-version:0.1.0");
    write_text(vpath, "0.1.0\n");
    check(upd_handoff_to(udir, port) == 0, "an older staged copy does not hand over");
    check(access(elf, F_OK) != 0 && access(vpath, F_OK) != 0, "an older staged copy is removed");

    shutdown(g_listen, SHUT_RDWR);
    close(g_listen);
    pthread_join(th, NULL);
    check(g_launches == 2, "only the two newer valid copies were sent to the loader");
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_update_XXXXXX", logp[300], cmd[300];
    if (!mkdtemp(tmpl)) return 1;
    snprintf(g_root, sizeof(g_root), "%s", tmpl);
    snprintf(logp, sizeof(logp), "%s/log.txt", g_root);
    log_init(logp);
    test_upd_version_cmp_numbers_compare_as_numbers();
    test_upd_parse_release_finds_the_payload_asset();
    test_upd_parse_release_without_digest_is_refused();
    test_upd_file_ok_checks_magic_size_and_sum();
    test_upd_handoff_to_sends_newer_staged_copy_to_loader();
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_update: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
