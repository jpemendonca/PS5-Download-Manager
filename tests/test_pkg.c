/* Packages: what they say about themselves, the order they are installed in, and the history of
 * extractions, on a temporary folder */
#include "exhistory.h"
#include "fs.h"
#include "pkg.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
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

static void be32(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static void le(unsigned char *p, unsigned v, int n)
{
    for (int i = 0; i < n; i++) p[i] = (unsigned char)(v >> (8 * i));
}

/* A PS4 package with a param.sfo holding TITLE and CATEGORY */
static void make_ps4(const char *path, const char *title, const char *category)
{
    static unsigned char f[0x800];
    memset(f, 0, sizeof(f));
    memcpy(f, "\x7f" "CNT", 4);
    be32(f + 0x10, 1);
    be32(f + 0x18, 0x100);
    memcpy(f + 0x40, "UP0000-CUSA12345_00-TESTTESTTESTTEST", 36);
    be32(f + 0x100, 0x1000);
    be32(f + 0x110, 0x200);
    be32(f + 0x114, 0x100);
    unsigned char *s = f + 0x200;
    memcpy(s, "\0PSF", 4);
    le(s + 8, 0x40, 4);
    le(s + 12, 0x60, 4);
    le(s + 16, 2, 4);
    memcpy(s + 0x40, "TITLE\0CATEGORY", 15);
    le(s + 20, 0, 2);
    le(s + 24, (unsigned)strlen(title) + 1, 4);
    le(s + 32, 0, 4);
    le(s + 36, 6, 2);
    le(s + 40, 3, 4);
    le(s + 48, 0x40, 4);
    memcpy(s + 0x60, title, strlen(title));
    memcpy(s + 0xa0, category, 2);
    FILE *o = fopen(path, "wb");
    if (o) {
        fwrite(f, 1, sizeof(f), o);
        fclose(o);
    }
}

/* A small PNG: its signature and some bytes */
static const unsigned char k_png[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 13, 'I', 'H', 'D', 'R', 1, 2, 3 };

/* A PS5 package: the wrapper, then the header with a custom param.json and an icon0.png */
static void make_ps5_json(const char *path, const char *json)
{
    static unsigned char f[0x2000];
    memset(f, 0, sizeof(f));
    memcpy(f, "\x7f" "FIH", 4);
    le(f + 0x58, 0x1000, 4);
    unsigned char *c = f + 0x1000;
    memcpy(c, "\x7f" "CNT", 4);
    be32(c + 0x10, 2);
    be32(c + 0x18, 0x100);
    memcpy(c + 0x40, "UP0000-PPSA00001_00-TESTTESTTESTTEST", 36);
    be32(c + 0x100, 0x2000);
    be32(c + 0x110, 0x200);
    be32(c + 0x114, (unsigned)strlen(json));
    memcpy(c + 0x200, json, strlen(json));
    be32(c + 0x120, 0x1200);
    be32(c + 0x130, 0x800);
    be32(c + 0x134, sizeof(k_png));
    memcpy(c + 0x800, k_png, sizeof(k_png));
    FILE *o = fopen(path, "wb");
    if (o) {
        fwrite(f, 1, sizeof(f), o);
        fclose(o);
    }
}

static void make_ps5(const char *path)
{
    make_ps5_json(path, "{\"titleId\":\"PPSA00001\",\"contentVersion\":\"01.002.000\",\"applicationDrmType\":\"standard\","
                        "\"localizedParameters\":{\"en-US\":{\"titleName\":\"My \\\"PS5\\\" Game\"}}}");
}

static int says(void (*json)(jb_t *), const char *text)
{
    jb_t b;
    jb_init(&b);
    json(&b);
    int found = strstr(b.buf, text) != NULL;
    jb_free(&b);
    return found;
}

static void test_pkg_read_tells_games_updates_and_dlc(void)
{
    /* arrange */
    char p[400], err[200] = "";
    pkg_info_t i;
    snprintf(p, sizeof(p), "%s/a.pkg", g_root);
    /* act and assert */
    make_ps4(p, "My Game", "gd");
    check(pkg_read(p, &i, err, sizeof(err)) && !strcmp(i.name, "My Game") && !strcmp(i.kind, "game") && !strcmp(i.title_id, "CUSA12345"), "a PS4 game");
    make_ps4(p, "My Game", "gp");
    check(pkg_read(p, &i, err, sizeof(err)) && !strcmp(i.kind, "update"), "a PS4 update");
    make_ps4(p, "My Game", "ac");
    check(pkg_read(p, &i, err, sizeof(err)) && !strcmp(i.kind, "dlc"), "a PS4 DLC");
    make_ps5(p);
    check(pkg_read(p, &i, err, sizeof(err)) && !strcmp(i.name, "My \"PS5\" Game") && !strcmp(i.title_id, "PPSA00001") &&
          !strcmp(i.version, "01.002.000") && !strcmp(i.kind, "game"), "a PS5 game");
    make_ps5_json(p, "{\"titleId\":\"PPSA00001\",\"contentVersion\":\"01.002.000\",\"localizedParameters\":{"
                     "\"defaultLanguage\":\"pt-BR\",\"ar-AE\":{\"titleName\":\"Arabic\"},"
                     "\"en-US\":{\"titleName\":\"English\"},\"pt-BR\":{\"titleName\":\"Portugues\"}}}");
    check(pkg_read(p, &i, err, sizeof(err)) && !strcmp(i.name, "Portugues"), "PS5 param.json prefers defaultLanguage");
    make_ps5_json(p, "{\"titleId\":\"PPSA00001\",\"contentVersion\":\"01.002.000\",\"localizedParameters\":{"
                     "\"ar-AE\":{\"titleName\":\"Arabic\"},\"en-US\":{\"titleName\":\"English\"}}}");
    check(pkg_read(p, &i, err, sizeof(err)) && !strcmp(i.name, "English"), "PS5 param.json falls back to en-US before first entry");
    make_ps5_json(p, "{\"titleId\":\"PPSA00001\",\"contentVersion\":\"01.002.000\",\"localizedParameters\":{"
                     "\"ja-JP\":{\"titleName\":\"Japanese\"}}}");
    check(pkg_read(p, &i, err, sizeof(err)) && !strcmp(i.name, "Japanese"), "PS5 param.json falls back to first titleName");
    FILE *f = fopen(p, "wb");
    if (f) {
        fprintf(f, "<!doctype html><html>not a package</html>");
        fclose(f);
    }
    check(!pkg_read(p, &i, err, sizeof(err)) && err[0], "a web page saved as .pkg is refused");
    check(!pkg_install("/etc/passwd", err, sizeof(err)), "a file outside the drives is refused");
    unlink(p);
}

static void test_pkg_install_game_goes_before_its_update(void)
{
    /* arrange */
    char game[400], update[400], err[200] = "";
    snprintf(game, sizeof(game), "%s/game.pkg", g_root);
    snprintf(update, sizeof(update), "%s/update.pkg", g_root);
    make_ps4(game, "The Game", "gd");
    make_ps4(update, "The Update", "gp");
    pkg_init(g_root);
    /* act */
    pkg_scan();
    for (int i = 0; i < 100 && says(pkg_json, "\"scanning\":true"); i++) sleep_ms(20);
    check(says(pkg_json, "game.pkg") && says(pkg_json, "The Update"), "the scan finds the packages");
    pkg_stop();
    int ok = pkg_install(update, err, sizeof(err)) && pkg_install(game, err, sizeof(err));
    check(ok && !pkg_install(game, err, sizeof(err)), "a package is queued once");
    pkg_init(g_root);
    check(pkg_busy_path(game) && pkg_busy_path(g_root) && !pkg_busy_path("/elsewhere"), "what is being installed stays where it is");
    int game_first = 0;
    for (int i = 0; i < 400 && pkg_is_active(); i++) {
        sleep_ms(100);
        game_first |= says(pkg_json, "\"id\":2,\"state\":\"done\"") && !says(pkg_json, "\"id\":1,\"state\":\"done\"");
    }
    /* assert */
    check(game_first, "the game goes first, though its update was asked for before");
    check(says(pkg_json, "\"id\":1,\"state\":\"done\"") && says(pkg_json, "\"id\":2,\"state\":\"done\""), "both end installed");
    check(!pkg_busy_path(game), "and are free again");
    pkg_stop();
    pkg_init(g_root);
    check(says(pkg_json, "\"id\":2,\"state\":\"done\"") && pkg_remove(2) && !says(pkg_json, "\"id\":2"), "the list survives a restart");
    pkg_stop();
}

/* A package that is still arriving: what is asked of it past g_arrived fails */
static unsigned char g_bytes[0x2000];
static long long g_arrived;

static int arriving(void *ctx, long long off, void *buf, size_t n)
{
    (void)ctx;
    if (off + (long long)n > g_arrived) return 0;
    memcpy(buf, g_bytes + off, n);
    return 1;
}

static void test_pkg_install_stream_reads_the_header_from_what_arrived(void)
{
    /* arrange */
    char whole[400], path[400], err[200] = "x";
    const char *url = "http://127.0.0.1:1/ab/0/package.pkg";
    long long got = 0, total = 0;
    unsigned code = 0;
    snprintf(whole, sizeof(whole), "%s/whole.pkg", g_root);
    snprintf(path, sizeof(path), "%s/arriving.pkg", g_root);
    make_ps5(whole);
    FILE *f = fopen(whole, "rb");
    check(f && fread(g_bytes, 1, sizeof(g_bytes), f) == sizeof(g_bytes), "a package to send");
    if (f) fclose(f);
    unlink(whole);
    pkg_init(g_root);
    /* act and assert */
    g_arrived = 0;
    check(!pkg_install_stream(path, url, sizeof(g_bytes), arriving, NULL, err, sizeof(err)) && !err[0], "bytes that gave up are no verdict on the package");
    g_arrived = sizeof(g_bytes);
    check(pkg_install_stream(path, url, sizeof(g_bytes), arriving, NULL, err, sizeof(err)), "it is queued before it is whole on the drive");
    check(says(pkg_json, "\\\"PS5\\\" Game") && says(pkg_json, url) && pkg_busy_path(path), "with its name, its address, and its place kept");
    check(!pkg_install_stream(path, url, sizeof(g_bytes), arriving, NULL, err, sizeof(err)) && strstr(err, "already"), "once");
    for (int i = 0; i < 300 && pkg_is_active(); i++) sleep_ms(100);
    check(!strcmp(pkg_progress(path, &got, &total, &code), "done") && got == total && total > 0, "it ends installed though no file is there");
    check(!pkg_progress("/nowhere.pkg", &got, &total, &code)[0], "another package has no installation");
    memset(g_bytes, 'x', sizeof(g_bytes));
    check(!pkg_install_stream(path, url, sizeof(g_bytes), arriving, NULL, err, sizeof(err)) && strstr(err, "not a PKG"), "something else is refused before the PS5 sees it");
    pkg_stop();
}

static int unfinished(const char *path)
{
    return strstr(path, "half") != NULL;
}

static void test_pkg_install_unfinished_download_is_refused(void)
{
    /* arrange */
    char half[400], err[200] = "";
    snprintf(half, sizeof(half), "%s/half.pkg", g_root);
    make_ps4(half, "Half", "gd");
    pkg_set_skip(unfinished);
    /* act */
    int queued = pkg_install(half, err, sizeof(err));
    /* assert */
    check(!queued && strstr(err, "has not finished"), "a package with holes in it is never installed");
    pkg_set_skip(NULL);
    unlink(half);
}

static void test_exhistory_follows_the_files(void)
{
    /* arrange */
    char out[400], pkg[500], moved[400], arc[400];
    static char names[EXHIST_PKGS][EXHIST_NAME];
    snprintf(out, sizeof(out), "%s/out", g_root);
    snprintf(moved, sizeof(moved), "%s/moved", g_root);
    snprintf(pkg, sizeof(pkg), "%s/inner.pkg", out);
    snprintf(arc, sizeof(arc), "%s/game.rar", g_root);
    mkdir(out, 0777);
    make_ps4(pkg, "Inner", "gd");
    snprintf(names[0], EXHIST_NAME, "inner.pkg");
    snprintf(names[1], EXHIST_NAME, "not-there.pkg");
    exhist_init(g_root);
    /* act */
    exhist_t e = { arc, out, "done", "", "", names, 2 };
    exhist_add(&e);
    exhist_t bad = { arc, g_root, "failed", "damaged", "damaged: x", names, 0 };
    exhist_add(&bad);
    /* assert */
    check(says(exhist_json, "\"name\":\"game.rar\"") && says(exhist_json, "/out/inner.pkg\"]") && !says(exhist_json, "not-there"),
          "the packages still there are listed");
    check(says(exhist_json, "\"code\":\"damaged\""), "a failure says why");
    rename(out, moved);
    exhist_path_changed(out, moved);
    exhist_init(g_root);
    check(says(exhist_json, "/moved/inner.pkg") && !says(exhist_json, "/out"), "a move is followed, also after a restart");
    exhist_path_changed(moved, NULL);
    check(says(exhist_json, "\"state\":\"deleted\""), "a deletion too");
    check(exhist_remove(1) && !exhist_remove(1) && !says(exhist_json, "\"id\":1,"), "a record can be dropped");
}

static void test_pkg_install_bigger_than_free_space_refused(void)
{
    /* arrange */
    char big[400], err[200] = "";
    snprintf(big, sizeof(big), "%s/big.pkg", g_root);
    make_ps4(big, "Too Big", "gd");
    int sparse = truncate(big, 8LL << 40) == 0;
    pkg_init(g_root);
    /* act */
    int queued = pkg_install(big, err, sizeof(err));
    /* assert */
    check(sparse && !queued && strstr(err, "not enough space"), "a package larger than the free space is not queued");
    check(says(pkg_json, "\"free\":") && !says(pkg_json, "\"free\":-1"), "the free space is told to the page");
    pkg_stop();
    unlink(big);
}

static void test_pkg_check_tells_size_and_free_space(void)
{
    /* arrange */
    char path[400], err[200] = "";
    snprintf(path, sizeof(path), "%s/check.pkg", g_root);
    make_ps4(path, "Check Me", "gd");
    jb_t b;
    jb_init(&b);
    /* act */
    int ok = pkg_check(path, &b, err, sizeof(err));
    int not_pkg = pkg_check("/nowhere/x.pkg", &b, err, sizeof(err));
    /* assert */
    check(ok && strstr(b.buf, "\"name\":\"Check Me\"") && strstr(b.buf, "\"size\":") && strstr(b.buf, "\"free\":")
              && strstr(b.buf, "\"margin\":"), "the check tells the package and the free space");
    check(!not_pkg && err[0], "a path outside the drives is refused");
    jb_free(&b);
    unlink(path);
}

static void write_file(const char *path, const void *data, size_t n)
{
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(data, 1, n, f);
        fclose(f);
    }
}

static void test_pkg_icon_from_package_and_game_folder_shown(void)
{
    /* arrange: a PS5 package with its picture, a PS4 one without, and a folder with a game in it */
    char ps5[400], ps4[400], games[400], game[500], sys[600], file[700], plain[500];
    snprintf(ps5, sizeof(ps5), "%s/cover.pkg", g_root);
    snprintf(ps4, sizeof(ps4), "%s/plain.pkg", g_root);
    make_ps5(ps5);
    make_ps4(ps4, "No Cover", "gd");
    snprintf(games, sizeof(games), "%s/homebrew", g_root);
    snprintf(game, sizeof(game), "%s/My App", games);
    snprintf(sys, sizeof(sys), "%s/sce_sys", game);
    snprintf(plain, sizeof(plain), "%s/just a folder", games);
    mkdir(games, 0777);
    mkdir(game, 0777);
    mkdir(sys, 0777);
    mkdir(plain, 0777);
    const char *param = "{\"titleId\":\"LAPY20001\",\"contentVersion\":\"01.000.000\","
                        "\"localizedParameters\":{\"en-US\":{\"titleName\":\"Homebrew App\"}}}";
    snprintf(file, sizeof(file), "%s/param.json", sys);
    write_file(file, param, strlen(param));
    snprintf(file, sizeof(file), "%s/icon0.png", sys);
    write_file(file, k_png, sizeof(k_png));
    /* act */
    size_t n5 = 0, n4 = 0, nd = 0;
    unsigned char *i5 = pkg_icon(ps5, &n5), *i4 = pkg_icon(ps4, &n4), *id = pkg_icon(game, &nd), *out = pkg_icon("/etc", &nd);
    jb_t b;
    jb_init(&b);
    pkg_games_json(games, &b);
    char err[200] = "";
    jb_t c;
    jb_init(&c);
    int checked = pkg_check(ps5, &c, err, sizeof(err));
    /* assert */
    check(i5 && n5 == sizeof(k_png) && !memcmp(i5, k_png, sizeof(k_png)), "icon: the picture inside a package");
    check(!i4, "icon: a package without one has none");
    check(id != NULL, "icon: a game folder's sce_sys/icon0.png");
    check(!out, "icon: a folder outside the drives is refused");
    check(strstr(b.buf, "\"name\":\"Homebrew App\"") && strstr(b.buf, "\"title_id\":\"LAPY20001\"") && strstr(b.buf, "\"icon\":true") &&
              !strstr(b.buf, "just a folder"), "games: a folder with sce_sys is a game, a plain one is not");
    check(checked && strstr(c.buf, "\"icon\":true") && strstr(c.buf, "\"installed\":false"), "check: says the picture and whether the game is on the PS5");
    free(i5);
    free(i4);
    free(id);
    jb_free(&b);
    jb_free(&c);
    unlink(ps5);
    unlink(ps4);
}

int main(void)
{
    char tmpl[] = "/tmp/ps5dm-pkg-XXXXXX", cmd[300];
    if (!mkdtemp(tmpl)) return 1;
    snprintf(g_root, sizeof(g_root), "%s", tmpl);
    const char *roots[] = { g_root };
    fs_set_roots(roots, 1);
    test_pkg_read_tells_games_updates_and_dlc();
    test_pkg_install_game_goes_before_its_update();
    test_pkg_install_bigger_than_free_space_refused();
    test_pkg_install_stream_reads_the_header_from_what_arrived();
    test_pkg_install_unfinished_download_is_refused();
    test_pkg_check_tells_size_and_free_space();
    test_pkg_icon_from_package_and_game_folder_shown();
    test_exhistory_follows_the_files();
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", g_root);
    int r = system(cmd);
    printf("test_pkg: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0 || r != 0;
}
