/* Settings, on a temporary folder */
#include "fs.h"
#include "json.h"
#include "log.h"
#include "settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

static int settings_say(const char *text)
{
    jb_t b;
    jb_init(&b);
    settings_json(&b);
    int found = strstr(b.buf, text) != NULL;
    jb_free(&b);
    return found;
}

static void test_settings_survive_a_restart_and_follow_folders(void)
{
    /* arrange */
    char a[400], sub[500], moved[500], err[200], want[600];
    snprintf(a, sizeof(a), "%s/games", g_root);
    snprintf(sub, sizeof(sub), "%s/in", a);
    mkdir(a, 0777);
    mkdir(sub, 0777);
    settings_init(g_root);
    /* act */
    settings_set_limit(5 * 1024 * 1024);
    int ok = settings_favorite(a, 1, err, sizeof(err)) && settings_favorite(sub, 1, err, sizeof(err)) && settings_favorite(a, 1, err, sizeof(err));
    settings_init(g_root);
    /* assert */
    check(ok && settings_limit() == 5 * 1024 * 1024, "the limit survives a restart");
    snprintf(want, sizeof(want), "[\"%s\",\"%s\"]", a, sub);
    check(settings_say(want), "favourites survive a restart, each once");
    check(!settings_favorite("/etc", 1, err, sizeof(err)), "a folder outside the drives is refused");
    snprintf(moved, sizeof(moved), "%s/moved", g_root);
    settings_path_changed(a, moved);
    snprintf(want, sizeof(want), "[\"%s\",\"%s/in\"]", moved, moved);
    check(settings_say(want), "favourites follow a move");
    char near[500];
    snprintf(near, sizeof(near), "%s/mov", g_root);
    settings_path_changed(near, NULL);
    check(settings_say(want), "another folder whose name starts the same changes nothing");
    settings_path_changed(moved, NULL);
    check(settings_say("\"favorites\":[]"), "favourites of a deleted folder go");
    settings_set_limit(0);
    check(settings_limit() == 0, "the limit is taken off");
}

static void test_settings_support_due_after_two_downloads_waits_after_an_answer(void)
{
    /* arrange */
    const long long now = 1800000000LL, day = 86400LL;
    settings_init(g_root);
    int one = settings_support_due(1, now), two = settings_support_due(2, now);
    /* act */
    settings_support_answered(0, now);
    settings_init(g_root);
    int closed_6 = settings_support_due(5, now + 6 * day), closed_7 = settings_support_due(5, now + 7 * day);
    settings_support_answered(1, now);
    int opened_29 = settings_support_due(5, now + 29 * day), opened_30 = settings_support_due(5, now + 30 * day);
    /* assert */
    check(!one && two, "support: asked from the second finished download");
    check(!closed_6 && closed_7, "support: closed, asked again after 7 days, also after a restart");
    check(!opened_29 && opened_30, "support: opened, asked again after 30 days");
    check(!settings_say("support_after"), "support: the date is not sent to the page with the settings");
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm_settings_XXXXXX", logp[300], cmd[300];
    if (!mkdtemp(tmpl)) return 1;
    snprintf(g_root, sizeof(g_root), "%s", tmpl);
    snprintf(logp, sizeof(logp), "%s/log.txt", g_root);
    log_init(logp);
    const char *roots[] = { g_root };
    fs_set_roots(roots, 1);
    test_settings_survive_a_restart_and_follow_folders();
    test_settings_support_due_after_two_downloads_waits_after_an_answer();
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    if (system(cmd) != 0) printf("cleanup failed\n");
    printf("test_settings: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
