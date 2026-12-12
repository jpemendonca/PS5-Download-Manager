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

static int starts_with(const char *path, const char *text)
{
    char buf[64] = "";
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    return strncmp(buf, text, strlen(text)) == 0;
}

static void test_upd_replace_copies_only_older_copies_of_this_payload(void)
{
    /* arrange */
    char usb[300], lib[300], deep[300], nested[300], auto_dir[300], cmd[1200], p[400], src[300];
    snprintf(usb, sizeof(usb), "%s/usb0", g_root);
    snprintf(lib, sizeof(lib), "%s/usb0/pldmgr", g_root);
    snprintf(nested, sizeof(nested), "%s/local/slot1", lib);
    snprintf(deep, sizeof(deep), "%s/a/b/c", lib);
    snprintf(auto_dir, sizeof(auto_dir), "%s/ps5_autoloader", lib);
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s' '%s' '%s' '%s/sub'", nested, deep, auto_dir, usb);
    if (system(cmd) != 0) return;
    snprintf(src, sizeof(src), "%s/new.elf", g_root);
    FILE *f = fopen(src, "wb");
    if (f) {
        fputs("NEWCOPY", f);
        fclose(f);
    }
    const char *old_sig = "ps5dm-ok", *name = "PS5 Download Manager";
    snprintf(p, sizeof(p), "%s/PS5-Download-Manager.elf", usb);
    make_elf(p, old_sig, name);
    snprintf(p, sizeof(p), "%s/other.elf", usb);
    make_elf(p, name, NULL);
    snprintf(p, sizeof(p), "%s/newer.elf", usb);
    make_elf(p, "ps5dm-ok ps5dm-version:", "PS5 Download Manager ps5dm-version:9.0.0");
    snprintf(p, sizeof(p), "%s/same.elf", usb);
    make_elf(p, old_sig, "PS5 Download Manager ps5dm-version:1.4.0-test");
    snprintf(p, sizeof(p), "%s/marked.elf", usb);
    make_elf(p, old_sig, "PS5 Download Manager ps5dm-version:1.3.5");
    /* A version mark straddling the 64 KB scan chunk boundary is still read in full */
    snprintf(p, sizeof(p), "%s/boundary.elf", usb);
    make_elf(p, old_sig, name);
    {
        FILE *bf = fopen(p, "r+b");
        if (bf) {
            fseek(bf, 65536 - 10, SEEK_SET);
            fwrite("ps5dm-version:9.0.0", 1, 19, bf);
            fclose(bf);
        }
    }
    snprintf(p, sizeof(p), "%s/sub/below.elf", usb);
    make_elf(p, old_sig, name);
    snprintf(p, sizeof(p), "%s/dm.ELF", nested);
    make_elf(p, old_sig, name);
    snprintf(p, sizeof(p), "%s/too_deep.elf", deep);
    make_elf(p, old_sig, name);
    snprintf(p, sizeof(p), "%s/auto.elf", auto_dir);
    make_elf(p, old_sig, name);
    const char *dirs[] = { usb, lib };
    const int depths[] = { 0, 2 };
    /* act */
    int n = upd_replace_copies(dirs, depths, 2, src, "1.4.0");
    /* assert */
    check(n == 3, "three older copies replaced");
    snprintf(p, sizeof(p), "%s/PS5-Download-Manager.elf", usb);
    check(starts_with(p, "NEWCOPY"), "a copy from before the version mark is replaced");
    snprintf(p, sizeof(p), "%s/marked.elf", usb);
    check(starts_with(p, "NEWCOPY"), "a marked older copy is replaced");
    snprintf(p, sizeof(p), "%s/dm.ELF", nested);
    check(starts_with(p, "NEWCOPY"), "a copy two folders down is replaced");
    snprintf(p, sizeof(p), "%s/other.elf", usb);
    check(starts_with(p, "\x7f" "ELF"), "another payload is left alone");
    snprintf(p, sizeof(p), "%s/newer.elf", usb);
    check(starts_with(p, "\x7f" "ELF"), "a newer copy is left alone");
    snprintf(p, sizeof(p), "%s/boundary.elf", usb);
    check(starts_with(p, "\x7f" "ELF"), "a newer copy with its version mark across a chunk boundary is left alone");
    snprintf(p, sizeof(p), "%s/same.elf", usb);
    check(starts_with(p, "\x7f" "ELF"), "the same version is left alone");
    snprintf(p, sizeof(p), "%s/sub/below.elf", usb);
    check(starts_with(p, "\x7f" "ELF"), "folders below a depth-0 place are not searched");
    snprintf(p, sizeof(p), "%s/too_deep.elf", deep);
    check(starts_with(p, "\x7f" "ELF"), "three folders down is too deep");
    snprintf(p, sizeof(p), "%s/auto.elf", auto_dir);
    check(starts_with(p, "\x7f" "ELF"), "the autoloader's folder is left alone");
}

/* Payload Manager's upload: takes one file, stores it in g_slot_file and answers g_answer */
static char g_slot_file[400], g_request[2048];
static const char *g_answer;
static int g_listen, g_uploads;

static void *fake_payload_manager(void *arg)
{
    (void)arg;
    static char buf[300 * 1024];
    int fd;
    while ((fd = accept(g_listen, NULL, NULL)) >= 0) {
        size_t got = 0, want = sizeof(buf) - 1;
        char *body = NULL;
        while (got < want) {
            ssize_t r = recv(fd, buf + got, want - got, 0);
            if (r <= 0) break;
            got += (size_t)r;
            buf[got] = 0;
            if (!body && (body = strstr(buf, "\r\n\r\n")) != NULL) {
                body += 4;
                want = (size_t)(body - buf) + (size_t)atol(strstr(buf, "Content-Length: ") + 16);
                snprintf(g_request, sizeof(g_request), "%.*s", (int)(body - buf), buf);
            }
        }
        g_uploads++;
        FILE *f = body && !strncmp(g_answer, "HTTP/1.1 200", 12) ? fopen(g_slot_file, "wb") : NULL;
        if (f) {
            fwrite(body, 1, got - (size_t)(body - buf), f);
            fclose(f);
        }
        if (send(fd, g_answer, strlen(g_answer), 0) < 0) printf("the fake Payload Manager could not answer\n");
        close(fd);
    }
    return NULL;
}

static void test_upd_replace_in_payload_manager_uploads_over_the_older_copy(void)
{
    /* arrange */
    char local[300], cmd[1200], src[300], p[400], second[400];
    snprintf(local, sizeof(local), "%s/local", g_root);
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s/dm' '%s/dm-2' '%s/other'", local, local, local);
    if (system(cmd) != 0) return;
    snprintf(src, sizeof(src), "%s/new2.elf", g_root);
    make_elf(src, "ps5dm-ok", "PS5 Download Manager ps5dm-version:1.4.0");
    char unmarked[300];
    snprintf(unmarked, sizeof(unmarked), "%s/new_unmarked.elf", g_root);
    make_elf(unmarked, "ps5dm-ok", "PS5 Download Manager");
    snprintf(g_slot_file, sizeof(g_slot_file), "%s/dm/PS5 DM.elf", local);
    make_elf(g_slot_file, "ps5dm-ok", "PS5 Download Manager ps5dm-version:1.2.99");
    snprintf(second, sizeof(second), "%s/dm-2/PS5 DM.elf", local);
    make_elf(second, "ps5dm-ok", "PS5 Download Manager");
    snprintf(p, sizeof(p), "%s/other/other.elf", local);
    make_elf(p, "PS5 Download Manager", NULL);
    struct sockaddr_in a;
    socklen_t al = sizeof(a);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    g_listen = socket(AF_INET, SOCK_STREAM, 0);
    pthread_t th;
    if (bind(g_listen, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(g_listen, 4) != 0 ||
        getsockname(g_listen, (struct sockaddr *)&a, &al) != 0) {
        check(0, "the fake Payload Manager listens");
        return;
    }
    int port = ntohs(a.sin_port);
    g_answer = "HTTP/1.1 403 Forbidden\r\n\r\n";
    pthread_create(&th, NULL, fake_payload_manager, NULL);
    /* act */
    int refused = upd_replace_in_payload_manager(local, port, src, "1.4.0");
    g_answer = "HTTP/1.1 200 OK\r\n\r\nOK";
    int unmarked_done = upd_replace_in_payload_manager(local, port, unmarked, "1.3.0");
    int done = upd_replace_in_payload_manager(local, port, src, "1.4.0");
    int again = upd_replace_in_payload_manager(local, port, src, "1.4.0");
    shutdown(g_listen, SHUT_RDWR);
    close(g_listen);
    pthread_join(th, NULL);
    /* assert */
    check(refused == 0, "a refused upload is not counted");
    check(unmarked_done == 1, "an update to an unmarked release (like 1.3.0) still verifies by file match");
    check(done == 1, "the older copy is replaced");
    check(again == 0 && g_uploads == 3, "nothing is sent once the copy is up to date");
    check(strstr(g_request, "POST /manage:upload?filename=PS5%20DM.elf&mode=replace HTTP/1.1") != NULL, "the same file name, encoded");
    check(strstr(g_request, "X-PLDMGR-Request: 1") != NULL, "the header Payload Manager asks for");
    snprintf(cmd, sizeof(cmd), "cmp -s '%s' '%s'", src, g_slot_file);
    check(system(cmd) == 0, "the whole file arrives");
    check(upd_replace_in_payload_manager(local, 1, src, "1.5.0") == 0, "without Payload Manager nothing changes");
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
    test_upd_replace_copies_only_older_copies_of_this_payload();
    test_upd_replace_in_payload_manager_uploads_over_the_older_copy();
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_update: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
