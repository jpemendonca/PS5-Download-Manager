#include "fs.h"
#include "tor_rules.h"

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

static void test_tor_seed_over_goal_reached_stops(void)
{
    check(!tor_seed_over(99, 100, 100), "a ratio of 0.99 goes on");
    check(tor_seed_over(100, 100, 100), "a ratio of 1.00 stops");
    check(!tor_seed_over(150, 100, 200), "half of a ratio of 2 goes on");
    check(tor_seed_over(0, 100, 0), "no seeding stops at once");
    check(!tor_seed_over(1LL << 50, 100, TOR_GOAL_FOREVER), "for ever never stops");
    check(tor_seed_over(200LL << 30, 100LL << 30, 200), "large sizes do not overflow");
    check(!tor_seed_over(0, 0, 100), "a torrent of unknown size goes on");
}

static void test_tor_window_any_state_never_passes_its_limit(void)
{
    /* arrange */
    unsigned char map[1000];
    int n = 1000, got = 0, worst = 0, first = 0, count = tor_window_pieces(4 << 20, 0);
    for (int i = 0; i < n; i++) map[i] = i % 5 == 3 ? TOR_SKIP : TOR_MISSING;
    /* act: pieces arrive from the end of the window to its start, the worst order */
    while ((first = tor_first_missing(map, n, first)) < n) {
        int end = tor_window_end(map, n, first, count), last = -1, inside = 0;
        for (int i = first; i < end; i++) {
            inside += map[i] != TOR_SKIP;
            if (map[i] == TOR_MISSING) last = i;
        }
        if (inside > worst) worst = inside;
        if (last < 0) break;
        map[last] = TOR_HAVE;
        got++;
    }
    /* assert */
    check(count == 64, "256 MB are 64 pieces of 4 MB");
    check(worst <= 64, "the window never holds more than its limit");
    check(got == 800 && first == n, "every wanted piece was asked for");
    check(tor_window_pieces(64 << 20, 0) == 16, "never less than 16 pieces");
    check(tor_window_pieces(4 << 20, 2) == 256, "two doublings are four times as many");
    check(tor_window_pieces(16 << 10, 99) > 0, "no overflow");
}

static void test_tor_clean_path_hostile_names_stay_inside(void)
{
    char out[FS_PATH_MAX], small[8], longest[2000];
    check(tor_clean_path("Game/data/a.bin", out, sizeof(out)) && !strcmp(out, "Game/data/a.bin"), "a plain path stays as it is");
    check(tor_clean_path("../../etc/passwd", out, sizeof(out)) && !strstr(out, ".."), "going up is not possible");
    check(tor_clean_path("/data//x/./y", out, sizeof(out)) && !strcmp(out, "data/x/y"), "it is never absolute, and has no empty parts");
    check(tor_clean_path("What: is? this*/a|b", out, sizeof(out)) && !strcmp(out, "What_ is_ this_/a_b"), "characters exFAT refuses");
    check(tor_clean_path("dir. /file.", out, sizeof(out)) && !strcmp(out, "dir/file"), "dots and spaces at the end");
    check(!tor_clean_path("a/long/path", small, sizeof(small)), "a path that does not fit is refused");
    check(!tor_clean_path("", out, sizeof(out)) && !tor_clean_path("///", out, sizeof(out)), "a path with no name is refused");
    memset(longest, 'x', sizeof(longest));
    longest[sizeof(longest) - 1] = 0;
    check(!tor_clean_path(longest, out, sizeof(out)), "a name of 2000 characters is refused");
}

static void test_tor_down_share_limit_is_shared(void)
{
    check(tor_down_share(0, 500) == 0, "no limit stays no limit");
    check(tor_down_share(1000, 0) == 1000, "alone, torrents take it all");
    check(tor_down_share(1000, 700) == 300, "torrents take what the others leave");
    check(tor_down_share(1000, 5000) == 100, "never less than a tenth");
    check(tor_down_share(5, 5) == 1, "a tiny limit never becomes no limit");
}

static void test_tor_span_bytes_of_a_file_fall_in_the_right_pieces(void)
{
    int first, last;
    tor_span(100, 0, 0, 100, &first, &last);
    check(first == 0 && last == 0, "a whole piece is one piece");
    tor_span(100, 0, 99, 2, &first, &last);
    check(first == 0 && last == 1, "two bytes over the edge are two pieces");
    tor_span(100, 250, 40, 20, &first, &last);
    check(first == 2 && last == 3, "a file that starts in the middle of a piece");
    tor_span(16 << 20, 200LL << 30, 10LL << 30, 16 << 20, &first, &last);
    check(first == 13440 && last == 13440, "far into a big torrent");
}

/* What is on the drive is a row of pieces; the installer reads as it does on the PS5: the start, the end, and then
 * forward, three parts at once in a bad order */
static void test_tor_hold_a_package_passes_in_little_room(void)
{
    /* arrange: units of 16 pieces, a package of 40 units */
    static unsigned char map[640], aside[640];
    const long long unit = 1600, size = 64000, piece = 100;
    tor_reader_t r = { 0, 0, 0 };
    long long from, to, worst = 0;
    int lost = 0, ends = 0;
    memset(map, TOR_MISSING, sizeof(map));
    for (int i = 630; i < 640; i++) aside[i] = (unsigned char)tor_given(&r, i * piece, piece, unit);
    for (int i = 630; i < 640; i++) ends += aside[i];
    /* act */
    for (int step = 0; step < 630; step++) {
        static const int swap[3] = { 2, 0, 1 };
        int want = step / 3 * 3 + swap[step % 3];
        long long here = 0;
        tor_hold_span(r.at, size, unit, &from, &to);
        for (long long i = from / piece; i < (to + piece - 1) / piece; i++)
            if (map[i] == TOR_MISSING) map[i] = TOR_HAVE;
        lost += map[want] != TOR_HAVE;
        aside[want] = (unsigned char)tor_given(&r, want * piece, piece, unit);
        for (int i = 0; i < 640; i++) {
            if (map[i] == TOR_HAVE && !aside[i] && tor_may_drop(r.at, size, i * piece, (i + 1) * piece, 1 << 30, unit)) map[i] = TOR_GONE;
            here += map[i] == TOR_HAVE ? piece : 0;
        }
        if (here > worst) worst = here;
    }
    /* assert */
    check(ends == 10, "the end, read first, is read out of turn");
    check(lost == 0, "nothing left before it was read");
    check(worst < tor_hold_room(size, unit), "it never takes more than its room");
    check(r.at == 63000, "the reader is where it is");
}

static void test_tor_hold_the_installer_jumps_and_is_followed(void)
{
    const long long unit = 1000, size = 100000;
    tor_reader_t r = { 50000, 0, 0 };
    long long from, to;
    check(tor_given(&r, 200, 100, unit) == 1 && r.at == 50000, "a small part read again changes nothing");
    check(!tor_may_drop(r.at, size, 1000, 1100, 500, unit) && tor_may_drop(r.at, size, 1000, 1100, 60000, unit), "it leaves only once nobody wants it for a while");
    check(!tor_may_drop(r.at, size, 0, 50, 60000, unit) && !tor_may_drop(r.at, size, size - 50, size, 60000, unit), "the two ends never leave");
    check(!tor_may_drop(r.at, size, 49500, 49600, 60000, unit) && !tor_may_drop(r.at, size, 51000, 51100, 60000, unit), "nor what is around the installer");
    int turns = 0;
    for (long long at = 0; at < 1500; at += 100) turns += tor_given(&r, at, 100, unit);
    check(r.at == 1500 && turns == 10, "reading on from the start, that is where it is now");
    tor_hold_span(r.at, size, unit, &from, &to);
    check(from == 500 && to == 3500, "and the window goes there");
    check(tor_may_drop(r.at, size, 50000, 50100, 60000, unit), "what is far ahead of it can leave too");
    tor_hold_span(0, 4000, unit, &from, &to);
    check(from == 0 && to == 4000 && !tor_may_drop(3900, 4000, 1000, 1100, 60000, unit) && tor_hold_room(4000, unit) == 4000, "a small package is whole until the end");
    check(tor_hold_room(222LL << 30, TOR_HOLD_UNIT) == 5LL << 30, "a big one takes 5 GB");
}

int main(void)
{
    test_tor_hold_a_package_passes_in_little_room();
    test_tor_hold_the_installer_jumps_and_is_followed();
    test_tor_seed_over_goal_reached_stops();
    test_tor_window_any_state_never_passes_its_limit();
    test_tor_clean_path_hostile_names_stay_inside();
    test_tor_down_share_limit_is_shared();
    test_tor_span_bytes_of_a_file_fall_in_the_right_pieces();
    printf("test_tor_rules: %d checks, %d failures\n", g_checks, g_failures);
    return g_failures != 0;
}
