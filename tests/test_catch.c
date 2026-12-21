/* Links in bytes, and which of them look like the file a page leads to */
#include "catch.h"

#include <stdio.h>
#include <string.h>

static int g_checks, g_failures;

static void check(int ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static char g_out[4096];

static void note(void *ctx, const char *link)
{
    (void)ctx;
    strcat(g_out, link);
    strcat(g_out, "\n");
}

static void test_catch_links_every_form_is_found_whole(void)
{
    /* arrange */
    static const char plain[] = "\0https://a.example.com/one.zip\0 <a href=\"http://b.example.com/two?x=1&amp;y=2\"> "
                                "{\"u\":\"https:\\/\\/c.example.com\\/three.rar\"} xhttps://no.example.com/ https://cut.example.com/off";
    char wide[200];
    const char *w = "https://d.example.com/four.7z";
    size_t n = 0;
    for (const char *p = w; *p; p++) {
        wide[n++] = *p;
        wide[n++] = 0;
    }
    wide[n++] = 0;
    wide[n++] = 0;
    /* act */
    g_out[0] = 0;
    catch_links((const unsigned char *)plain, sizeof(plain) - 1, note, NULL);
    /* assert */
    check(!strcmp(g_out, "https://a.example.com/one.zip\nhttp://b.example.com/two?x=1&y=2\nhttps://c.example.com/three.rar\n"),
          "plain, in a page and in JSON; not a piece of a word nor one that is cut");
    g_out[0] = 0;
    catch_links((const unsigned char *)wide, n, note, NULL);
    check(!strcmp(g_out, "https://d.example.com/four.7z\n"), "UTF-16");
}

static void test_catch_links_long_and_odd_bytes_are_left_out(void)
{
    /* arrange */
    static char buf[8192];
    memset(buf, 'a', sizeof(buf));
    memcpy(buf + 10, " https://e.example.com/", 23);
    buf[8000] = ' ';
    /* act */
    g_out[0] = 0;
    catch_links((const unsigned char *)buf, sizeof(buf), note, NULL);
    catch_links((const unsigned char *)" https://e.example.com/\x01z.zip ", 31, note, NULL);
    catch_links((const unsigned char *)" http", 5, note, NULL);
    catch_links((const unsigned char *)"", 0, note, NULL);
    /* assert */
    check(g_out[0] == 0, "a link too long, with odd bytes, or cut is not one");
}

static void test_catch_score_tells_files_from_the_rest(void)
{
    const char *page = "https://vikingfile.com/f/abc123";
    check(catch_score(page, "https://cdn9.example.net/x/Game%20One.part1.rar?token=1") == 2, "a file's name in the path");
    check(catch_score(page, "https://b.s3.example.net/k/9f8e?response-content-disposition=attachment%3Bfilename%3D%22game.zip%22&e=1") == 2,
          "a file's name in the query of a signed link");
    check(catch_score(page, "https://vikingfile.com/d/Zx81") == 1, "the site's own download path");
    check(catch_score(page, "https://vik1ngf1le.online/d/Zx81") == 1, "the other name of the site");
    check(catch_score("https://1fichier.com/?abc", "https://a-12.1fichier.com/c1234567890123") == 1, "a file server of the site");
    check(catch_score(page, page) == 0 && catch_score(page, "https://vikingfile.com/f/abc123#x") == 0, "not the page itself");
    check(catch_score(page, "https://ads.example.net/d/click") == 0, "another site without a file's name");
    check(catch_score(page, "https://vikingfile.com/download/app.js") == 0, "a piece of the page");
    check(catch_score(page, "https://cdn.example.net/setup.exe") == 0, "what a PS5 has no use for");
    check(catch_score(page, "http://192.168.0.1/a.zip") == 0 && catch_score(page, "http://127.0.0.1:8130/a.zip") == 0 &&
          catch_score(page, "http://nas/a.zip") == 0 && catch_score(page, "http://[::1]/a.zip") == 0, "the home network is never asked");
    check(catch_score(page, "https://u:p@h.example.net/a.zip") == 0, "a link with a password in it");
    check(catch_score("https://a.com.br/f/1", "https://b.com.br/d/1") == 0 && catch_score("https://x.a.com.br/f/1", "https://a.com.br/d/1") == 1,
          "com.br is not a site");
}

static void test_catch_old_kept_file_of_another_page_is_left_out(void)
{
    /* arrange */
    const char *a = "https://vikingfile.com/f/AAA", *b = "https://vikingfile.com/f/BBB";
    const char *file_a = "https://cdn1.vikingfile.com/x/game-a.rar?t=1";
    catch_taken(a, file_a);
    /* act */
    int other = catch_old_kept(b, file_a);
    /* assert */
    check(!other, "the file of page A, still in the browser, is not taken for page B");
}

static void test_catch_old_kept_same_page_again_finds_its_file(void)
{
    /* arrange */
    const char *a = "https://vikingfile.com/f/CCC", *file_a = "https://cdn1.vikingfile.com/x/game-c.rar?t=1";
    catch_taken(a, file_a);
    /* act */
    int same = catch_old_kept(a, file_a), with_hash = catch_old_kept("https://vikingfile.com/f/CCC#top", file_a);
    int never = catch_old_kept(a, "https://cdn1.vikingfile.com/x/other.rar");
    /* assert */
    check(same && with_hash, "the same page opened again finds its file again");
    check(!never, "a link never found before is not kept");
}

static void test_catch_damaged_rest_of_an_old_link_is_left_out(void)
{
    /* arrange */
    const char *old = "https://vikingfile.com/d/etTUojg37C/%5BSPSX%5D-Rayman.Legends.Retold-PPSA34056.pkg";
    /* act */
    int cut = catch_damaged(old, "https://vikingfile.com/d/etTUojg37C/%5BSPSX%5D-Rayman.Legend-----BEGIN");
    int longer = catch_damaged(old, "https://vikingfile.com/d/etTUojg37C/%5BSPSX%5D-Rayman.Legends.Retold-PPSA34056.pkg:");
    /* assert */
    check(cut, "a certificate over the end of the name");
    check(longer, "something else right after the name");
}

static void test_catch_damaged_other_files_are_kept(void)
{
    /* arrange */
    const char *old = "https://vikingfile.com/d/etTUojg37C/game.part1.rar";
    /* act, assert */
    check(!catch_damaged(old, old), "the link itself is whole");
    check(!catch_damaged(old, "https://vikingfile.com/d/Zx81/game.part1.rar"), "another code of the site");
    check(!catch_damaged(old, "https://vikingfile.com/d/etTUojg37C/game.part2.rar"), "another part");
    check(!catch_damaged(old, "https://vikingfile.com/d/etTUojg37C/game.part1.rar?t=2"), "a new token");
    check(!catch_damaged("https://a.example.com/x/game.zip", "https://a.example.com/x/game.zip.001"), "a longer name");
    check(!catch_damaged("https://a.example.com/download/10023456", "https://a.example.com/download/10023499"), "numbers that start the same");
    check(!catch_damaged("https://a.example.com", "https://a.example.com/d/1") && !catch_damaged("magnet:?xt=1", old), "no file's name to compare");
}

int main(void)
{
    test_catch_links_every_form_is_found_whole();
    test_catch_links_long_and_odd_bytes_are_left_out();
    test_catch_score_tells_files_from_the_rest();
    test_catch_old_kept_file_of_another_page_is_left_out();
    test_catch_old_kept_same_page_again_finds_its_file();
    test_catch_damaged_rest_of_an_old_link_is_left_out();
    test_catch_damaged_other_files_are_kept();
    printf("test_catch: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
