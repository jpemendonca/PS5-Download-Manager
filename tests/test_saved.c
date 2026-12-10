/* Saved links, on a temporary folder */
#include "fs.h"
#include "json.h"
#include "log.h"
#include "saved.h"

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

static int saved_say(const char *text)
{
    jb_t b;
    jb_init(&b);
    saved_json(&b);
    int found = strstr(b.buf, text) != NULL;
    jb_free(&b);
    return found;
}

/* The "downloaded" time of the link with this description, or -1 */
static long long downloaded_at(const char *note)
{
    char want[300];
    jb_t b;
    jb_init(&b);
    saved_json(&b);
    snprintf(want, sizeof(want), "\"note\":\"%s\"", note);
    const char *p = strstr(b.buf, want);
    p = p ? strstr(p, "\"downloaded\":") : NULL;
    long long t = p ? atoll(p + 13) : -1;
    jb_free(&b);
    return t;
}

static int log_says(const char *text)
{
    static char buf[8192];
    char path[300];
    snprintf(path, sizeof(path), "%s/log.txt", g_root);
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(buf, 1, sizeof(buf) - 1, f) : 0;
    if (f) fclose(f);
    buf[n] = 0;
    return strstr(buf, text) != NULL;
}

static void test_saved_add_link_survives_a_restart(void)
{
    /* arrange */
    char err[128];
    saved_init(g_root);
    /* act */
    int a = saved_add("  https://files.example.org/game.pkg?token=secret \n", "My game", err, sizeof(err));
    int b = saved_add("magnet:?xt=urn:btih:abcdef", "", err, sizeof(err));
    saved_init(g_root);
    /* assert */
    check(a > 0 && b > a, "each link gets a new id");
    check(saved_say("\"url\":\"https://files.example.org/game.pkg?token=secret\",\"note\":\"My game\""), "the link is kept whole, without the spaces around it");
    check(saved_say("\"note\":\"\""), "a link without a description is kept");
    check(saved_say("{\"id\":2"), "the links survive a restart");
    check(!log_says("secret") && !log_says("abcdef"), "the log never has a query or a magnet's hash");
}

static void test_saved_add_bad_link_is_refused(void)
{
    /* arrange */
    char err[128] = "", note[SAVED_NOTE_MAX + 2];
    memset(note, 'x', sizeof(note) - 1);
    note[sizeof(note) - 1] = 0;
    /* act */
    int ftp = saved_add("ftp://example.org/file", "x", err, sizeof(err));
    int empty = saved_add("   ", "x", err, sizeof(err));
    int long_note = saved_add("https://example.org/f", note, err, sizeof(err));
    /* assert */
    check(!ftp && !empty, "only http, https and magnet links are saved");
    check(!long_note && strstr(err, "too long"), "a description over the limit is refused");
}

static void test_saved_edit_mark_and_remove_change_the_list(void)
{
    /* arrange */
    char err[128];
    saved_init(g_root);
    int id = saved_add("https://example.org/a.zip", "first", err, sizeof(err));
    /* act */
    int edited = saved_edit(id, "https://example.org/b.zip", "second", err, sizeof(err));
    int marked = saved_mark_downloaded(id);
    saved_init(g_root);
    /* assert */
    check(edited && saved_say("\"url\":\"https://example.org/b.zip\",\"note\":\"second\""), "an edit changes the link and its description");
    check(marked && downloaded_at("second") > 0, "a downloaded link keeps when it was sent");
    check(!saved_edit(9999, "https://example.org/c", "", err, sizeof(err)), "an unknown id cannot be edited");
    check(saved_remove(id) && !saved_say("b.zip"), "a removed link leaves the list");
    check(!saved_remove(id), "a link is removed once");
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_saved_XXXXXX", logp[300], cmd[300];
    if (!mkdtemp(tmpl)) return 1;
    snprintf(g_root, sizeof(g_root), "%s", tmpl);
    snprintf(logp, sizeof(logp), "%s/log.txt", g_root);
    log_init(logp);
    test_saved_add_link_survives_a_restart();
    test_saved_add_bad_link_is_refused();
    test_saved_edit_mark_and_remove_change_the_list();
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_saved: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
