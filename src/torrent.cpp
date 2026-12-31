/* Torrents: downloading and seeding on the PS5 itself, over libtorrent. The only C++ of the project. No exception may
 * leave a function of torrent.h.
 *
 * One mutex guards the list. The torrent thread holds it while it handles what libtorrent tells, and only makes
 * asynchronous calls then, so the page never waits for the network. A torrent is in the engine only while it gets its
 * details, downloads or seeds: paused, finished and failed ones live in the list and in their .resume file. */
#include "torrent.h"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/announce_entry.hpp>
#include <libtorrent/aux_/bt_peer_connection.hpp>
#include <libtorrent/aux_/torrent.hpp>
#include <libtorrent/hasher.hpp>
#include <libtorrent/hex.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/session_stats.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>
#include <libtorrent/write_resume_data.hpp>

extern "C" {
#include "fs.h"
#include "http.h"
#include "log.h"
#include "settings.h"
#include "ui_text.h"
#include "util.h"
}
#include "certs_pem.h" /* generated from assets/certs/mozilla-roots.pem by tools/embed_web.py */

#include <algorithm>
#include <boost/asio/post.hpp>
#include <cerrno>
#include <climits>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <strings.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace lt = libtorrent;
using sp = lt::settings_pack;

#define PORT_FIRST     28130
#define LIST_MAX       200
#define SPARE_BYTES    (256LL << 20) /* left free on the drive */
#define FAT32_MAX      0xffffffffLL
#define SAVE_MS        60000
#define STARVED_MS     60000         /* the window's first piece had nobody to give it */
#define IDLE_MS        600000        /* a download without data for this long no longer counts as work */
#define CLOSE_MS       30000         /* the engine closes this long after its last torrent */
#define LEAVE_MS       15000
#define LET_GO_MS      8000
#define DRIVE_MS       5000          /* how often a drive taken out is looked for */
#define WATCH_MS       10000
#define RCVBUF_WANT    (512 * 1024) /* the most the PS5 grants; it gives 64 KB to who does not ask */
#define PEERS_LOGGED   8
#define PORT_WAIT_MS   180000        /* without a connection from outside until then, the port is called closed */
#define UP_LIMIT_FIRST (2LL << 20)
#define ASK_FIRST_MS   4000
#define ASK_MOST_MS    300000
#define THREAD_STACK   (1024 * 1024)
#define READ_WAIT_MS   250
#define READ_RETRY_MS  10000
#define READ_AHEAD     (32LL << 20)  /* what a reader waits for next is asked for before the rest */
#define READ_KEEP      (64LL << 20)  /* pieces kept in memory for the readers of a package that is arriving */
#define READ_KEEP_LEAST 3
#define READ_IDLE_MS   30000
#define URGENT_MS      5000          /* a piece a reader waited this long for is asked of several people at once */
#define FORGET_MS      5000          /* libtorrent was told by then that a piece is gone */
#define QUIET_MS       10000         /* installed, and the PS5 asked for nothing more for this long: it is over */
#define LOST_MS        300000        /* the PS5 does not say how it goes, and asked for nothing for this long */

/* ---------------------------------------------------------------- link-time pieces */

/* libtorrent starts its threads with the system's stack, which is tiny on the PS5 (util.h) */
extern "C" int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
extern "C" int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg)
{
    if (a) return __real_pthread_create(t, a, fn, arg);
    pthread_attr_t mine;
    pthread_attr_init(&mine);
    pthread_attr_setstacksize(&mine, THREAD_STACK);
    int r = __real_pthread_create(t, &mine, fn, arg);
    pthread_attr_destroy(&mine);
    return r;
}

/* Called by libtorrent when it first opens a file to write (tools/patch_libtorrent.py). A drive without sparse files
 * would fill the whole file with zeros at once: there the file grows as it is written. */
extern "C" int tor_set_file_size(char const *path, int fd, long long size)
{
    char type[32];
    struct stat st;
    if (!fs_writes_in_order(path, type, sizeof(type))) return ftruncate(fd, size);
    return fstat(fd, &st) == 0 && st.st_size > size ? ftruncate(fd, size) : 0;
}

/* ---------------------------------------------------------------- the list */

namespace {

enum state_t { GETTING, CHOOSING, DOWN, SEED, DONE, FAILED };
const char *const k_state[] = {"getting", "choosing", "downloading", "seeding", "finished", "failed"};
enum leave_t { STAYS, SAVING, REMOVING };

struct file_t {
    std::string path; /* in the torrent, cleaned; the first part is replaced by root */
    long long size = 0, done = 0;
    bool want = true, pad = false, gone = false;
    unsigned char extra = TOR_EXTRA_NONE;
};

struct tracker_t {
    std::string host, answer;
    bool ok = false;
};

/* A package that is not kept, while it passes over the drive */
struct pass_t {
    tor_reader_t reader = {};
    int lo = 0, hi = 0;             /* the pieces asked for, hi is out of them */
    std::map<int, long long> used;  /* when each was last read or waited for */
    std::set<int> aside;            /* read out of turn, they stay */
    std::map<int, long long> going; /* libtorrent may not know yet that these are gone; since when */
    int post = -1;                  /* the piece that keeps the torrent open, see hold_open() */
    std::map<int, long long> waits; /* missing pieces a reader waits for; when it last said so */
    long long asked = 0;            /* when the installer last wanted something */
    long long saved = 0;            /* reader.at in the saved list */
    std::shared_ptr<lt::torrent_info const> info;
};

struct tor_t {
    int id = 0;
    std::string hash, name, dir, root, error, why;
    state_t state = GETTING;
    bool paused = false;
    int goal = TOR_GOAL_DEFAULT;
    long long added = 0, finished = 0;
    long long size = 0, have = 0, sent = 0, sent_before = 0; /* sent_before: when it was told to seed again */
    std::vector<file_t> files;
    int piece_len = 0;
    bool single = false;

    bool fetching = false;  /* the .torrent itself is being fetched */
    bool verify = false;    /* files with these names were there: they are checked before anything is written */
    bool recheck = false, restart = false, erase = false, erase_files = false, no_drive = false;
    int held = 0;           /* token of the file operation that asked for its files */

    lt::torrent_handle h;
    bool adding = false, flushing = false;
    leave_t leaving = STAYS;
    long long leave_at = 0, tried_at = 0;

    std::vector<unsigned char> map; /* TOR_SKIP, TOR_MISSING, TOR_HAVE */
    int first = 0, end = 0, doublings = 0;
    long long first_at = 0;
    long long ask_at = 0, ask_wait = 0; /* when the DHT is asked for people again */
    bool in_order = false;

    int stream = -1;          /* the package the PS5 installs while it arrives, or -1 */
    bool handed = false;      /* the PS5's installer was given it */
    std::string stream_error; /* why it was not */
    bool keep = true;         /* that package stays on the drive */
    bool installed = false;   /* not kept, and the PS5 is done with it */
    pass_t pass;
    std::set<int> hurried;    /* pieces asked for before the others, for a reader */
    int front_piece = -1;     /* first missing piece of the package before hand-over */
    long long front_at = 0;
    int front_tries = 0;

    int down = 0, up = 0, peers = 0, seeds = 0, check_pct = -1;
    bool queued = false, incoming = false;
    long long last_data = 0, saved_at = 0, watched = 0;
    std::vector<tracker_t> trackers;
};

/* A piece read back from libtorrent for who reads a package while it arrives */
struct held_t {
    int id = 0, piece = 0, size = 0;
    boost::shared_array<char> data; /* empty until libtorrent answers */
    long long asked = 0, used = 0;
};

struct engine_t {
    std::mutex lock;
    std::condition_variable wake, left, arrived;
    std::vector<held_t> held;
    std::vector<std::unique_ptr<tor_t>> list;
    std::unique_ptr<lt::session> ses;
    std::string dir, list_file, session_file, error;
    pthread_t thread{};
    bool running = false, stop = false, woke = false, list_dirty = false;
    int next_id = 1, next_token = 1;
    long long (*http_speed)() = nullptr;

    bool accepted = false, awake = false, map_port = true;
    long long up_limit = UP_LIMIT_FIRST;
    long long unit = TOR_HOLD_UNIT;
    int ratio = 100;

    long long ses_at = 0, idle_at = 0, down_limit = -1;
    long long down = 0, up = 0;
    int port = 0, dht = 0, m_dht = -1, m_in = -1, m_queue = -1;
    long long queue = 0; /* bytes waiting for the drive */
    bool incoming = false, mapped = false, set_changed = false;
};

/* Never destroyed: a thread fetching a .torrent may outlive tor_stop for a moment */
engine_t &g = *new engine_t;

using guard = std::unique_lock<std::mutex>;

void set_err(char *err, size_t n, std::string const &s)
{
    if (err && n) snprintf(err, n, "%s", s.c_str());
}

/* The name of a torrent in the log: never its real one */
std::string tag(tor_t const &t)
{
    return std::to_string(t.id) + " (" + t.hash.substr(0, 8) + ")";
}

tor_t *find(int id)
{
    for (auto &t : g.list)
        if (t->id == id && !t->erase) return t.get();
    return nullptr;
}

tor_t *find_hash(std::string const &hash)
{
    for (auto &t : g.list)
        if (t->hash == hash && !t->erase) return t.get();
    return nullptr;
}

std::string hex_of(lt::info_hash_t const &ih)
{
    return lt::aux::to_hex(ih.get_best());
}

std::string resume_path(tor_t const &t)
{
    return g.dir + "/" + t.hash + ".resume";
}

bool write_file(std::string const &path, const char *data, size_t n)
{
    std::string tmp = path + ".tmp";
    FILE *f = fopen(tmp.c_str(), "wb");
    bool ok = f && fwrite(data, 1, n, f) == n;
    if (f && fclose(f) != 0) ok = false;
    if (ok && rename(tmp.c_str(), path.c_str()) == 0) return true;
    log_line("torrent: %s not saved (%s)", strrchr(path.c_str(), '/') + 1, strerror(errno));
    unlink(tmp.c_str());
    return false;
}

bool read_file(std::string const &path, std::vector<char> &out, size_t max)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return false;
    out.clear();
    for (size_t n = 1, at = 0; n > 0 && at <= max; at += n) {
        out.resize(at + 65536);
        n = fread(out.data() + at, 1, 65536, f);
        out.resize(at + n);
    }
    fclose(f);
    return out.size() <= max;
}

bool inside(std::string const &path, std::string const &dir)
{
    return path.compare(0, dir.size(), dir) == 0 && (path.size() == dir.size() || path[dir.size()] == '/');
}

std::string root_path(tor_t const &t)
{
    return t.dir + "/" + t.root;
}

/* Where file i goes, inside t.dir */
std::string rel_path(tor_t const &t, size_t i)
{
    if (t.single) return t.root;
    std::string const &p = t.files[i].path;
    size_t slash = p.find('/');
    return slash == std::string::npos ? t.root + "/" + p : t.root + p.substr(slash);
}

std::string full_path(tor_t const &t, size_t i)
{
    return t.dir + "/" + rel_path(t, i);
}

bool overlaps(tor_t const &t, std::string const &path)
{
    if (t.root.empty() || t.state == GETTING || t.state == CHOOSING) return false;
    std::string r = root_path(t);
    return inside(r, path) || inside(path, r);
}

/* Is its package being installed, or about to be, while it arrives? */
bool streams(tor_t const &t)
{
    return t.stream >= 0 && t.stream_error.empty();
}

/* The pieces of n bytes at off of file i */
void span_of(tor_t const &t, int i, long long off, long long n, int *first, int *last)
{
    long long at = 0;
    for (int k = 0; k < i; k++) at += t.files[(size_t)k].size;
    tor_span(t.piece_len, at, off, n, first, last);
}

/* Is file i the package that is not kept? */
bool passes(tor_t const &t, size_t i)
{
    return !t.keep && t.stream == (int)i;
}

/* What libtorrent keeps of the files that are not written under their own name: those left out, and a package that
 * passes. The same name in libtorrent. */
std::string parts_path(tor_t const &t)
{
    return t.dir + "/." + t.hash + ".parts";
}

bool in_engine(tor_t const &t)
{
    return t.h.is_valid() || t.adding;
}

int goal_of(tor_t const &t)
{
    return t.goal == TOR_GOAL_DEFAULT ? g.ratio : t.goal;
}

/* ---------------------------------------------------------------- saving the list */

void save_list()
{
    jb_t b;
    jb_init(&b);
    jb_printf(&b, "{\"accepted\":%s,\"awake\":%s,\"map_port\":%s,\"up_limit\":%lld,\"ratio\":%d,\"torrents\":[", g.accepted ? "true" : "false",
              g.awake ? "true" : "false", g.map_port ? "true" : "false", g.up_limit, g.ratio);
    bool first = true;
    for (auto &p : g.list) {
        tor_t const &t = *p;
        if (t.erase || t.hash.empty()) continue;
        std::string want, extras, gone;
        for (auto &f : t.files) {
            want += f.want ? '1' : '0';
            extras += (char)('0' + (f.extra <= TOR_EXTRA_DONE ? f.extra : TOR_EXTRA_NONE));
            gone += f.gone ? '1' : '0';
        }
        jb_printf(&b, "%s\n{\"id\":%d,\"state\":%d,\"paused\":%s,\"verify\":%s,\"goal\":%d,\"added\":%lld,\"finished\":%lld,\"have\":%lld,\"sent\":%lld,"
                  "\"sent_before\":%lld,\"stream\":%d,\"handed\":%s,\"keep\":%s,\"installed\":%s,\"read\":%lld,\"hash\":", first ? "" : ",", t.id,
                  (int)t.state, t.paused ? "true" : "false", t.verify ? "true" : "false", t.goal, t.added, t.finished, t.have, t.sent, t.sent_before,
                  t.stream, t.handed ? "true" : "false", t.keep ? "true" : "false", t.installed ? "true" : "false", t.pass.reader.at);
        p->pass.saved = t.pass.reader.at;
        first = false;
        jb_str(&b, t.hash.c_str());
        jb_printf(&b, ",\"name\":");
        jb_str(&b, t.name.c_str());
        jb_printf(&b, ",\"dir\":");
        jb_str(&b, t.dir.c_str());
        jb_printf(&b, ",\"root\":");
        jb_str(&b, t.root.c_str());
        jb_printf(&b, ",\"why\":");
        jb_str(&b, t.why.c_str());
        jb_printf(&b, ",\"error\":");
        jb_str(&b, t.error.c_str());
        jb_printf(&b, ",\"stream_error\":");
        jb_str(&b, t.stream_error.c_str());
        jb_printf(&b, ",\"want\":\"%s\",\"extras\":\"%s\",\"gone\":\"%s\"}", want.c_str(), extras.c_str(), gone.c_str());
    }
    jb_printf(&b, "]}\n");
    if (!b.failed) write_file(g.list_file, b.buf, b.len);
    jb_free(&b);
    g.list_dirty = false;
}

/* ---------------------------------------------------------------- what a torrent holds */

lt::load_torrent_limits limits()
{
    lt::load_torrent_limits l;
    l.max_buffer_size = TOR_FILE_MAX * 2;
    return l;
}

/* Reads names and sizes. Returns false with err set when the torrent cannot be used here. */
bool take_info(tor_t &t, lt::torrent_info const &ti, std::string &err)
{
    lt::file_storage const &fo = ti.layout();
    if (fo.num_files() > TOR_FILES_MAX) {
        err = "the torrent has too many files";
        return false;
    }
    char clean[FS_PATH_MAX];
    std::vector<bool> want, gone;
    std::vector<unsigned char> extra;
    for (auto &f : t.files) {
        want.push_back(f.want);
        extra.push_back(f.extra);
        gone.push_back(f.gone);
    }
    t.files.clear();
    t.piece_len = ti.piece_length();
    t.name = ti.name();
    t.single = fo.num_files() == 1 && fo.file_path(lt::file_index_t(0)).find('/') == std::string::npos;
    std::set<std::string> seen;
    std::string first_root;
    for (lt::file_index_t i : fo.file_range()) {
        file_t f;
        if (!tor_clean_path(fo.file_path(i).c_str(), clean, sizeof(clean))) {
            err = "a file name in the torrent is too long";
            return false;
        }
        f.path = clean;
        f.size = fo.file_size(i);
        f.pad = fo.pad_file_at(i) || (fo.file_flags(i) & lt::file_storage::flag_symlink);
        size_t n = t.files.size();
        f.want = !f.pad && (n < want.size() ? want[n] : true);
        f.extra = n < extra.size() ? extra[n] : TOR_EXTRA_NONE;
        f.gone = n < gone.size() ? gone[n] : false;
        /* Two names can become the same one, and the drives do not tell upper from lower case */
        if (!f.pad) {
            std::string base = f.path;
            for (int k = 1;; k++) {
                std::string low = f.path;
                for (auto &c : low) c = (char)tolower((unsigned char)c);
                if (seen.insert(low).second) break;
                size_t dot = base.rfind('.'), slash = base.rfind('/');
                if (dot == std::string::npos || (slash != std::string::npos && dot < slash + 2)) dot = base.size();
                f.path = base.substr(0, dot) + " (" + std::to_string(k) + ")" + base.substr(dot);
            }
        }
        if (first_root.empty() && !f.pad) first_root = f.path.substr(0, f.path.find('/'));
        t.files.push_back(std::move(f));
    }
    if (first_root.empty()) {
        err = "the torrent has no files";
        return false;
    }
    if (t.root.empty()) t.root = first_root;
    return true;
}

/* Which pieces the wanted files need, and their size */
void make_map(tor_t &t)
{
    long long at = 0;
    t.size = 0;
    long long total = 0;
    for (auto &f : t.files) total += f.size;
    int pieces = t.piece_len > 0 ? (int)((total + t.piece_len - 1) / t.piece_len) : 0;
    std::vector<unsigned char> map((size_t)pieces, TOR_SKIP);
    for (size_t i = 0; i < t.files.size(); i++) {
        file_t const &f = t.files[i];
        if (f.want && f.size > 0) {
            t.size += f.size;
            for (long long p = at / t.piece_len; p <= (at + f.size - 1) / t.piece_len && !(passes(t, i) && t.installed); p++) {
                /* What the PS5 read of a package that is not kept does not come again by itself */
                bool read = passes(t, i) && p * t.piece_len >= at && (p + 1) * t.piece_len <= at + t.pass.reader.at;
                if (map[(size_t)p] == TOR_SKIP) map[(size_t)p] = read ? TOR_GONE : TOR_MISSING;
            }
        }
        at += f.size;
    }
    t.map.swap(map);
    t.first = t.end = 0;
}

void count_have(tor_t &t)
{
    long long missing = 0;
    for (unsigned char c : t.map) missing += c == TOR_MISSING ? t.piece_len : 0;
    t.have = missing == 0 ? t.size : t.size > missing ? t.size - missing : 0;
}

/* ---------------------------------------------------------------- the engine */

sp settings()
{
    sp p;
    p.set_int(sp::upload_rate_limit, (int)std::min<long long>(g.up_limit, 0x7fffffff));
    p.set_bool(sp::enable_upnp, g.map_port);
    p.set_bool(sp::enable_natpmp, g.map_port);
    return p;
}

/* The receive buffer to ask for each connection, the largest the system takes; 0 leaves its own. libtorrent asks for
 * none, and with 64 KB a torrent with 5 seeds stood still at 1.7 MB/s for 9 minutes (PS5 13.60, 22 Dec), as each
 * connection of a download did (1 Dec). */
int receive_buffer()
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), before = 0, now = 0, want = RCVBUF_WANT;
    if (fd < 0) return 0;
    socklen_t len = sizeof(before);
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &before, &len);
    while (want > before && setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want)) != 0) want /= 2;
    if (want <= before) want = 0;
    len = sizeof(now);
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &now, &len);
    close(fd);
    log_line("torrent: receive buffer of a connection %d KB -> %d KB", before / 1024, now / 1024);
    return want;
}

/* Who gives the data and how fast, without saying who they are */
void log_peers(tor_t const &t, std::vector<lt::peer_info> peers)
{
    std::sort(peers.begin(), peers.end(), [](lt::peer_info const &a, lt::peer_info const &b) { return a.payload_down_speed > b.payload_down_speed; });
    std::string line;
    int choked = 0, connecting = 0;
    for (size_t i = 0; i < peers.size(); i++) {
        lt::peer_info const &p = peers[i];
        if (p.flags & (lt::peer_info::connecting | lt::peer_info::handshake)) connecting++;
        else if (p.flags & lt::peer_info::remote_choked) choked++;
        if (i >= PEERS_LOGGED || p.payload_down_speed < 1024) continue;
        char one[96];
        snprintf(one, sizeof(one), ", %s %d KB/s (%d asked)", p.flags & lt::peer_info::utp_socket ? "uTP" : "TCP", p.payload_down_speed >> 10,
                 p.download_queue_length);
        line += one;
    }
    log_line("torrent %s: %d connection(s), %d connecting, %d not giving%s", tag(t).c_str(), (int)peers.size(), connecting, choked, line.c_str());
}

void open_engine()
{
    std::vector<char> old;
    lt::session_params params;
    lt::error_code ec;
    if (read_file(g.session_file, old, 1 << 20)) {
        lt::bdecode_node n = lt::bdecode(old, ec);
        if (!ec) params = lt::read_session_params(n, lt::session::save_dht_state);
    }
    sp p = settings();
    const char *local = getenv("PS5DM_TOR_LOCAL"); /* the host tests stay on this computer */
    std::string listen = local ? std::string("127.0.0.1:") + local : "0.0.0.0:" + std::to_string(PORT_FIRST) + ",[::]:" + std::to_string(PORT_FIRST);
    p.set_str(sp::listen_interfaces, listen);
    p.set_int(sp::max_retry_port_bind, 20);
    p.set_int(sp::connections_limit, 200);
    p.set_int(sp::recv_socket_buffer_size, receive_buffer());
    p.set_int(sp::mixed_mode_algorithm, sp::prefer_tcp); /* the other choice holds TCP back while somebody uses uTP */
    p.set_int(sp::active_downloads, 3);
    p.set_int(sp::active_seeds, 5);
    p.set_int(sp::active_limit, 12);
    p.set_int(sp::aio_threads, 4);
    p.set_int(sp::hashing_threads, 2);
    p.set_int(sp::max_queued_disk_bytes, 64 << 20);
    p.set_int(sp::stop_tracker_timeout, 2);
    /* An error of the drive is ours to handle, and a torrent being checked must not start writing by itself */
    p.set_int(sp::optimistic_disk_retry, 0x3fffffff);
    p.set_int(sp::alert_queue_size, 20000);
    p.set_int(sp::alert_mask, lt::alert_category::error | lt::alert_category::status | lt::alert_category::storage |
                                  lt::alert_category::piece_progress | lt::alert_category::file_progress | lt::alert_category::port_mapping |
                                  lt::alert_category::stats);
    if (local) {
        p.set_bool(sp::enable_dht, false);
        p.set_bool(sp::enable_lsd, false);
        p.set_bool(sp::enable_upnp, false);
        p.set_bool(sp::enable_natpmp, false);
        p.set_bool(sp::enable_outgoing_utp, false); /* two clients calling each other at once wait 15 s over uTP */
        p.set_bool(sp::allow_multiple_connections_per_ip, true);
    }
    params.settings = p;
    try {
        g.ses = std::make_unique<lt::session>(std::move(params));
        g.error.clear();
        struct rlimit files = {};
        getrlimit(RLIMIT_NOFILE, &files);
        log_line("torrent: up to %lld open files", (long long)files.rlim_cur);
        log_line("torrent: engine started (libtorrent %s)", lt::version());
    } catch (std::exception const &e) {
        g.error = e.what();
        log_line("torrent: the engine did not start: %s", e.what());
    }
    g.ses_at = now_ms();
    g.down_limit = -1;
    g.port = g.dht = 0;
    g.incoming = g.mapped = false;
    g.m_dht = lt::find_metric_idx("dht.dht_nodes");
    g.m_queue = lt::find_metric_idx("disk.queued_write_bytes");
    g.m_in = lt::find_metric_idx("net.has_incoming_connections");
}

/* Without the lock: closing says goodbye to the trackers, for up to two seconds */
void close_engine(std::unique_ptr<lt::session> ses)
{
    if (!ses) return;
    long long t0 = now_ms();
    std::vector<char> state = lt::write_session_params_buf(ses->session_state(lt::session::save_dht_state));
    write_file(g.session_file, state.data(), state.size());
    /* libtorrent closes its UDP socket first and then waits for every uTP connection to give up repeating its goodbye:
     * 23 s after a fast download (PC, 22 Dec), and a new copy of the payload waits 10 s for the old one */
    sp s;
    s.set_int(sp::utp_num_resends, 1);
    s.set_int(sp::utp_fin_resends, 1);
    s.set_int(sp::utp_min_timeout, 100);
    ses->apply_settings(s);
    ses.reset();
    log_line("torrent: engine closed in %lld ms", now_ms() - t0);
}

void fail(tor_t &t, std::string const &why)
{
    t.state = FAILED;
    t.error = why;
    t.paused = false;
    g.list_dirty = true;
    log_line("torrent %s: failed: %s", tag(t).c_str(), why.c_str());
    notify_ps5(ui_text(UI_TOR_FAILED), t.name.empty() ? "torrent" : t.name.c_str());
}

void done(tor_t &t, const char *why)
{
    t.state = DONE;
    t.why = why;
    g.list_dirty = true;
    log_line("torrent %s: seeding is over (%s), %lld bytes given back", tag(t).c_str(), why, t.sent);
}

/* A torrent whose package was not kept: there is nothing to seed */
void ended(tor_t &t)
{
    t.state = DONE;
    t.paused = false;
    t.why = "installed";
    t.have = t.size;
    t.finished = (long long)time(nullptr);
    g.list_dirty = true;
    log_line("torrent %s: over, %lld bytes, its package was not kept", tag(t).c_str(), t.size);
}

/* Should libtorrent have it now? */
bool belongs(tor_t const &t)
{
    return g.accepted && !g.stop && !t.held && !t.paused && !t.erase && !t.restart && !t.fetching && (t.state == GETTING || t.state == DOWN || t.state == SEED);
}

/* ---- a package that is not kept (docs/SPECS.md, "Not keeping the package") ---- */

/* The pieces of it to have now. The last one is out of them. */
void hold_of(tor_t const &t, int *lo, int *hi)
{
    long long from, to, size = t.files[(size_t)t.stream].size;
    int other;
    tor_hold_span(t.pass.reader.at, size, g.unit, &from, &to);
    span_of(t, t.stream, from, 1, lo, &other);
    span_of(t, t.stream, to - 1, 1, &other, hi);
    ++*hi;
}

/* Before libtorrent has it. The package is a file libtorrent does not want, whose pieces are wanted all the same: they go
 * to its part file, in places that are used again (tools/patch_libtorrent.py). Nothing that was in that file is trusted. */
void start_passing(tor_t &t, lt::add_torrent_params &p)
{
    int first, last;
    unlink(parts_path(t).c_str());
    p.unfinished_pieces.clear();
    for (size_t i = 0; i < t.files.size(); i++) {
        if ((t.files[i].want && !passes(t, i)) || t.files[i].size <= 0) continue;
        span_of(t, (int)i, 0, t.files[i].size, &first, &last);
        for (int k = first; k <= last && k < p.have_pieces.size(); k++) p.have_pieces.clear_bit(lt::piece_index_t(k));
    }
    long long at = t.pass.reader.at;
    t.pass = pass_t();
    t.pass.reader.at = t.pass.saved = at;
    t.pass.asked = now_ms();
    t.pass.info = p.ti;
    span_of(t, t.stream, 0, t.files[(size_t)t.stream].size, &first, &last);
    hold_of(t, &t.pass.lo, &t.pass.hi);
    for (int i = 0; i < (int)t.map.size(); i++) {
        bool later = i >= first && i <= last && (i < t.pass.lo || i >= t.pass.hi) && !t.installed;
        p.piece_priorities.push_back(t.map[(size_t)i] == TOR_MISSING && !later ? lt::default_priority : lt::dont_download);
    }
}

/* What was here of the package is gone with its part file: what the installer read counts as passed, the rest is to come */
void emptied(tor_t &t)
{
    long long at = 0, read = t.pass.reader.at;
    int first, last;
    for (int i = 0; i < t.stream; i++) at += t.files[(size_t)i].size;
    span_of(t, t.stream, 0, t.files[(size_t)t.stream].size, &first, &last);
    for (long long i = first; i <= last && i < (long long)t.map.size(); i++)
        if (t.map[(size_t)i] != TOR_SKIP) t.map[(size_t)i] = i * t.piece_len >= at && (i + 1) * t.piece_len <= at + read ? TOR_GONE : TOR_MISSING;
    count_have(t);
    unlink(parts_path(t).c_str());
}

/* The installation came to nothing, and so did what was read for it: another try starts from the beginning */
void not_installed(tor_t &t, const char *why)
{
    t.handed = false;
    t.pass.reader = {};
    emptied(t);
    fail(t, why);
}

/* How much of the package has passed, or is here */
long long passed(tor_t const &t)
{
    long long size = t.files[(size_t)t.stream].size, missing = 0;
    int first, last;
    if (t.installed) return size;
    span_of(t, t.stream, 0, size, &first, &last);
    for (int i = first; i <= last && i < (int)t.map.size(); i++) missing += t.map[(size_t)i] == TOR_MISSING ? t.piece_len : 0;
    return std::max<long long>(0, size - missing);
}

void enter(tor_t &t)
{
    std::vector<char> buf;
    lt::error_code ec;
    struct stat st;
    if (t.state != GETTING) {
        /* A drive taken out: wait for it. The files alone gone is another thing. */
        t.no_drive = stat(t.dir.c_str(), &st) != 0;
        if (t.no_drive) return;
        if (t.state == SEED && lstat(root_path(t).c_str(), &st) != 0) return done(t, "missing");
        if (t.state == DOWN && t.keep && t.have > 0 && lstat(root_path(t).c_str(), &st) != 0) {
            t.have = 0;
            t.recheck = true;
            return fail(t, "its files are gone");
        }
    }
    if (!read_file(resume_path(t), buf, TOR_FILE_MAX * 4)) return fail(t, "its saved data is gone");
    lt::add_torrent_params p = lt::read_resume_data(buf, ec, limits());
    if (ec || (t.state != GETTING && !p.ti)) return fail(t, "its saved data cannot be read");
    p.save_path = t.dir;
    p.userdata = lt::client_data_t(&t);
    p.flags = lt::torrent_flags::default_flags;
    p.piece_priorities.clear();
    p.file_priorities.clear();
    p.renamed_files.clear();
    if (t.recheck || t.verify) {
        p.have_pieces.clear();
        p.verified_pieces.clear();
        p.unfinished_pieces.clear();
    }
    t.recheck = false;
    if (t.state == GETTING) {
        p.flags |= lt::torrent_flags::default_dont_download;
        p.flags &= ~(lt::torrent_flags::auto_managed | lt::torrent_flags::paused);
    } else {
        char type[32];
        make_map(t);
        t.in_order = fs_writes_in_order(t.dir.c_str(), type, sizeof(type)) != 0;
        /* Moved to a USB drive while it was paused */
        if (t.in_order && t.state == DOWN && streams(t)) {
            if (!t.keep) return fail(t, "this drive cannot install while it downloads");
            t.stream_error = "this drive cannot install while it downloads";
        }
        for (size_t i = 0; i < t.files.size(); i++) {
            p.file_priorities.push_back(t.files[i].want && !passes(t, i) ? lt::default_priority : lt::dont_download);
            if (!t.files[i].pad) p.renamed_files[lt::file_index_t((int)i)] = passes(t, i) ? "." + t.hash + ".passing" : rel_path(t, i);
        }
        if (!t.keep) start_passing(t, p);
        for (size_t i = 0; i < t.map.size(); i++)
            if (t.map[i] == TOR_MISSING && lt::piece_index_t((int)i) < p.have_pieces.end_index() && p.have_pieces[lt::piece_index_t((int)i)])
                t.map[i] = TOR_HAVE;
        if (t.state == SEED || t.verify) p.flags |= lt::torrent_flags::upload_mode;
        if (t.state == DOWN && streams(t)) p.flags |= lt::torrent_flags::sequential_download;
        if (t.in_order && t.state == DOWN) {
            int n = (int)t.map.size();
            p.flags |= lt::torrent_flags::sequential_download;
            t.first = tor_first_missing(t.map.data(), n, 0);
            t.end = tor_window_end(t.map.data(), n, t.first, tor_window_pieces(t.piece_len, t.doublings));
            for (int i = 0; i < n; i++) p.piece_priorities.push_back(i < t.end && t.map[(size_t)i] != TOR_SKIP ? lt::default_priority : lt::dont_download);
        }
        log_line("torrent %s: to the engine to %s, %lld of %lld bytes, drive %s%s%s%s", tag(t).c_str(), t.state == SEED ? "seed" : "download", t.have,
                 t.size, type, t.in_order ? ", in order" : streams(t) ? ", the package first" : "", t.keep ? "" : " and not kept",
                 t.verify ? ", checking what is there" : "");
    }
    t.adding = true;
    t.flushing = false;
    t.hurried.clear();
    t.front_piece = -1;
    t.front_at = 0;
    t.front_tries = 0;
    t.first_at = t.saved_at = t.last_data = now_ms();
    t.check_pct = -1;
    t.ask_wait = ASK_FIRST_MS;
    t.ask_at = t.first_at + t.ask_wait;
    g.ses->async_add_torrent(std::move(p));
}

/* A package that is not kept leaves nothing behind, not even while it is paused: what is still to be read comes again */
void take_out(tor_t &t)
{
    t.leaving = REMOVING;
    if (t.keep) g.ses->remove_torrent(t.h);
    else g.ses->remove_torrent(t.h, lt::session::delete_partfile);
}

void leave(tor_t &t)
{
    t.leaving = SAVING;
    t.leave_at = now_ms();
    if (t.erase) take_out(t);
    else t.h.save_resume_data(lt::torrent_handle::save_info_dict | lt::torrent_handle::flush_disk_cache);
}

/* How what a reader waits for comes first. A package that is kept has libtorrent's top priority for it. In order,
 * libtorrent 2.1.3 looks for top priority only until the first piece without it, in a list that also goes by how many
 * people have a piece, and then leaves out every piece with it: with people who have only parts of the torrent, nobody is
 * asked for the very piece that is waited for. One that is not kept has where the order starts instead. */
bool by_order(tor_t const &t)
{
    return !t.keep;
}

/* The first piece to ask for: what is waited for where the installer is, and what it reads far from there, by turns */
int order_from(tor_t &t, int first, long long now)
{
    pass_t &k = t.pass;
    bool near = false;
    int far = -1;
    for (auto i = k.waits.begin(); i != k.waits.end();) {
        if (t.map[(size_t)i->first] != TOR_MISSING || now - i->second > 4 * READ_WAIT_MS) {
            i = k.waits.erase(i);
            continue;
        }
        if (i->first >= k.lo && i->first < k.hi) near = true;
        else if (far < 0) far = i->first;
        ++i;
    }
    if (far >= 0 && (!near || now / 1000 % 2)) return far;
    return near ? tor_first_missing(t.map.data(), k.hi, k.lo) : first;
}

/* Asks the fastest peer that does not already hold each missing block of a stalled piece, on libtorrent's own thread.
 * libtorrent's set_piece_deadline() skips already-requested pieces while m_average_piece_time is 0 and skips busy fast
 * peers whose download_queue_time exceeds 2 s (default request_queue_time is 3 s). */
void ask_others(tor_t &t, int piece)
{
    std::weak_ptr<lt::aux::torrent> inside = t.h.native_handle();
    boost::asio::post(g.ses->get_context(), [inside, piece] {
        try {
            auto in = inside.lock();
            if (!in || in->is_aborted() || !in->valid_metadata() || !in->has_picker() || in->upload_mode() || in->is_seed()) return;
            lt::piece_index_t p(piece);
            if (p < lt::piece_index_t(0) || p >= in->torrent_file().end_piece() || in->have_piece(p)) return;
            if (in->picker().piece_priority(p) == lt::dont_download) return;
            std::vector<lt::aux::peer_connection *> peers;
            for (lt::aux::peer_connection *c : *in) {
                if (c->type() != lt::connection_type::bittorrent || !c->can_request_time_critical() || !c->has_piece(p)) continue;
                peers.push_back(c);
            }
            if (peers.empty()) return;
            std::sort(peers.begin(), peers.end(), [](lt::aux::peer_connection const *a, lt::aux::peer_connection const *b) {
                return a->download_queue_time(16 * 1024) < b->download_queue_time(16 * 1024);
            });
            int nblocks = in->picker().blocks_in_piece(p);
            std::set<lt::aux::peer_connection *> asked;
            for (int b = 0; b < nblocks; b++) {
                lt::piece_block pb(p, b);
                if (in->picker().is_downloaded(pb)) continue;
                bool busy = in->picker().is_requested(pb);
                for (lt::aux::peer_connection *c : peers) {
                    auto const &dq = c->download_queue();
                    auto const &rq = c->request_queue();
                    auto same = [&](lt::aux::pending_block const &x) { return x.block == pb; };
                    if (std::any_of(dq.begin(), dq.end(), same)) continue;
                    if (std::any_of(rq.begin(), rq.end(), same)) {
                        if (c->make_time_critical(pb)) {
                            asked.insert(c);
                            break;
                        }
                        continue;
                    }
                    auto flags = lt::aux::peer_connection::time_critical | (busy ? lt::aux::peer_connection::busy : lt::aux::request_flags_t{});
                    if (c->add_request(pb, flags)) {
                        asked.insert(c);
                        break;
                    }
                }
            }
            for (lt::aux::peer_connection *c : asked) c->send_block_requests();
        } catch (std::exception const &e) {
            log_line("torrent: error while asking others for a piece: %s", e.what());
        }
    });
}

/* The package goes first, in order. Said again every second: libtorrent takes no range before a torrent runs, and does
 * not tell. */
void package_first(tor_t &t, long long now)
{
    int first, last;
    span_of(t, t.stream, 0, t.files[(size_t)t.stream].size, &first, &last);
    first = tor_first_missing(t.map.data(), last + 1, first);
    if (!t.handed && !t.queued && t.peers > 0 && first <= last) {
        if (first != t.front_piece) {
            t.front_piece = first;
            t.front_at = now;
            t.front_tries = 0;
        } else if (t.front_tries < 3 && now - t.front_at > URGENT_MS) {
            if (t.front_tries == 0) log_line("torrent %s: piece %d held up at start, asking others", tag(t).c_str(), first);
            t.front_tries++;
            t.front_at = now;
            ask_others(t, first);
        }
    } else {
        t.front_piece = -1;
        t.front_at = 0;
        t.front_tries = 0;
    }
    if (by_order(t)) first = order_from(t, first, now);
    if (first <= last) t.h.set_sequential_range(lt::piece_index_t(first), lt::piece_index_t(last));
}

/* When all that was asked for is here, libtorrent calls the torrent finished and hangs up on who gives it, and the
 * installer would wait for new connections each time. So one piece nobody waits for is asked for, and kept from being
 * downloaded: this one, or none for -1. It takes no room. On libtorrent's own thread, like forget(). */
void hold_open(tor_t &t, int piece)
{
    int old = t.pass.post;
    std::weak_ptr<lt::aux::torrent> inside = t.h.native_handle();
    t.pass.post = piece;
    boost::asio::post(g.ses->get_context(), [inside, piece, old] {
        try {
            auto in = inside.lock();
            if (!in || in->is_aborted() || !in->has_picker() || in->is_seed()) return;
            if (piece >= 0 && !in->have_piece(lt::piece_index_t(piece))) {
                in->set_piece_priority(lt::piece_index_t(piece), lt::low_priority);
                in->picker().mark_as_downloading(lt::piece_block(lt::piece_index_t(piece), 0), nullptr);
                in->picker().lock_piece(lt::piece_index_t(piece));
            }
            if (old >= 0 && !in->have_piece(lt::piece_index_t(old))) {
                in->set_piece_priority(lt::piece_index_t(old), lt::dont_download);
                in->picker().restore_piece(lt::piece_index_t(old));
            }
        } catch (std::exception const &e) {
            log_line("torrent: error while a torrent is held open: %s", e.what());
        }
    });
}

/* A reader waits for these pieces. One that is gone comes again. */
void hurry(tor_t &t, int first, int last)
{
    for (int i = first; i <= last && i < (int)t.map.size(); i++) {
        if (i == t.pass.post) hold_open(t, -1);
        if (t.map[(size_t)i] == TOR_GONE) t.map[(size_t)i] = TOR_MISSING;
        if (t.map[(size_t)i] == TOR_MISSING && t.hurried.insert(i).second)
            t.h.piece_priority(lt::piece_index_t(i), by_order(t) ? lt::default_priority : lt::top_priority);
    }
}

held_t *held_piece(int id, int piece)
{
    for (auto &b : g.held)
        if (b.id == id && b.piece == piece) return &b;
    return nullptr;
}

void drop_held(int id, int piece)
{
    g.held.erase(std::remove_if(g.held.begin(), g.held.end(), [&](held_t const &b) { return b.id == id && (piece < 0 || b.piece == piece); }), g.held.end());
}

/* Asks libtorrent for a piece that passed its check: it can still be on its way to the drive, so the file is not read */
void ask_piece(tor_t &t, int piece, long long now)
{
    drop_held(t.id, piece);
    while (g.held.size() >= READ_KEEP_LEAST && (long long)(g.held.size() + 1) * t.piece_len > READ_KEEP)
        g.held.erase(std::min_element(g.held.begin(), g.held.end(), [](held_t const &a, held_t const &b) { return a.used < b.used; }));
    held_t b;
    b.id = t.id;
    b.piece = piece;
    b.asked = b.used = now;
    g.held.push_back(std::move(b));
    t.h.read_piece(lt::piece_index_t(piece));
}

/* Asks for what comes next, half a unit at a time */
void move_hold(tor_t &t)
{
    pass_t &k = t.pass;
    int first, last, lo, hi, at, other;
    long long size = t.files[(size_t)t.stream].size;
    span_of(t, t.stream, 0, size, &first, &last);
    span_of(t, t.stream, std::min(k.reader.at, size - 1), 1, &at, &other);
    hold_of(t, &lo, &hi);
    if (hi == k.hi || (hi > k.hi && hi <= last && (long long)(hi - k.hi) * t.piece_len < g.unit / 2)) return;
    std::vector<std::pair<lt::piece_index_t, lt::download_priority_t>> change;
    for (int i = first; i <= last; i++) {
        unsigned char &piece = t.map[(size_t)i];
        bool now = i >= lo && i < hi, was = i >= k.lo && i < k.hi;
        if (now && i >= at && piece == TOR_GONE) {
            piece = TOR_MISSING;
            was = false;
        }
        if (piece != TOR_MISSING || now == was) continue;
        change.emplace_back(lt::piece_index_t(i), now ? lt::default_priority : lt::dont_download);
        t.hurried.erase(i); /* a reader that waits for it asks again */
    }
    k.lo = lo;
    k.hi = hi;
    if (k.post >= at && k.post < hi) hold_open(t, -1);
    if (!change.empty()) t.h.prioritize_pieces(change);
}

/* Which piece keeps the torrent open: the first that passed, or until there is one, one in the middle of what is far */
void keep_open(tor_t &t)
{
    int first, last;
    span_of(t, t.stream, 0, t.files[(size_t)t.stream].size, &first, &last);
    if (t.pass.post >= 0 && t.map[(size_t)t.pass.post] == TOR_GONE) return;
    for (int i = first; i <= last; i++)
        if (t.map[(size_t)i] == TOR_GONE) return hold_open(t, i);
    int far = t.pass.hi + (last - t.pass.hi) / 2;
    if (t.pass.post < 0 && far < last && t.map[(size_t)far] == TOR_MISSING && !t.hurried.count(far)) hold_open(t, far);
}

/* These pieces leave the drive. libtorrent never takes a piece back by itself, so this goes to its own thread, the only
 * one that may touch the inside of a torrent: the piece is missing again, the people connected are told and get nothing
 * more of it, and its place in the part file is free once every operation in course on it is over. */
void forget(tor_t &t, std::vector<int> const &pieces)
{
    int at, other;
    long long now = now_ms();
    span_of(t, t.stream, std::min(t.pass.reader.at, t.files[(size_t)t.stream].size - 1), 1, &at, &other);
    std::vector<std::pair<lt::piece_index_t, lt::download_priority_t>> out;
    for (int i : pieces) {
        t.map[(size_t)i] = i < at ? TOR_GONE : TOR_MISSING;
        t.hurried.erase(i);
        t.pass.used.erase(i);
        t.pass.aside.erase(i);
        t.pass.going[i] = now;
        drop_held(t.id, i);
        out.emplace_back(lt::piece_index_t(i), lt::dont_download);
    }
    std::weak_ptr<lt::aux::torrent> inside = t.h.native_handle();
    boost::asio::post(g.ses->get_context(), [inside, out] {
        try {
            auto in = inside.lock();
            if (!in || in->is_aborted() || !in->has_storage() || !in->has_picker() || in->is_seed()) return;
            in->prioritize_piece_list(out);
            for (auto const &p : out) {
                if (!in->have_piece(p.first)) continue;
                in->picker().we_dont_have(p.first);
                for (lt::aux::peer_connection *c : *in) {
                    auto alive = c->self();
                    c->reject_piece(p.first);
                    if (c->type() == lt::connection_type::bittorrent) static_cast<lt::aux::bt_peer_connection *>(c)->write_dont_have(p.first);
                }
                in->session().disk_thread().async_clear_piece(in->storage(), p.first, [](lt::piece_index_t) {});
            }
            in->recount_files();
            in->session().deferred_submit_jobs();
        } catch (std::exception const &e) {
            log_line("torrent: error while letting a package pass: %s", e.what());
        }
    });
}

/* What the installer left behind leaves the drive, many pieces at a time: each time everything else waits for a moment */
void let_pass(tor_t &t, long long now)
{
    pass_t &k = t.pass;
    long long at = 0, size = t.files[(size_t)t.stream].size;
    int first, last;
    for (int i = 0; i < t.stream; i++) at += t.files[(size_t)i].size;
    span_of(t, t.stream, 0, size, &first, &last);
    std::vector<int> out;
    for (int i = first; i <= last; i++) {
        if (t.map[(size_t)i] != TOR_HAVE || k.aside.count(i)) continue;
        auto used = k.used.find(i);
        long long from = (long long)i * t.piece_len - at;
        if (tor_may_drop(k.reader.at, size, from, from + t.piece_len, used == k.used.end() ? now : now - used->second, g.unit)) out.push_back(i);
    }
    if ((long long)out.size() * t.piece_len >= g.unit / 8) forget(t, out);
}

/* The installer was given n bytes at off, of this piece */
void was_given(tor_t &t, int piece, long long off, long long n)
{
    pass_t &k = t.pass;
    if (!tor_given(&k.reader, off, n, g.unit)) return;
    k.aside.insert(piece);
    if ((long long)k.aside.size() * t.piece_len <= g.unit || k.aside.size() == 1) return;
    /* More than was thought: the one used longest ago can leave, and comes again if it is asked for */
    k.aside.erase(std::min_element(k.aside.begin(), k.aside.end(), [&](int a, int b) { return k.used[a] < k.used[b]; }));
}

/* Are these the torrent's bytes? Its places are used over and over, and a wrong byte would ruin the installation, so
 * what comes back from the drive is checked once more. */
bool genuine(tor_t const &t, int piece, const char *data, int size)
{
    if (!t.pass.info || !t.pass.info->info_hashes().has_v1()) return true;
    return lt::hasher(data, size).final() == t.pass.info->hash_for_piece(lt::piece_index_t(piece));
}

/* The PS5 has the whole package. What is left of it goes, and the torrent goes on only for its other files. */
void was_installed(tor_t &t)
{
    bool others = false;
    int first, last;
    for (size_t i = 0; i < t.files.size(); i++) {
        if (!t.files[i].want || passes(t, i) || t.files[i].size <= 0) continue;
        span_of(t, (int)i, 0, t.files[i].size, &first, &last);
        for (int k = first; k <= last; k++) others |= t.map[(size_t)k] != TOR_HAVE;
    }
    t.installed = true;
    g.list_dirty = true;
    log_line("torrent %s: its package is installed%s", tag(t).c_str(), others ? ", the other files go on" : "");
    if (others) t.restart = true;
    else ended(t);
}

/* The window of a drive without sparse files: moved on every piece, so it is never empty */
void move_window(tor_t &t)
{
    int n = (int)t.map.size();
    int first = tor_first_missing(t.map.data(), n, t.first);
    if (first != t.first) {
        t.first = first;
        t.first_at = now_ms();
        t.doublings = 0;
    }
    if (!t.in_order || t.verify || !t.h.is_valid()) return;
    int end = tor_window_end(t.map.data(), n, t.first, tor_window_pieces(t.piece_len, t.doublings));
    for (; t.end < end; t.end++)
        if (t.map[(size_t)t.end] == TOR_MISSING) t.h.piece_priority(lt::piece_index_t(t.end), lt::default_priority);
}

/* Every wanted piece is here: the data goes to the drive before anybody is told */
void check_complete(tor_t &t)
{
    if (t.state != DOWN || t.verify || t.flushing || !t.h.is_valid() || t.leaving != STAYS) return;
    if (t.map.empty() || t.first < (int)t.map.size() || (!t.keep && !t.installed)) return;
    t.flushing = true;
    t.h.flush_cache();
}

void completed(tor_t &t)
{
    t.flushing = false;
    if (t.state != DOWN) return;
    if (!t.keep) return ended(t);
    bool again = t.finished != 0;
    t.have = t.size;
    t.state = SEED;
    t.finished = (long long)time(nullptr);
    t.sent_before = 0;
    t.why.clear();
    g.list_dirty = true;
    log_line("torrent %s: complete, %lld bytes", tag(t).c_str(), t.size);
    if (!again) notify_ps5(ui_text(UI_TOR_DONE), t.name.c_str());
    if (goal_of(t) == 0) done(t, "noseed");
    else t.h.save_resume_data(lt::torrent_handle::save_info_dict);
    g.arrived.notify_all();
}

/* Files with these names were on the drive. One that holds nothing of the torrent is somebody else's: the torrent then
 * goes beside it, under another name. */
void verified(tor_t &t, std::vector<long long> const &good)
{
    struct stat st;
    bool foreign = false;
    for (size_t i = 0; i < t.files.size() && !foreign; i++)
        foreign = t.files[i].want && t.files[i].size > 0 && i < good.size() && good[i] == 0 && lstat(full_path(t, i).c_str(), &st) == 0 && st.st_size > 0;
    t.verify = false;
    g.list_dirty = true;
    if (foreign) {
        char free_path[FS_PATH_MAX * 2];
        fs_free_name(t.dir.c_str(), t.root.c_str(), free_path, sizeof(free_path));
        t.root = strrchr(free_path, '/') + 1;
        t.have = 0;
        t.recheck = t.restart = true;
        log_line("torrent %s: other files have its name, it goes beside them", tag(t).c_str());
        return;
    }
    t.have = 0;
    for (size_t i = 0; i < good.size() && i < t.files.size(); i++) t.have += t.files[i].want ? good[i] : 0;
    log_line("torrent %s: %lld of %lld bytes were already there", tag(t).c_str(), t.have, t.size);
    move_window(t);
    t.h.unset_flags(lt::torrent_flags::upload_mode);
    if (t.in_order) t.restart = true; /* the priorities were given before knowing what was there */
    check_complete(t);
}

/* ---------------------------------------------------------------- what libtorrent tells */

tor_t *owner(lt::torrent_alert const *a)
{
    if (!a->handle.is_valid()) return nullptr;
    return a->handle.userdata().get<tor_t>();
}

void take_pieces(tor_t &t, lt::typed_bitfield<lt::piece_index_t> const &p)
{
    /* What was told to go is not here again because of an older picture of the torrent */
    long long now = now_ms();
    for (auto i = t.pass.going.begin(); i != t.pass.going.end();)
        i = (i->first < p.size() && !p[lt::piece_index_t(i->first)]) || now - i->second > FORGET_MS ? t.pass.going.erase(i) : std::next(i);
    for (size_t i = 0; i < t.map.size() && (int)i < p.size(); i++)
        if (t.map[i] == TOR_MISSING && p[lt::piece_index_t((int)i)] && !t.pass.going.count((int)i)) t.map[i] = TOR_HAVE;
}

void on_status(lt::torrent_status const &s)
{
    if (!s.handle.is_valid()) return;
    tor_t *tp = s.handle.userdata().get<tor_t>();
    if (!tp || tp->state == GETTING) {
        if (tp) tp->peers = s.num_peers;
        return;
    }
    tor_t &t = *tp;
    bool checking = s.state == lt::torrent_status::checking_files || s.state == lt::torrent_status::checking_resume_data;
    t.down = s.download_payload_rate;
    t.up = s.upload_payload_rate;
    t.peers = s.num_peers;
    t.seeds = s.num_seeds;
    t.sent = std::max<long long>(t.sent, s.all_time_upload);
    t.queued = (s.flags & lt::torrent_flags::paused) && (s.flags & lt::torrent_flags::auto_managed);
    t.check_pct = s.state == lt::torrent_status::checking_files ? s.progress_ppm / 10000 : -1;
    if (t.down > 0) t.last_data = now_ms();
    if (checking || t.verify || t.leaving != STAYS) return;
    take_pieces(t, s.pieces);
    move_window(t);
    if (t.state == DOWN && !t.keep && !t.installed && s.pieces.size() > 0) keep_open(t);
    if (t.state == SEED && t.first < (int)t.map.size() && s.pieces.size() > 0) return done(t, "missing");
    count_have(t);
    check_complete(t);
}

void on_resume_data(tor_t &t, lt::add_torrent_params const &p)
{
    std::vector<char> buf = lt::write_resume_data_buf(p);
    write_file(resume_path(t), buf.data(), buf.size());
    t.saved_at = now_ms();
    if (t.state == GETTING && p.ti) {
        std::string err;
        if (take_info(t, *p.ti, err)) {
            t.state = CHOOSING;
            log_line("torrent %s: details received, %zu file(s)", tag(t).c_str(), t.files.size());
        } else {
            fail(t, err);
        }
        g.list_dirty = true;
    }
}

void remove_now(tor_t &t)
{
    if (t.leaving == SAVING) take_out(t);
}

std::string drive_error(lt::error_code const &e)
{
    if (e == boost::system::errc::no_space_on_device) return "the drive is full";
    return "the drive gave an error: " + e.message();
}

void on_alert(lt::alert *x)
{
    if (auto *a = lt::alert_cast<lt::state_update_alert>(x)) {
        for (auto &s : a->status) on_status(s);
    } else if (auto *a = lt::alert_cast<lt::piece_finished_alert>(x)) {
        tor_t *t = owner(a);
        size_t i = (size_t) static_cast<int>(a->piece_index);
        if (!t || i >= t->map.size() || t->verify) return;
        if (t->map[i] == TOR_MISSING) t->map[i] = TOR_HAVE;
        t->pass.going.erase((int)i);
        t->last_data = now_ms();
        move_window(*t);
        check_complete(*t);
        if (t->stream >= 0) g.arrived.notify_all();
    } else if (auto *a = lt::alert_cast<lt::read_piece_alert>(x)) {
        tor_t *t = owner(a);
        int piece = static_cast<int>(a->piece);
        held_t *b = t ? held_piece(t->id, piece) : nullptr;
        if (!b) return;
        if (a->error || !a->buffer) {
            log_line("torrent %s: piece %d was not read back (%s)", tag(*t).c_str(), piece, a->error.message().c_str());
            drop_held(t->id, piece);
            if (!t->keep && a->error == lt::errors::invalid_piece_index) {
                /* It was believed to be here and is not: asked for again */
                t->map[(size_t)piece] = TOR_MISSING;
                t->hurried.erase(piece);
            }
        } else if (!t->keep && !genuine(*t, piece, a->buffer.get(), a->size)) {
            log_line("torrent %s: piece %d came back wrong from the drive, it is downloaded again", tag(*t).c_str(), piece);
            forget(*t, {piece});
        } else {
            b->data = a->buffer;
            b->size = a->size;
        }
        g.arrived.notify_all();
    } else if (auto *a = lt::alert_cast<lt::add_torrent_alert>(x)) {
        tor_t *t = a->params.userdata.get<tor_t>();
        if (!t) return;
        t->adding = false;
        if (a->error) return fail(*t, a->error.message());
        t->h = a->handle;
        if (t->state == DOWN && streams(*t)) t->h.queue_position_top(); /* the PS5 waits for its data */
    } else if (auto *a = lt::alert_cast<lt::metadata_received_alert>(x)) {
        tor_t *t = owner(a);
        if (t && t->state == GETTING && t->leaving == STAYS) leave(*t);
    } else if (auto *a = lt::alert_cast<lt::save_resume_data_alert>(x)) {
        tor_t *t = owner(a);
        if (!t) return;
        if (!t->erase) on_resume_data(*t, a->params);
        remove_now(*t);
    } else if (auto *a = lt::alert_cast<lt::save_resume_data_failed_alert>(x)) {
        if (tor_t *t = owner(a)) remove_now(*t);
    } else if (auto *a = lt::alert_cast<lt::torrent_removed_alert>(x)) {
        tor_t *t = a->userdata.get<tor_t>();
        if (!t) return;
        t->h = lt::torrent_handle();
        t->leaving = STAYS;
        t->restart = t->flushing = t->queued = false;
        t->down = t->up = t->peers = t->seeds = 0;
        t->check_pct = -1;
        drop_held(t->id, -1);
        if (!t->keep && !t->installed && !t->map.empty()) emptied(*t);
        g.left.notify_all();
    } else if (auto *a = lt::alert_cast<lt::torrent_checked_alert>(x)) {
        tor_t *t = owner(a);
        if (t && t->verify) t->h.post_file_progress(lt::torrent_handle::piece_granularity);
        if (t) t->h.post_status(lt::torrent_handle::query_pieces);
    } else if (auto *a = lt::alert_cast<lt::file_progress_alert>(x)) {
        tor_t *t = owner(a);
        if (!t) return;
        std::vector<long long> good(a->files.begin(), a->files.end());
        for (size_t i = 0; i < good.size() && i < t->files.size(); i++) t->files[i].done = good[i];
        if (t->verify && t->leaving == STAYS) {
            /* The pieces first: verified() counts them */
            t->h.post_status(lt::torrent_handle::query_pieces);
            verified(*t, good);
        }
    } else if (auto *a = lt::alert_cast<lt::peer_info_alert>(x)) {
        if (tor_t *t = owner(a)) log_peers(*t, a->peer_info);
    } else if (auto *a = lt::alert_cast<lt::udp_error_alert>(x)) {
        if (a->operation == lt::operation_t::alloc_recvbuf) log_line("torrent: larger UDP buffer refused (%s)", a->error.message().c_str());
    } else if (auto *a = lt::alert_cast<lt::cache_flushed_alert>(x)) {
        tor_t *t = owner(a);
        if (t && t->flushing) completed(*t);
    } else if (auto *a = lt::alert_cast<lt::file_error_alert>(x)) {
        tor_t *t = owner(a);
        /* Somebody was promised a piece of a package that is not kept, and it is gone: they are told, and it goes on */
        if (t && !t->keep && a->error == lt::errors::partfile_missing_piece) return;
        if (t && (t->state == DOWN || t->state == SEED)) fail(*t, drive_error(a->error));
    } else if (auto *a = lt::alert_cast<lt::torrent_error_alert>(x)) {
        tor_t *t = owner(a);
        if (t && t->state != FAILED && t->state != DONE) fail(*t, a->error.message());
    } else if (auto *a = lt::alert_cast<lt::fastresume_rejected_alert>(x)) {
        tor_t *t = owner(a);
        if (!t || t->state == GETTING) return;
        log_line("torrent %s: its files changed, checking them again (%s)", tag(*t).c_str(), a->error.message().c_str());
        make_map(*t);
    } else if (auto *a = lt::alert_cast<lt::tracker_list_alert>(x)) {
        tor_t *t = owner(a);
        if (!t) return;
        t->trackers.clear();
        for (auto &e : a->trackers) {
            tracker_t k;
            size_t from = e.url.find("://");
            k.host = e.url.substr(0, e.url.find_first_of("/?", from == std::string::npos ? 0 : from + 3)); /* the rest can hold the user's key */
            for (auto &ep : e.endpoints)
                for (auto &ih : ep.info_hashes) {
                    if (ih.fails == 0 && (ih.start_sent || ih.scrape_complete >= 0)) k.ok = true;
                    else if (ih.last_error && k.answer.empty()) k.answer = ih.message.empty() ? ih.last_error.message() : ih.message;
                }
            if (k.ok) k.answer.clear();
            t->trackers.push_back(std::move(k));
        }
    } else if (auto *a = lt::alert_cast<lt::listen_succeeded_alert>(x)) {
        if (!g.port) log_line("torrent: listening on port %d", a->port);
        g.port = a->port;
    } else if (auto *a = lt::alert_cast<lt::listen_failed_alert>(x)) {
        log_line("torrent: port %d refused (%s)", a->port, a->error.message().c_str());
    } else if (auto *a = lt::alert_cast<lt::portmap_alert>(x)) {
        if (!g.mapped) log_line("torrent: the router opened port %d", a->external_port);
        g.mapped = true;
    } else if (auto *a = lt::alert_cast<lt::portmap_error_alert>(x)) {
        static long long said;
        if (now_ms() - said > 60000) log_line("torrent: the router did not open the port (%s)", a->error.message().c_str());
        said = now_ms();
    } else if (auto *a = lt::alert_cast<lt::session_stats_alert>(x)) {
        auto c = a->counters();
        if (g.m_dht >= 0) g.dht = (int)c[g.m_dht];
        if (g.m_in >= 0 && c[g.m_in] > 0) g.incoming = true;
        if (g.m_queue >= 0) g.queue = c[g.m_queue];
    }
}

/* ---------------------------------------------------------------- the torrent thread */

/* Once a second, for what is in the engine */
void tick(long long now)
{
    long long down = 0, up = 0;
    for (auto &p : g.list) {
        tor_t &t = *p;
        if (!t.h.is_valid()) continue;
        down += t.down;
        up += t.up;
        if (t.leaving != STAYS) continue;
        if (t.state == DOWN && !t.keep && !t.installed) {
            move_hold(t);
            let_pass(t, now);
            if (std::llabs(t.pass.reader.at - t.pass.saved) >= g.unit / 4) g.list_dirty = true;
        }
        if (t.state == DOWN && streams(t) && !t.installed && !t.verify && t.check_pct < 0) package_first(t, now);
        if (t.state == SEED && tor_seed_over(t.sent - t.sent_before, t.size, goal_of(t))) done(t, "ratio");
        if (t.state == DOWN && t.in_order && !t.queued && t.check_pct < 0 && t.peers > 0 && now - t.first_at > STARVED_MS && t.end < (int)t.map.size()) {
            t.doublings++;
            t.first_at = now;
            log_line("torrent %s: piece %d has nobody to give it, window now %d pieces", tag(t).c_str(), t.first, tor_window_pieces(t.piece_len, t.doublings));
            move_window(t);
        }
        /* The first question goes out before the DHT knows anybody, and libtorrent asks again only 15 minutes later:
         * a magnet without trackers got nothing for 47 s, and its details 4 s after it was asked for again (PC, 21 Dec) */
        if (t.state != SEED && !t.queued && t.peers == 0 && now >= t.ask_at) {
            t.h.force_dht_announce();
            t.ask_wait = std::min<long long>(t.ask_wait * 2, ASK_MOST_MS);
            t.ask_at = now + t.ask_wait;
        } else if (t.peers > 0) {
            t.ask_wait = ASK_FIRST_MS;
            t.ask_at = now + t.ask_wait;
        }
        if (now - t.saved_at > SAVE_MS && (t.down > 0 || t.up > 0)) {
            t.saved_at = now;
            g.list_dirty = true;
            log_line("torrent %s: %lld of %lld MB, %d KB/s down, %d KB/s up, %d peers (%d seeds), %lld KB waiting for the drive, window %d to %d of %d", tag(t).c_str(),
                     t.have >> 20, t.size >> 20, t.down >> 10, t.up >> 10, t.peers, t.seeds, g.queue >> 10, t.first, t.end, (int)t.map.size());
            t.h.save_resume_data(lt::torrent_handle::save_info_dict);
            if (t.state == DOWN) t.h.post_peer_info();
        }
        if (t.watched && now - t.watched < WATCH_MS && !t.verify) {
            t.h.post_file_progress({});
            t.h.post_trackers();
        }
    }
    g.held.erase(std::remove_if(g.held.begin(), g.held.end(), [&](held_t const &b) { return now - b.used > READ_IDLE_MS; }), g.held.end());
    g.down = down;
    g.up = up;
    long long limit = tor_down_share(settings_limit(), g.http_speed ? g.http_speed() : 0);
    sp s;
    if (g.set_changed) s = settings();
    if (limit != g.down_limit) s.set_int(sp::download_rate_limit, (int)std::min<long long>(limit, 0x7fffffff));
    if (g.set_changed || limit != g.down_limit) g.ses->apply_settings(s);
    g.down_limit = limit;
    g.set_changed = false;
    g.ses->post_torrent_updates(lt::torrent_handle::query_pieces);
    g.ses->post_session_stats();
}

/* Moves every torrent towards where it belongs. Returns whether one still needs the engine. */
bool settle(long long now)
{
    bool needed = false;
    for (auto &p : g.list) {
        tor_t &t = *p;
        bool want = belongs(t);
        if (want && !in_engine(t) && (!t.no_drive || now - t.tried_at > DRIVE_MS)) {
            t.tried_at = now;
            if (!g.ses && g.error.empty()) open_engine();
            if (g.ses) enter(t);
        } else if (!want && t.h.is_valid() && t.leaving == STAYS) {
            leave(t);
        } else if (t.leaving == SAVING && (t.erase || now - t.leave_at > LEAVE_MS)) {
            remove_now(t);
        }
        if (!in_engine(t)) t.restart = false;
        needed |= want || in_engine(t);
    }
    return needed;
}

/* Deletes the files of a torrent taken off the list, and the folders they leave empty. Without the lock. */
void delete_files(tor_t const &t)
{
    int n = 0;
    struct stat st;
    std::set<std::string> dirs;
    for (size_t i = 0; i < t.files.size(); i++) {
        if (t.files[i].pad || passes(t, i) || t.files[i].gone) continue; /* a file with the name of a package that passes is not ours */
        std::string p = full_path(t, i);
        for (std::string d = p.substr(0, p.rfind('/')); d.size() > t.dir.size() && inside(d, t.dir); d = d.substr(0, d.rfind('/'))) dirs.insert(d);
        if (lstat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && unlink(p.c_str()) == 0) n++;
    }
    for (auto d = dirs.rbegin(); d != dirs.rend(); ++d) rmdir(d->c_str()); /* deepest first; one with other files stays */
    fs_tell_changed(root_path(t).c_str(), NULL);
    log_line("torrent %s: %d file(s) deleted", tag(t).c_str(), n);
}

void *torrent_main(void *)
{
    guard l(g.lock);
    long long last_tick = 0;
    while (!g.stop) {
        lt::session *ses = g.ses.get();
        if (ses) {
            l.unlock();
            ses->wait_for_alert(lt::milliseconds(200));
            l.lock();
        } else {
            g.wake.wait_for(l, std::chrono::milliseconds(500));
        }
        try {
            long long now = now_ms();
            if (g.ses) {
                std::vector<lt::alert *> al;
                g.ses->pop_alerts(&al);
                for (auto *a : al) on_alert(a);
                if (g.woke) {
                    log_line("torrent: the console woke, opening the sockets again");
                    g.ses->reopen_network_sockets();
                }
                if (now - last_tick >= 1000) {
                    last_tick = now;
                    tick(now);
                }
            }
            g.woke = false;
            if (settle(now)) g.idle_at = now;
            std::vector<std::unique_ptr<tor_t>> gone;
            for (size_t i = 0; i < g.list.size();) {
                tor_t &t = *g.list[i];
                if (t.erase && !in_engine(t) && !t.fetching) {
                    if (!t.hash.empty()) unlink(resume_path(t).c_str());
                    if (!t.dir.empty() && !t.hash.empty()) unlink(parts_path(t).c_str());
                    gone.push_back(std::move(g.list[i]));
                    g.list.erase(g.list.begin() + (long)i);
                    g.list_dirty = true;
                } else {
                    i++;
                }
            }
            if (g.list_dirty) save_list();
            std::unique_ptr<lt::session> idle;
            if (g.ses && now - g.idle_at > CLOSE_MS) idle = std::move(g.ses);
            if (idle || !gone.empty()) {
                l.unlock();
                for (auto &t : gone)
                    if (t->erase_files) delete_files(*t);
                close_engine(std::move(idle));
                l.lock();
            }
        } catch (std::exception const &e) {
            log_line("torrent: error: %s", e.what());
        }
    }
    /* The way out: every torrent saves where it is */
    try {
        settle(now_ms());
        for (long long t0 = now_ms(); g.ses && now_ms() - t0 < 5000;) {
            bool any = false;
            for (auto &t : g.list) any |= in_engine(*t);
            if (!any) break;
            l.unlock();
            g.ses->wait_for_alert(lt::milliseconds(100));
            l.lock();
            std::vector<lt::alert *> al;
            g.ses->pop_alerts(&al);
            for (auto *a : al) on_alert(a);
            settle(now_ms());
        }
        save_list();
        std::unique_ptr<lt::session> ses = std::move(g.ses);
        l.unlock();
        close_engine(std::move(ses));
    } catch (std::exception const &e) {
        log_line("torrent: error while closing: %s", e.what());
    }
    return NULL;
}

/* ---------------------------------------------------------------- adding */

/* Puts a torrent in the list, waiting for its details or for the choice of files */
int add(lt::add_torrent_params p, std::string const &dir, tor_t *into, std::string &err)
{
    std::string hash = hex_of(p.info_hashes);
    if (tor_t *old = find_hash(hash)) {
        if (old->state == CHOOSING || old->state == GETTING) return old->id;
        err = "this torrent is already in the list";
        return 0;
    }
    std::unique_ptr<tor_t> fresh;
    if (!into) {
        if (g.list.size() >= LIST_MAX) {
            err = "the list of torrents is full";
            return 0;
        }
        fresh = std::make_unique<tor_t>();
        into = fresh.get();
        into->id = g.next_id++;
        into->added = (long long)time(nullptr);
    }
    tor_t &t = *into;
    t.dir = dir;
    t.name = p.name;
    if (p.ti && !take_info(t, *p.ti, err)) return 0;
    t.hash = hash;
    std::vector<char> buf = lt::write_resume_data_buf(p);
    if (!write_file(resume_path(t), buf.data(), buf.size())) {
        t.hash.clear();
        err = "the torrent could not be saved";
        return 0;
    }
    t.state = p.ti ? CHOOSING : GETTING;
    log_line("torrent %s: added, %s", tag(t).c_str(), p.ti ? "waiting for the choice of files" : "asking for its details");
    int id = t.id;
    if (fresh) g.list.push_back(std::move(fresh));
    g.list_dirty = true;
    g.wake.notify_all();
    return id;
}

bool folder(const char *dir, std::string &out, char *err, size_t errn)
{
    char real[FS_PATH_MAX];
    struct stat st;
    if (!dir || !fs_resolve(dir, real, sizeof(real)) || stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) {
        set_err(err, errn, "the folder is outside the allowed drives");
        return false;
    }
    out = real;
    return true;
}

bool ready(char *err, size_t errn)
{
    if (g.running && g.accepted) return true;
    set_err(err, errn, g.running ? "the notice about torrents was not accepted" : "torrents are not running");
    return false;
}

int add_data(const char *data, size_t len, std::string const &dir, tor_t *into, std::string &err)
{
    lt::error_code ec;
    if (len > TOR_FILE_MAX) {
        err = "the .torrent file is too big";
        return 0;
    }
    lt::add_torrent_params p = lt::load_torrent_buffer(lt::span<char const>(data, (long)len), ec, limits());
    if (ec || !p.ti) {
        log_line("torrent: not a usable .torrent file (%s)", ec.message().c_str());
        err = "this is not a .torrent file";
        return 0;
    }
    return add(std::move(p), dir, into, err);
}

struct fetch_t {
    int id;
    std::string url, dir;
};

void *fetch_main(void *arg)
{
    std::unique_ptr<fetch_t> f((fetch_t *)arg);
    auto info = std::make_unique<http_info_t>();
    std::vector<char> data;
    std::string err;
    http_conn_t *c = http_get(f->url.c_str(), -1, -1, 0, NULL, NULL, info.get(), NULL, 0);
    if (!c) {
        err = info->error[0] ? info->error : "the site did not answer";
    } else {
        std::vector<char> buf(65536);
        int n = 0;
        while (data.size() <= TOR_FILE_MAX && (n = http_read(c, buf.data(), buf.size())) > 0) data.insert(data.end(), buf.data(), buf.data() + n);
        if (n < 0) err = "the connection was lost";
        http_close(c);
    }
    try {
        guard l(g.lock);
        tor_t *t = nullptr;
        for (auto &p : g.list)
            if (p->id == f->id) t = p.get();
        if (!t) return NULL;
        t->fetching = false;
        if (t->erase) return NULL;
        if (err.empty() && !add_data(data.data(), data.size(), f->dir, t, err) && err.empty()) err = "this is not a .torrent file";
        if (err.empty() && t->hash.empty()) err = "this torrent is already in the list";
        if (!err.empty()) {
            t->state = FAILED;
            t->error = err;
            log_line("torrent %d: its .torrent was not fetched: %s", t->id, err.c_str());
        }
    } catch (std::exception const &e) {
        log_line("torrent: error: %s", e.what());
    }
    return NULL;
}

/* The wanted files as a list of yes and no. Returns false when nothing is wanted. */
bool choice(tor_t const &t, const int *files, int n, std::vector<bool> &want)
{
    want.assign(t.files.size(), false);
    bool any = false;
    for (int i = 0; i < n; i++)
        if (files[i] >= 0 && (size_t)files[i] < want.size() && !t.files[(size_t)files[i]].pad) want[(size_t)files[i]] = any = true;
    return any;
}

/* Is there room for the wanted files that are not there yet, and for more bytes beside them? */
bool fits(tor_t const &t, std::string const &dir, std::vector<bool> const &want, long long more, char *err, size_t errn)
{
    long long need = more, room = fs_free_bytes(dir.c_str());
    struct stat st;
    bool fat32 = fs_is_fat32(dir.c_str()) != 0;
    for (size_t i = 0; i < want.size(); i++) {
        if (!want[i]) continue;
        if (fat32 && t.files[i].size > FAT32_MAX) {
            set_err(err, errn, "the drive is FAT32 and takes files of up to 4 GB");
            return false;
        }
        long long there = stat((dir + "/" + rel_path(t, i)).c_str(), &st) == 0 ? (long long)st.st_blocks * 512 : 0;
        need += std::max<long long>(0, t.files[i].size - there);
    }
    if (room >= 0 && need + SPARE_BYTES > room) {
        char text[96];
        snprintf(text, sizeof(text), "not enough space: needs %.2f GB, %.2f GB free", (double)(need + SPARE_BYTES) / 1073741824.0, (double)room / 1073741824.0);
        set_err(err, errn, text);
        return false;
    }
    return true;
}

template <class F> int guarded(char *err, size_t errn, F fn)
{
    try {
        guard l(g.lock);
        return fn();
    } catch (std::exception const &e) {
        log_line("torrent: error: %s", e.what());
        set_err(err, errn, e.what());
        return 0;
    }
}

void ext_of(std::string const &path, char *out, size_t n)
{
    size_t dot = path.rfind('.'), slash = path.rfind('/');
    snprintf(out, n, "%s", dot == std::string::npos || (slash != std::string::npos && dot < slash) ? "" : path.c_str() + dot + 1);
}

/* Can file i be installed from this folder while it arrives? The PS5 reads the end of a package before the middle, and a
 * drive without sparse files would fill all that is between with zeros. */
bool can_stream(tor_t const &t, int i, std::string const &dir, std::vector<bool> const &want, char *err, size_t errn)
{
    char ext[16] = "", type[32];
    if ((size_t)i < want.size() && want[(size_t)i]) ext_of(t.files[(size_t)i].path, ext, sizeof(ext));
    if (strcasecmp(ext, "pkg") != 0 || t.files[(size_t)i].size <= 0) {
        set_err(err, errn, "this file cannot be installed while it downloads");
        return false;
    }
    if (fs_writes_in_order(dir.c_str(), type, sizeof(type))) {
        set_err(err, errn, "this drive cannot install while it downloads");
        return false;
    }
    return true;
}

/* The torrent whose package `file` is installed while it arrives, or NULL */
tor_t *streamed(const char *hash, int file)
{
    tor_t *t = find_hash(hash);
    return t && file >= 0 && t->stream == file && (size_t)file < t->files.size() ? t : nullptr;
}

int read_file_at(std::string const &path, long long off, void *buf, size_t n)
{
    int fd = open(path.c_str(), O_RDONLY);
    ssize_t r = fd >= 0 ? pread(fd, buf, n, (off_t)off) : -1;
    if (r <= 0) log_line("torrent: a finished package cannot be read (%s)", r < 0 ? strerror(errno) : "it is shorter than it was");
    if (fd >= 0) close(fd);
    return r > 0 ? (int)r : -1;
}

void load_list()
{
    std::vector<char> buf, res;
    const char *item;
    if (!read_file(g.list_file, buf, 16 << 20)) return;
    buf.push_back(0);
    const char *j = buf.data();
    g.accepted = json_bool(j, "accepted", 0) != 0;
    g.awake = json_bool(j, "awake", 0) != 0;
    g.map_port = json_bool(j, "map_port", 1) != 0;
    g.up_limit = std::max<long long>(0, json_num(j, "up_limit", UP_LIMIT_FIRST));
    g.ratio = (int)std::max<long long>(TOR_GOAL_FOREVER, json_num(j, "ratio", 100));
    std::vector<char> want(TOR_FILES_MAX + 1), extras(TOR_FILES_MAX + 1), gone(TOR_FILES_MAX + 1);
    for (const char *p = json_get(j, "torrents"); p && (p = json_next(p, &item)) != NULL;) {
        char hash[80], text[FS_PATH_MAX];
        auto tp = std::make_unique<tor_t>();
        tor_t &t = *tp;
        if (!json_str(item, "hash", hash, sizeof(hash)) || !hash[0] || hash[strspn(hash, "0123456789abcdef")]) continue;
        t.hash = hash;
        t.id = (int)json_num(item, "id", 0);
        g.next_id = std::max(g.next_id, t.id + 1);
        long long s = json_num(item, "state", FAILED);
        t.state = s >= GETTING && s <= FAILED ? (state_t)s : FAILED;
        t.paused = json_bool(item, "paused", 0) != 0;
        t.verify = json_bool(item, "verify", 0) != 0;
        t.goal = (int)json_num(item, "goal", TOR_GOAL_DEFAULT);
        t.added = json_num(item, "added", 0);
        t.finished = json_num(item, "finished", 0);
        long long have = json_num(item, "have", 0);
        t.sent = json_num(item, "sent", 0);
        t.sent_before = json_num(item, "sent_before", 0);
        t.stream = (int)json_num(item, "stream", -1);
        t.handed = json_bool(item, "handed", 0) != 0;
        t.keep = json_bool(item, "keep", 1) != 0;
        t.installed = json_bool(item, "installed", 0) != 0;
        t.pass.reader.at = std::max<long long>(0, json_num(item, "read", 0));
        t.pass.asked = now_ms();
        if (json_str(item, "stream_error", text, sizeof(text))) t.stream_error = text;
        if (json_str(item, "name", text, sizeof(text))) t.name = text;
        if (json_str(item, "dir", text, sizeof(text))) t.dir = text;
        if (json_str(item, "root", text, sizeof(text))) t.root = text;
        if (json_str(item, "why", text, sizeof(text))) t.why = text;
        if (json_str(item, "error", text, sizeof(text))) t.error = text;
        json_str(item, "want", want.data(), want.size());
        extras[0] = 0;
        gone[0] = 0;
        json_str(item, "extras", extras.data(), extras.size());
        json_str(item, "gone", gone.data(), gone.size());
        lt::error_code ec;
        std::string err;
        if (read_file(resume_path(t), res, TOR_FILE_MAX * 4)) {
            lt::add_torrent_params a = lt::read_resume_data(res, ec, limits());
            size_t ne = strlen(extras.data()), ng = strlen(gone.data()), idx = 0;
            for (const char *w = want.data(); *w; w++, idx++) {
                file_t f;
                f.want = *w == '1';
                if (idx < ne && extras[idx] >= '0' && extras[idx] <= '2') f.extra = (unsigned char)(extras[idx] - '0');
                if (idx < ng) f.gone = gone[idx] == '1';
                t.files.push_back(f);
            }
            if (!ec && a.ti && take_info(t, *a.ti, err)) {
                make_map(t);
                t.have = std::min(have, t.size);
            }
        }
        if ((size_t)std::max(t.stream, 0) >= t.files.size()) t.stream = -1;
        t.keep |= t.stream < 0;
        /* The console was turned off in the middle: what was there of its package is no use, and takes room */
        if (!t.keep) unlink(parts_path(t).c_str());
        g.list.push_back(std::move(tp));
    }
}

/* Every wanted file the PS5 can install, and the first that can be extracted */
void useful(tor_t const &t, std::vector<std::string> &pkgs, std::string &arc)
{
    char ext[16];
    for (size_t i = 0; i < t.files.size(); i++) {
        if (!t.files[i].want || passes(t, i) || t.files[i].gone) continue;
        ext_of(t.files[i].path, ext, sizeof(ext));
        if (!strcasecmp(ext, "pkg") && t.files[i].extra != TOR_EXTRA_QUEUED) pkgs.push_back(full_path(t, i));
        std::string const &p = t.files[i].path;
        bool later = p.size() > 11 && strstr(p.c_str(), ".part") && !strstr(p.c_str(), ".part1.") && !strstr(p.c_str(), ".part01.") && !strstr(p.c_str(), ".part001.");
        if (arc.empty() && !later && (!strcasecmp(ext, "rar") || !strcasecmp(ext, "zip") || !strcasecmp(ext, "7z") || !strcmp(ext, "001"))) arc = full_path(t, i);
    }
}

} // namespace

/* ---------------------------------------------------------------- torrent.h */

int tor_init(const char *state_dir, long long (*http_speed)(void))
{
    try {
        guard l(g.lock);
        g.dir = std::string(state_dir) + "/torrents";
        g.list_file = std::string(state_dir) + "/torrents.json";
        g.session_file = g.dir + "/session";
        g.http_speed = http_speed;
        g.list.clear();
        g.stop = false;
        g.next_id = 1;
        const char *small = getenv("PS5DM_TOR_LOCAL") ? getenv("PS5DM_TOR_UNIT") : nullptr; /* the host tests, in MB */
        g.unit = small ? atoll(small) << 20 : TOR_HOLD_UNIT;
        g.error.clear();
        mkdir(g.dir.c_str(), 0755);
        /* libtorrent checks HTTPS trackers with OpenSSL's default store, which the PS5 does not have */
        std::string roots = std::string(state_dir) + "/roots.pem";
        if (write_file(roots, CERTS_PEM, CERTS_PEM_LEN)) setenv("SSL_CERT_FILE", roots.c_str(), 1);
        load_list();
        g.running = thread_start(&g.thread, torrent_main, NULL, "torrent") != 0;
        log_line("torrent: %zu in the list, upload limit %lld bytes/s, seeding up to %d%%%s", g.list.size(), g.up_limit, g.ratio,
                 g.accepted ? "" : ", notice not accepted yet");
        return g.running;
    } catch (std::exception const &e) {
        log_line("torrent: did not start: %s", e.what());
        return 0;
    }
}

void tor_stop(void)
{
    {
        guard l(g.lock);
        if (!g.running) return;
        g.running = false;
        g.stop = true;
        g.wake.notify_all();
        g.left.notify_all();
        g.arrived.notify_all();
    }
    pthread_join(g.thread, NULL);
}

int tor_add_data(const void *data, size_t len, const char *dir, char *err, size_t errn)
{
    return guarded(err, errn, [&] {
        std::string to, why;
        if (!ready(err, errn) || !folder(dir, to, err, errn)) return 0;
        int id = add_data((const char *)data, len, to, nullptr, why);
        if (!id) set_err(err, errn, why);
        return id;
    });
}

int tor_add_path(const char *path, const char *dir, char *err, size_t errn)
{
    try {
        char real[FS_PATH_MAX];
        std::vector<char> data;
        if (!fs_resolve(path, real, sizeof(real)) || !read_file(real, data, TOR_FILE_MAX)) {
            set_err(err, errn, "the .torrent file could not be read");
            return 0;
        }
        return tor_add_data(data.data(), data.size(), dir, err, errn);
    } catch (std::exception const &e) {
        set_err(err, errn, e.what());
        return 0;
    }
}

int tor_add_link(const char *link, const char *dir, char *err, size_t errn)
{
    return guarded(err, errn, [&] {
        std::string to, why;
        if (!ready(err, errn) || !folder(dir, to, err, errn)) return 0;
        while (*link == ' ' || *link == '\n' || *link == '\r' || *link == '\t') link++;
        if (!strncasecmp(link, "magnet:", 7)) {
            lt::error_code ec;
            lt::add_torrent_params p = lt::parse_magnet_uri(link, ec);
            if (ec) {
                set_err(err, errn, "this is not a valid magnet link");
                return 0;
            }
            int id = add(std::move(p), to, nullptr, why);
            if (!id) set_err(err, errn, why);
            return id;
        }
        if (strncasecmp(link, "http://", 7) && strncasecmp(link, "https://", 8)) {
            set_err(err, errn, "this is not a magnet link or a link to a .torrent");
            return 0;
        }
        auto t = std::make_unique<tor_t>();
        t->id = g.next_id++;
        t->added = (long long)time(nullptr);
        t->dir = to;
        t->fetching = true;
        auto f = std::make_unique<fetch_t>(fetch_t{t->id, link, to});
        pthread_t th;
        if (!thread_start(&th, fetch_main, f.get(), "torrent file")) {
            set_err(err, errn, "the console has no thread left");
            return 0;
        }
        (void)f.release();
        pthread_detach(th);
        int id = t->id;
        g.list.push_back(std::move(t));
        return id;
    });
}

int tor_start(int id, const int *files, int n, const char *dir, int stream, int keep, char *err, size_t errn)
{
    return guarded(err, errn, [&] {
        std::string to;
        std::vector<bool> want;
        struct stat st;
        tor_t *t = find(id);
        if (!t || t->state != CHOOSING) {
            set_err(err, errn, "this torrent is not waiting for a choice");
            return 0;
        }
        if (!folder(dir && dir[0] ? dir : t->dir.c_str(), to, err, errn)) return 0;
        if (!choice(*t, files, n, want)) {
            set_err(err, errn, "choose at least one file");
            return 0;
        }
        if (stream >= 0 && !can_stream(*t, stream, to, want, err, errn)) return 0;
        /* The PS5 installs to its own storage: packages on it need room twice. One that is not kept needs room for what
         * is on its way, and for the installed game (plus any extra packages chosen). */
        bool pass = stream >= 0 && !keep;
        std::vector<bool> stay = want;
        long long size = stream >= 0 ? t->files[(size_t)stream].size : 0, pkgs_size = 0;
        if (stream >= 0) {
            char ext[16];
            for (size_t i = 0; i < want.size(); i++) {
                if (!want[i] || t->files[i].size <= 0) continue;
                ext_of(t->files[i].path, ext, sizeof(ext));
                if (!strcasecmp(ext, "pkg")) pkgs_size += t->files[i].size;
            }
        }
        long long more = inside(to, "/data") ? pkgs_size : 0;
        if (pass) {
            stay[(size_t)stream] = false;
            more += tor_hold_room(size, g.unit);
        }
        if (!fits(*t, to, stay, more, err, errn)) return 0;
        for (size_t i = 0; i < want.size(); i++) {
            t->files[i].want = want[i];
            t->files[i].extra = TOR_EXTRA_NONE;
            t->files[i].gone = false;
        }
        t->dir = to;
        t->stream = stream >= 0 ? stream : -1;
        t->handed = t->installed = false;
        t->front_piece = -1;
        t->front_at = 0;
        t->front_tries = 0;
        t->keep = !pass;
        t->pass = pass_t();
        t->stream_error.clear();
        t->verify = lstat(root_path(*t).c_str(), &st) == 0;
        if (pass && t->verify) {
            /* Nothing that is there is read, changed or deleted by this kind of torrent: it goes beside it */
            char free_path[FS_PATH_MAX * 2];
            fs_free_name(to.c_str(), t->root.c_str(), free_path, sizeof(free_path));
            t->root = strrchr(free_path, '/') + 1;
            t->verify = false;
        }
        t->state = DOWN;
        t->have = 0;
        make_map(*t);
        g.list_dirty = true;
        g.wake.notify_all();
        log_line("torrent %s: started, %lld bytes%s%s", tag(*t).c_str(), t->size, stream >= 0 ? ", its package is installed while it arrives" : "",
                 pass ? " and is not kept" : "");
        return 1;
    });
}

int tor_set_files(int id, const int *files, int n, char *err, size_t errn)
{
    return guarded(err, errn, [&] {
        std::vector<bool> want;
        tor_t *t = find(id);
        if (!t || t->files.empty() || t->state == CHOOSING || t->verify || !t->keep) {
            set_err(err, errn, "the files of this torrent cannot be changed now");
            return 0;
        }
        if (!choice(*t, files, n, want)) {
            set_err(err, errn, "choose at least one file");
            return 0;
        }
        if (!fits(*t, t->dir, want, 0, err, errn)) return 0;
        bool more = false;
        for (size_t i = 0; i < want.size(); i++) {
            more |= want[i] && !t->files[i].want;
            t->files[i].want = want[i];
        }
        if (t->stream >= 0 && !want[(size_t)t->stream]) t->stream = -1;
        if (more && (t->state == SEED || t->state == DONE)) {
            t->state = DOWN;
            t->finished = 0;
        }
        t->restart = true;
        if (!in_engine(*t)) make_map(*t);
        g.list_dirty = true;
        g.wake.notify_all();
        return 1;
    });
}

int tor_pause(int id)
{
    return guarded(NULL, 0, [&] {
        tor_t *t = find(id);
        if (!t || t->paused || (t->state != GETTING && t->state != DOWN && t->state != SEED)) return 0;
        t->paused = true;
        g.list_dirty = true;
        return 1;
    });
}

int tor_resume(int id)
{
    return guarded(NULL, 0, [&] {
        tor_t *t = find(id);
        if (!t || (!t->paused && t->state != FAILED) || t->hash.empty()) return 0;
        t->paused = false;
        if (t->state == FAILED) t->state = t->files.empty() ? GETTING : DOWN;
        t->error.clear();
        g.list_dirty = true;
        g.wake.notify_all();
        return 1;
    });
}

int tor_check(int id)
{
    return guarded(NULL, 0, [&] {
        tor_t *t = find(id);
        if (!t || t->files.empty() || t->state == CHOOSING || t->verify || !t->keep) return 0;
        t->state = DOWN;
        t->paused = false;
        t->recheck = t->restart = true;
        t->have = 0;
        t->error.clear();
        g.list_dirty = true;
        g.wake.notify_all();
        return 1;
    });
}

int tor_seed(int id, int on, int goal)
{
    return guarded(NULL, 0, [&] {
        tor_t *t = find(id);
        if (!t || !t->keep || (t->state != SEED && t->state != DONE && t->state != DOWN)) return 0;
        if (on) {
            if (goal >= TOR_GOAL_DEFAULT) t->goal = goal;
            if (t->state == DONE) {
                t->state = SEED;
                t->why.clear();
                t->sent_before = t->sent; /* the ratio counts from here again */
                if (goal_of(*t) == 0) t->goal = TOR_GOAL_FOREVER;
            }
            t->paused = false;
        } else if (t->state == SEED) {
            t->paused = false;
            done(*t, "user");
        } else {
            t->goal = 0;
        }
        g.list_dirty = true;
        g.wake.notify_all();
        return 1;
    });
}

int tor_remove(int id, int files)
{
    return guarded(NULL, 0, [&] {
        tor_t *t = find(id);
        if (!t) return 0;
        t->erase = true;
        t->erase_files = files && t->state != GETTING && t->state != CHOOSING && !t->verify;
        log_line("torrent %s: taken off the list%s", tag(*t).c_str(), t->erase_files ? " with its files" : "");
        g.list_dirty = true;
        g.wake.notify_all();
        return 1;
    });
}

int tor_settings(const char *json)
{
    return guarded(NULL, 0, [&] {
        g.accepted = json_bool(json, "accepted", g.accepted) != 0;
        g.awake = json_bool(json, "awake", g.awake) != 0;
        g.map_port = json_bool(json, "map_port", g.map_port) != 0;
        g.up_limit = std::max<long long>(0, json_num(json, "up_limit", g.up_limit));
        long long r = json_num(json, "ratio", g.ratio);
        g.ratio = (int)std::min<long long>(100000, std::max<long long>(TOR_GOAL_FOREVER, r));
        g.set_changed = true;
        g.list_dirty = true;
        g.wake.notify_all();
        log_line("torrent: settings: upload %lld bytes/s, seeding up to %d%%, awake %d, router %d", g.up_limit, g.ratio, g.awake, g.map_port);
        return 1;
    });
}

void tor_state_json(jb_t *b)
{
    guard l(g.lock);
    jb_printf(b, "\"torrents\":[");
    bool first = true;
    long long now = now_ms();
    for (auto &p : g.list) {
        tor_t const &t = *p;
        if (t.erase) continue;
        std::vector<std::string> pkgs;
        std::string arc;
        bool have_files = (t.state == SEED || t.state == DONE) && t.why != "deleted" && t.why != "missing";
        if (have_files) useful(t, pkgs, arc);
        int nfiles = 0;
        bool stays = false;
        for (size_t i = 0; i < t.files.size(); i++) {
            nfiles += !t.files[i].pad;
            stays |= t.files[i].want && !passes(t, i) && !t.files[i].gone;
        }
        const char *sub = t.no_drive && belongs(t) ? "no_drive" : t.verify || t.check_pct >= 0 ? "checking" : t.paused ? "paused"
                          : t.queued ? "queued" : t.state == DOWN && t.peers == 0 && now - t.last_data > 20000 ? "no_peers" : "";
        jb_printf(b, "%s{\"id\":%d,\"state\":\"%s\",\"sub\":\"%s\",\"check\":%d,\"size\":%lld,\"done\":%lld,\"down\":%d,\"up\":%d,\"sent\":%lld,\"ratio\":%.3f,"
                  "\"goal\":%d,\"peers\":%d,\"seeds\":%d,\"added\":%lld,\"finished\":%lld,\"files\":%d,\"single\":%s,\"keep\":%s,\"name\":",
                  first ? "" : ",", t.id, k_state[t.state], sub, t.check_pct, t.size, t.have, t.down, t.up, t.sent,
                  t.size > 0 ? (double)(t.sent - t.sent_before) / (double)t.size : 0.0, t.goal, t.peers, t.seeds, t.added, t.finished, nfiles,
                  t.single ? "true" : "false", t.keep ? "true" : "false");
        first = false;
        jb_str(b, t.name.c_str());
        jb_printf(b, ",\"dir\":");
        jb_str(b, t.dir.c_str());
        jb_printf(b, ",\"path\":");
        jb_str(b, t.root.empty() || !(stays || t.keep) ? "" : root_path(t).c_str());
        jb_printf(b, ",\"why\":");
        jb_str(b, t.why.c_str());
        jb_printf(b, ",\"error\":");
        jb_str(b, t.error.c_str());
        jb_printf(b, ",\"pkg\":");
        jb_str(b, pkgs.empty() ? "" : pkgs[0].c_str());
        jb_printf(b, ",\"pkgs\":[");
        for (size_t i = 0; i < pkgs.size(); i++) {
            if (i) jb_printf(b, ",");
            jb_str(b, pkgs[i].c_str());
        }
        jb_printf(b, "],\"arc\":");
        jb_str(b, arc.c_str());
        jb_printf(b, "}");
    }
    const char *port = !g.ses ? "" : g.incoming ? "open" : g.mapped ? "mapped" : now - g.ses_at > PORT_WAIT_MS ? "closed" : "";
    jb_printf(b, "],\"torrent\":{\"running\":%s,\"accepted\":%s,\"down\":%lld,\"up\":%lld,\"port\":%d,\"open\":\"%s\",\"dht\":%d,\"up_limit\":%lld,\"ratio\":%d,"
              "\"awake\":%s,\"map_port\":%s,\"error\":", g.running ? "true" : "false", g.accepted ? "true" : "false", g.ses ? g.down : 0, g.ses ? g.up : 0,
              g.ses ? g.port : 0, port, g.ses ? g.dht : 0, g.up_limit, g.ratio, g.awake ? "true" : "false", g.map_port ? "true" : "false");
    jb_str(b, g.error.c_str());
    jb_printf(b, "}");
}

int tor_detail_json(int id, jb_t *b)
{
    guard l(g.lock);
    tor_t *t = find(id);
    if (!t) return 0;
    t->watched = now_ms();
    jb_printf(b, "{\"id\":%d,\"state\":\"%s\",\"hash\":\"%s\",\"piece\":%d,\"hold\":%lld,\"name\":", t->id, k_state[t->state], t->hash.c_str(), t->piece_len,
              tor_hold_room(LLONG_MAX, g.unit));
    jb_str(b, t->name.c_str());
    jb_printf(b, ",\"dir\":");
    jb_str(b, t->dir.c_str());
    jb_printf(b, ",\"error\":");
    jb_str(b, t->error.c_str());
    jb_printf(b, ",\"files\":[");
    bool first = true, whole = t->state == SEED || t->state == DONE;
    for (size_t i = 0; i < t->files.size(); i++) {
        file_t const &f = t->files[i];
        if (f.pad) continue;
        jb_printf(b, "%s{\"i\":%zu,\"size\":%lld,\"done\":%lld,\"want\":%s,\"path\":", first ? "" : ",", i, f.size,
                  whole && f.want ? f.size : passes(*t, i) ? passed(*t) : f.done, f.want ? "true" : "false");
        jb_str(b, f.path.c_str());
        jb_printf(b, "}");
        first = false;
    }
    jb_printf(b, "],\"trackers\":[");
    for (size_t i = 0; i < t->trackers.size(); i++) {
        jb_printf(b, "%s{\"ok\":%s,\"host\":", i ? "," : "", t->trackers[i].ok ? "true" : "false");
        jb_str(b, t->trackers[i].host.c_str());
        jb_printf(b, ",\"answer\":");
        jb_str(b, t->trackers[i].answer.c_str());
        jb_printf(b, "}");
    }
    jb_printf(b, "]}");
    return 1;
}

int tor_is_active(void)
{
    guard l(g.lock);
    long long now = now_ms();
    for (auto &t : g.list)
        if (t->state == DOWN && in_engine(*t) && now - t->last_data < IDLE_MS) return 1;
    return 0;
}

int tor_wants_awake(void)
{
    if (tor_is_active()) return 1;
    guard l(g.lock);
    if (g.awake)
        for (auto &t : g.list)
            if (t->state == SEED && in_engine(*t)) return 1;
    return 0;
}

int tor_busy_path(const char *path)
{
    guard l(g.lock);
    for (auto &t : g.list)
        if (t->state == DOWN && (in_engine(*t) || !t->paused) && !t->erase && overlaps(*t, path)) return 1;
    return 0;
}

int tor_unfinished_path(const char *path)
{
    guard l(g.lock);
    for (auto &t : g.list)
        if ((t->state == DOWN || t->state == FAILED) && !t->erase && t->have < t->size && !t->root.empty() && inside(path, root_path(*t))) return 1;
    return 0;
}

int tor_let_go(const char *path)
{
    guard l(g.lock);
    int token = 0;
    if (!g.running) return 0;
    for (auto &t : g.list) {
        if (t->state != SEED || t->erase || !overlaps(*t, path)) continue;
        if (t->held) return -1; /* another operation has it */
        if (!token) token = g.next_token++;
        t->held = token;
    }
    if (!token) return 0;
    bool out = g.left.wait_for(l, std::chrono::milliseconds(LET_GO_MS), [&] {
        for (auto &t : g.list)
            if (t->held == token && in_engine(*t)) return g.stop;
        return true;
    });
    if (out) return token;
    for (auto &t : g.list)
        if (t->held == token) t->held = 0;
    log_line("torrent: files were not let go in time");
    return -1;
}

void tor_let_go_end(int token)
{
    if (token <= 0) return;
    guard l(g.lock);
    for (auto &t : g.list)
        if (t->held == token) t->held = 0;
    g.wake.notify_all();
}

void tor_path_changed(const char *from, const char *to)
{
    guard l(g.lock);
    std::string f = from;
    for (auto &p : g.list) {
        tor_t &t = *p;
        if (t.erase || t.dir.empty() || (t.state == GETTING || t.state == CHOOSING ? !inside(t.dir, f) : !overlaps(t, f))) continue;
        g.list_dirty = true;
        std::string r = t.root.empty() ? "" : root_path(t);
        if (to && inside(t.dir, f)) {
            t.dir = to + t.dir.substr(f.size());
        } else if (to && r == f) {
            std::string dest = to;
            t.dir = dest.substr(0, dest.rfind('/'));
            t.root = dest.substr(dest.rfind('/') + 1);
        } else if (t.state == SEED) {
            done(t, to ? "moved" : "deleted");
        } else if (t.state == DONE && !to && inside(r, f) && t.keep) {
            t.why = "deleted";
        }
    }
}

void tor_woke(void)
{
    guard l(g.lock);
    g.woke = true;
    g.wake.notify_all();
}

int tor_stream_at(int i, tor_stream_t *out)
{
    guard l(g.lock);
    for (auto &p : g.list) {
        tor_t const &t = *p;
        if (t.erase || t.stream < 0 || i-- > 0) continue;
        bool whole = t.keep && (t.state == SEED || t.state == DONE);
        memset(out, 0, sizeof(*out));
        out->id = t.id;
        out->file = t.stream;
        out->size = t.files[(size_t)t.stream].size;
        out->going = whole || (t.state == DOWN && !t.paused && !t.verify && t.check_pct < 0);
        out->handed = t.handed;
        out->keep = t.keep;
        out->over = !t.keep && (t.installed || (t.state == FAILED && !t.handed));
        snprintf(out->hash, sizeof(out->hash), "%s", t.hash.c_str());
        snprintf(out->path, sizeof(out->path), "%s", full_path(t, (size_t)t.stream).c_str());
        snprintf(out->error, sizeof(out->error), "%s", t.stream_error.c_str());
        out->ready = whole ? out->size : 0;
        if (!whole && !t.map.empty()) {
            int first, last;
            long long at = 0;
            for (int k = 0; k < t.stream; k++) at += t.files[(size_t)k].size;
            span_of(t, t.stream, 0, out->size, &first, &last);
            int missing = tor_first_missing(t.map.data(), last + 1, first);
            out->ready = missing > last ? out->size : std::max<long long>(0, (long long)missing * t.piece_len - at);
        }
        return 1;
    }
    return 0;
}

void tor_stream_handed(const char *hash, const char *error)
{
    guard l(g.lock);
    tor_t *t = find_hash(hash);
    if (!t || t->stream < 0) return;
    t->handed = !error[0];
    t->front_piece = -1;
    t->front_at = 0;
    t->front_tries = 0;
    g.list_dirty = true;
    log_line("torrent %s: %s%s", tag(*t).c_str(), error[0] ? "its package is not installed while it arrives: " : "the PS5 has its package to install while it arrives", error);
    /* Without the installation there is nothing to download a package for that is not kept */
    if (t->keep) t->stream_error = error;
    else if (error[0]) not_installed(*t, error);
}

void tor_stream_ended(const char *hash, int how)
{
    guard l(g.lock);
    tor_t *t = find_hash(hash);
    if (!t || t->keep || !t->handed || t->installed || t->state != DOWN) return;
    long long quiet = now_ms() - t->pass.asked;
    if (how == 0) not_installed(*t, "the PS5 did not install the package");
    else if (how > 0 && quiet > QUIET_MS) was_installed(*t);
    else if (how < 0 && quiet > LOST_MS && !t->paused) not_installed(*t, "the PS5 stopped asking for the package");
    g.wake.notify_all();
}

int tor_extra_next(const char *hash, int after_file, int all, tor_extra_t *out)
{
    guard l(g.lock);
    tor_t *t = find_hash(hash);
    if (!t || t->erase || t->stream < 0) return 0;
    if (!all && (!t->handed || !t->stream_error.empty() || (t->state != SEED && t->state != DONE) || t->why == "deleted" || t->why == "missing"))
        return 0;
    char ext[16];
    for (size_t i = (size_t)std::max(0, after_file + 1); i < t->files.size(); i++) {
        file_t const &f = t->files[i];
        if ((int)i == t->stream || !f.want || f.pad || f.size <= 0) continue;
        if (!all && (f.gone || f.extra == TOR_EXTRA_DONE)) continue;
        ext_of(f.path, ext, sizeof(ext));
        if (strcasecmp(ext, "pkg") != 0) continue;
        memset(out, 0, sizeof(*out));
        out->id = t->id;
        out->file = (int)i;
        out->keep = t->keep;
        out->queued = f.extra == TOR_EXTRA_QUEUED;
        out->state = f.extra;
        out->gone = f.gone;
        snprintf(out->hash, sizeof(out->hash), "%s", t->hash.c_str());
        snprintf(out->path, sizeof(out->path), "%s", full_path(*t, i).c_str());
        return 1;
    }
    return 0;
}

void tor_extra_state(const char *hash, int file, int state, int remove)
{
    std::string p, dir, t_tag, name;
    bool do_remove = false;
    {
        guard l(g.lock);
        tor_t *t = find_hash(hash);
        if (!t || file < 0 || (size_t)file >= t->files.size() || file == t->stream) return;
        t->files[(size_t)file].extra = (unsigned char)(state >= TOR_EXTRA_NONE && state <= TOR_EXTRA_DONE ? state : TOR_EXTRA_NONE);
        g.list_dirty = true;
        if (remove && !t->keep && !t->files[(size_t)file].gone) {
            do_remove = true;
            p = full_path(*t, (size_t)file);
            dir = t->dir;
            t_tag = tag(*t);
            name = t->files[(size_t)file].path;
        }
        g.wake.notify_all();
    }
    if (!do_remove) return;
    struct stat st;
    int existed = lstat(p.c_str(), &st) == 0;
    int gone = !existed || (S_ISREG(st.st_mode) && unlink(p.c_str()) == 0);
    if (gone && existed) {
        for (std::string d = p.substr(0, p.rfind('/')); d.size() > dir.size() && inside(d, dir); d = d.substr(0, d.rfind('/')))
            if (rmdir(d.c_str()) != 0) break;
        fs_tell_changed(p.c_str(), NULL);
        log_line("torrent %s: extra package installed and removed: %s", t_tag.c_str(), name.c_str());
    }
    if (gone) {
        guard l(g.lock);
        tor_t *t = find_hash(hash);
        if (t && (size_t)file < t->files.size()) {
            t->files[(size_t)file].gone = true;
            g.list_dirty = true;
            g.wake.notify_all();
        }
    }
}

int tor_read(const char *hash, int file, long long off, void *buf, size_t n, long long want, int (*gone)(void *), void *ctx)
{
    try {
        guard l(g.lock);
        long long since = now_ms(), asked_at = since;
        for (int tries = 0;;) {
            tor_t *t = g.running ? streamed(hash, file) : nullptr;
            if (!t || (t->state == DOWN && t->in_order) || off < 0 || off >= t->files[(size_t)file].size) return -1;
            if (!t->keep && (t->installed || (t->state == FAILED && !t->handed))) return -1;
            long long now = now_ms(), left = t->files[(size_t)file].size - off;
            if ((long long)n > left) n = (size_t)left;
            t->pass.asked = now;
            if (t->state == SEED || t->state == DONE) {
                std::string path = full_path(*t, (size_t)file);
                l.unlock();
                return read_file_at(path, off, buf, n);
            }
            int piece, last;
            span_of(*t, file, off, std::min({std::max<long long>(want, 1), left, READ_AHEAD}), &piece, &last);
            if (t->state == DOWN && t->h.is_valid() && t->leaving == STAYS && !t->verify && piece < (int)t->map.size()) {
                hurry(*t, piece, last);
                /* Far from where the installer is, nothing but this says that somebody still wants a piece */
                bool far = !t->keep && (off < t->pass.reader.at - g.unit / 2 || off > t->pass.reader.at + g.unit);
                for (int i = piece; i <= last && far; i++) t->pass.used[i] = now;
                if (t->map[(size_t)piece] == TOR_HAVE) {
                    held_t *b = held_piece(t->id, piece);
                    if (b && b->data) {
                        long long at = off;
                        for (int k = 0; k < file; k++) at += t->files[(size_t)k].size;
                        at %= t->piece_len;
                        if (at >= b->size) return -1;
                        n = std::min(n, (size_t)(b->size - at));
                        b->used = now;
                        if (!t->keep) was_given(*t, piece, off, (long long)n);
                        boost::shared_array<char> data = b->data;
                        l.unlock();
                        memcpy(buf, data.get() + at, n);
                        return (int)n;
                    }
                    if (!b || now - b->asked > READ_RETRY_MS) ask_piece(*t, piece, now);
                } else {
                    if (by_order(*t)) t->pass.waits[piece] = now;
                    if (tries < 3 && now - asked_at > URGENT_MS && !t->queued) {
                        tries++;
                        asked_at = now;
                        ask_others(*t, piece);
                    }
                }
            }
            if (gone && gone(ctx)) return -1;
            g.arrived.wait_for(l, std::chrono::milliseconds(READ_WAIT_MS));
        }
    } catch (std::exception const &e) {
        log_line("torrent: error: %s", e.what());
        return -1;
    }
}
