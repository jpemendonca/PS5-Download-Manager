#ifndef TOR_RULES_H
#define TOR_RULES_H

#include <stddef.h>

/* The decisions of the torrent engine that need no engine. */

#define TOR_GOAL_DEFAULT (-2)  /* the one of the settings */
#define TOR_GOAL_FOREVER (-1)  /* until the user stops it */

/* What a piece is, in the maps below. TOR_GONE was here, the PS5's installer read it, and it left the drive. */
enum { TOR_SKIP, TOR_MISSING, TOR_HAVE, TOR_GONE };

/* 1 when a torrent has given back enough: goal is the ratio times 100, 0 for no seeding at all. */
int tor_seed_over(long long sent, long long size, int goal);

/* How many wanted pieces the window of a drive without sparse files holds: 256 MB, never less than 16 pieces,
 * twice as many for each time its first piece had nobody to give it. */
int tor_window_pieces(long long piece_size, int doublings);

/* The first piece still missing in map, from piece from on, or n. */
int tor_first_missing(const unsigned char *map, int n, int from);

/* Where the window that starts at piece first ends (that piece is out of it): count wanted pieces later, or n. */
int tor_window_end(const unsigned char *map, int n, int first, int count);

/* The pieces that hold bytes off to off + n of a file that starts at byte at of the torrent. */
void tor_span(long long piece_size, long long at, long long off, long long n, int *first, int *last);

/* A path of a torrent with names every drive takes: no "..", no empty parts, no characters exFAT refuses.
 * Returns 0 when it does not fit in out. */
int tor_clean_path(const char *path, char *out, size_t n);

/* What torrents may download, in bytes per second, when the user's limit is shared with the other downloads:
 * what they leave, and never less than a tenth. 0 is no limit. */
long long tor_down_share(long long limit, long long others);

/* ---- a package installed while it arrives, and not kept ---- */

/* How much of one is on the drive is counted in these (docs/SPECS.md). The host tests use a smaller one. */
#define TOR_HOLD_UNIT (1LL << 30)
/* Units the torrent may run ahead of the installer. The piece the installer waits for is late now and then, and the others
 * who give go on only while there is room ahead. The longest wait measured was 36 s, and 2 GB last 80 s at 25 MB/s. One,
 * two and four units had the speed of no limit at all, so more would only take space (docs/SPECS.md). */
#define TOR_HOLD_AHEAD 2

typedef struct {
    long long at;       /* where the installer reads on from */
    long long run, end; /* what it is reading in a row far from there */
} tor_reader_t;

/* The installer was given n bytes at off. One unit around r->at is its way: it asks for several parts at once. Farther,
 * more than a unit in a row is its new place, and less is something read out of turn: returns 1 for that. */
int tor_given(tor_reader_t *r, long long off, long long n, long long unit);

/* The bytes of the package to have, from *from to *to: a unit behind the installer and TOR_HOLD_AHEAD ahead of it, or all of a
 * package that fits in tor_hold_room. */
void tor_hold_span(long long at, long long size, long long unit, long long *from, long long *to);

/* 1 when the bytes from to to can leave the drive: far from the installer, not at an end of the package, and nobody read
 * or waited for them for idle_ms. */
int tor_may_drop(long long at, long long size, long long from, long long to, long long idle_ms, long long unit);

/* The most a package of size bytes takes on the drive while it is not kept. */
long long tor_hold_room(long long size, long long unit);

#endif /* TOR_RULES_H */
