#ifndef TOR_RULES_H
#define TOR_RULES_H

#include <stddef.h>

/* The decisions of the torrent engine that need no engine. */

#define TOR_GOAL_DEFAULT (-2)  /* the one of the settings */
#define TOR_GOAL_FOREVER (-1)  /* until the user stops it */

/* What a piece is, in the maps below */
enum { TOR_SKIP, TOR_MISSING, TOR_HAVE };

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

#endif /* TOR_RULES_H */
