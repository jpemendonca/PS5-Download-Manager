/* Self-update: versions, GitHub's answer and the file check */
#include "log.h"
#include "update.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void test_upd_is_test_build_label_marks_it(void)
{
    /* arrange, act, assert */
    check(upd_is_test_build("1.2.0-report-saved"), "a labelled version is a test build");
    check(!upd_is_test_build("1.2.0") && !upd_is_test_build("v1.3.0"), "a release is not");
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

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_update_XXXXXX", logp[300], cmd[300];
    if (!mkdtemp(tmpl)) return 1;
    snprintf(g_root, sizeof(g_root), "%s", tmpl);
    snprintf(logp, sizeof(logp), "%s/log.txt", g_root);
    log_init(logp);
    test_upd_version_cmp_numbers_compare_as_numbers();
    test_upd_is_test_build_label_marks_it();
    test_upd_parse_release_finds_the_payload_asset();
    test_upd_parse_release_without_digest_is_refused();
    test_upd_file_ok_checks_magic_size_and_sum();
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_update: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
