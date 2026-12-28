#include "tor_rules.h"
#include "fs.h"

#include <stdio.h>
#include <string.h>

#define WINDOW_BYTES  (256LL << 20)
#define WINDOW_PIECES 16

int tor_seed_over(long long sent, long long size, int goal)
{
    if (goal < 0) return 0;
    if (goal == 0) return 1;
    return size > 0 && sent * 100 >= size * goal;
}

int tor_window_pieces(long long piece_size, int doublings)
{
    long long n = piece_size > 0 ? WINDOW_BYTES / piece_size : 0;
    if (n < WINDOW_PIECES) n = WINDOW_PIECES;
    if (doublings > 12) doublings = 12;
    n <<= doublings > 0 ? doublings : 0;
    return n > 0x7fffffff ? 0x7fffffff : (int)n;
}

int tor_first_missing(const unsigned char *map, int n, int from)
{
    int i = from > 0 ? from : 0;
    while (i < n && map[i] != TOR_MISSING) i++;
    return i < n ? i : n;
}

int tor_window_end(const unsigned char *map, int n, int first, int count)
{
    int i = first;
    for (; i < n && count > 0; i++)
        if (map[i] != TOR_SKIP) count--;
    return i;
}

void tor_span(long long piece_size, long long at, long long off, long long n, int *first, int *last)
{
    *first = (int)((at + off) / piece_size);
    *last = (int)((at + off + (n > 0 ? n - 1 : 0)) / piece_size);
}

int tor_clean_path(const char *path, char *out, size_t n)
{
    size_t o = 0;
    out[0] = 0;
    while (*path) {
        char part[1024], clean[256];
        size_t len = strcspn(path, "/");
        if (len >= sizeof(part)) return 0;
        memcpy(part, path, len);
        part[len] = 0;
        path += len + (path[len] == '/');
        if (!part[0] || !strcmp(part, ".")) continue;
        fs_clean_name(part, clean, sizeof(clean));  /* ".." becomes a plain name */
        int k = snprintf(out + o, n - o, "%s%s", o ? "/" : "", clean);
        if (k < 0 || (size_t)k >= n - o) return 0;
        o += (size_t)k;
    }
    return o > 0;
}

long long tor_down_share(long long limit, long long others)
{
    if (limit <= 0) return 0;
    long long left = limit - (others > 0 ? others : 0), least = limit / 10;
    if (left < least) left = least;
    return left > 0 ? left : 1;
}
