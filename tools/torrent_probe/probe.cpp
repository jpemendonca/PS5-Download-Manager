/* Torrent probe: answers, in one run on the PS5, what docs/TORRENTS_PLAN.md asks in step 2. It is not the payload and is
 * never merged. It serves its log on port 8131, downloads from itself to measure the drives, and then waits for a magnet. */
#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/session_stats.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>

extern "C" {
#include "log.h"
#include "util.h"
}
#include "certs_pem.h"

#include <arpa/inet.h>
#include <atomic>
#include <condition_variable>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef __PROSPERO__
#include <ps5/kernel.h>
#include <sys/param.h>
#include <sys/sysctl.h>
#endif

namespace lt = libtorrent;
namespace fs = std::filesystem;
using sp = lt::settings_pack;

#define PORT 8131
#define PIECE (4 << 20)
#define RUN_MS 150000 /* no measure takes longer than this */

static std::string g_home, g_int, g_usb, g_log;
static long long g_size = 3LL << 30;
static std::atomic<bool> g_stop{false}, g_skip{false};
static std::mutex g_lock;
static std::string g_magnet, g_magnet_dir;

/* ------------------------------------------------- threads: 1 MB of stack unless one asks for a size */

extern "C" int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
extern "C" int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a, void *(*fn)(void *), void *arg)
{
    if (a) return __real_pthread_create(t, a, fn, arg);
    pthread_attr_t mine;
    pthread_attr_init(&mine);
    pthread_attr_setstacksize(&mine, 1024 * 1024);
    int r = __real_pthread_create(t, &mine, fn, arg);
    pthread_attr_destroy(&mine);
    return r;
}

/* ------------------------------------------------- how a new file gets its size */

enum { SIZE_SET, SIZE_GROW, SIZE_FILL };
static std::atomic<int> g_sizing{SIZE_SET};
static std::atomic<long long> g_sizing_ms{0};

extern "C" int tor_set_file_size(char const *, int fd, long long size)
{
    long long t0 = now_ms();
    int r = 0;
    if (g_sizing == SIZE_SET) r = ftruncate(fd, size);
    if (g_sizing == SIZE_FILL) {
        std::vector<char> z(4 << 20);
        for (long long at = 0; at < size && r == 0 && !g_stop && !g_skip; at += (long long)z.size()) {
            size_t n = (size_t)std::min<long long>((long long)z.size(), size - at);
            if (pwrite(fd, z.data(), n, at) != (ssize_t)n) r = -1;
        }
    }
    g_sizing_ms += now_ms() - t0;
    return r;
}

/* ------------------------------------------------- numbers of the process */

static double cpu_s()
{
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) + (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
}

static long rss_mb()
{
    struct rusage u;
    getrusage(RUSAGE_SELF, &u);
    return u.ru_maxrss / 1024;
}

static double mb(double b) { return b / 1e6; }

static long long free_bytes(std::string const &dir)
{
    struct statvfs v;
    return statvfs(dir.c_str(), &v) == 0 ? (long long)v.f_bavail * (long long)v.f_frsize : 0;
}

/* ------------------------------------------------- 1. the system */

static int deep(int n)
{
    volatile char pad[4096];
    pad[0] = (char)n;
    return n == 0 ? pad[0] : deep(n - 1) + pad[0] * 0;
}

static void test_system()
{
    log_step("limits");
    struct rlimit r;
    getrlimit(RLIMIT_NOFILE, &r);
    log_line("limits: open files soft %lld hard %lld, cpus %ld, page %ld", (long long)r.rlim_cur, (long long)r.rlim_max,
             sysconf(_SC_NPROCESSORS_ONLN), sysconf(_SC_PAGESIZE));
    r.rlim_cur = r.rlim_max;
    int raised = setrlimit(RLIMIT_NOFILE, &r);
    getrlimit(RLIMIT_NOFILE, &r);
    log_line("limits: raising it %s, now %lld", raised == 0 ? "worked" : strerror(errno), (long long)r.rlim_cur);
#ifdef __PROSPERO__
    for (const char *k : {"hw.physmem", "hw.usermem", "kern.maxfilesperproc", "kern.maxfiles", "kern.ipc.maxsockets",
                          "kern.ipc.maxsockbuf", "kern.ipc.somaxconn", "vm.stats.vm.v_free_count"}) {
        unsigned long v = 0;
        size_t n = sizeof(v);
        if (sysctlbyname(k, &v, &n, NULL, 0) == 0) log_line("limits: %s = %lu", k, v);
        else log_line("limits: %s not readable (%s)", k, strerror(errno));
    }
#endif
    for (int kind = 0; kind < 3; kind++) {
        std::vector<int> fds;
        int err = 0;
        while (fds.size() < 1500) {
            int fd = kind == 0 ? socket(AF_INET, SOCK_STREAM, 0) : kind == 1 ? socket(AF_INET, SOCK_DGRAM, 0) : open(g_log.c_str(), O_RDONLY);
            if (fd < 0) {
                err = errno;
                break;
            }
            fds.push_back(fd);
        }
        for (int fd : fds) close(fd);
        log_line("limits: %zu %s open at once%s%s", fds.size(), kind == 0 ? "TCP sockets" : kind == 1 ? "UDP sockets" : "files",
                 err ? ", then " : " (stopped there)", err ? strerror(err) : "");
    }

    log_step("C++ exceptions");
    try {
        throw std::runtime_error("thrown");
    } catch (std::exception const &e) {
        log_line("c++: exception caught: %s", e.what());
    }
    std::string caught;
    std::thread([&] {
        try {
            lt::load_torrent_buffer(std::string("not a torrent"));
        } catch (std::exception const &e) {
            caught = e.what();
        }
    }).join();
    log_line("c++: exception of libtorrent, in a thread: %s", caught.empty() ? "NOT CAUGHT" : caught.c_str());

    log_step("C++ threads");
    std::mutex m;
    std::condition_variable cv;
    int ready = 0;
    static thread_local int mine;
    std::vector<std::thread> ts;
    for (int i = 0; i < 8; i++)
        ts.emplace_back([&, i] {
            mine = i;
            deep(180); /* over 700 KB: the default stack would not hold it */
            std::lock_guard<std::mutex> l(m);
            ready += mine == i;
            cv.notify_one();
        });
    {
        std::unique_lock<std::mutex> l(m);
        cv.wait_for(l, std::chrono::seconds(10), [&] { return ready == 8; });
    }
    for (auto &t : ts) t.join();
    log_line("c++: %d of 8 threads ran with a deep stack", ready);

    log_step("std::filesystem");
    std::error_code ec;
    fs::create_directories(g_home + "/fs/a/b", ec);
    std::ofstream(g_home + "/fs/a/b/x") << "x";
    fs::rename(g_home + "/fs/a", g_home + "/fs/c", ec);
    bool there = fs::exists(g_home + "/fs/c/b/x", ec);
    fs::remove_all(g_home + "/fs", ec);
    log_line("c++: filesystem %s", there && !ec ? "works" : "FAILED");
}

/* ------------------------------------------------- 2. the engine and the drives, from itself to itself */

static lt::session_params params(std::string const &listen, bool net)
{
    sp p;
    p.set_str(sp::listen_interfaces, listen);
    p.set_bool(sp::enable_dht, net);
    p.set_bool(sp::enable_lsd, false);
    p.set_bool(sp::enable_upnp, net);
    p.set_bool(sp::enable_natpmp, net);
    p.set_str(sp::dht_bootstrap_nodes, "dht.libtorrent.org:25401");
    p.set_str(sp::user_agent, "libtorrent/2.1.3");
    p.set_bool(sp::allow_multiple_connections_per_ip, true);
    p.set_int(sp::aio_threads, 4);
    p.set_int(sp::hashing_threads, 2);
    p.set_int(sp::max_queued_disk_bytes, 64 << 20);
    p.set_int(sp::connections_limit, 200);
    p.set_int(sp::stop_tracker_timeout, 2);
    p.set_int(sp::alert_mask, lt::alert_category::error | lt::alert_category::status | lt::alert_category::storage |
                                  lt::alert_category::piece_progress | lt::alert_category::port_mapping | lt::alert_category::tracker |
                                  lt::alert_category::stats);
    if (!net) {
        p.set_bool(sp::enable_outgoing_utp, false);
        p.set_bool(sp::enable_incoming_utp, false);
    }
    return lt::session_params(p);
}

static bool make_source(std::vector<char> &torrent)
{
    log_step("making the source file");
    std::string dir = g_home + "/src";
    fs::create_directories(dir);
    long long t0 = now_ms();
    int fd = open((dir + "/data.bin").c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        log_line("source: not created (%s)", strerror(errno));
        return false;
    }
    std::vector<uint64_t> b((4 << 20) / 8);
    uint64_t x = 88172645463325252ULL;
    bool ok = true;
    for (long long at = 0; at < g_size && ok && !g_stop; at += 4 << 20) {
        for (auto &w : b) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            w = x;
        }
        ok = write(fd, b.data(), 4 << 20) == 4 << 20;
    }
    if (!ok) log_line("source: write failed (%s)", strerror(errno));
    fsync(fd);
    close(fd);
    log_line("source: %.0f MB written to the internal drive at %.0f MB/s", mb((double)g_size), mb((double)g_size) * 1000 / (double)(now_ms() - t0));
    t0 = now_ms();
    double c0 = cpu_s();
    lt::create_torrent ct(lt::list_files(dir + "/data.bin"), PIECE, lt::create_torrent::v1_only);
    lt::set_piece_hashes(ct, dir);
    torrent = ct.generate_buf();
    double s = (double)(now_ms() - t0) / 1000;
    log_line("source: hashed at %.0f MB/s, %.0f%% of one cpu", mb((double)g_size) / s, (cpu_s() - c0) / s * 100);
    return ok && !g_stop;
}

struct plan_t {
    const char *name;
    int sizing;
    long long window; /* bytes, 0 for any order */
    bool in_order;
};

/* One download of the source file into dir */
static void run_drive(std::vector<char> const &torrent, std::string const &dir, plan_t const &p)
{
    log_step(p.name);
    std::error_code ec;
    fs::remove_all(dir + "/dst", ec);
    fs::create_directories(dir + "/dst", ec);
    g_sizing = p.sizing;
    g_sizing_ms = 0;
    auto give_p = std::make_unique<lt::session>(params("127.0.0.1:28141", false));
    auto take_p = std::make_unique<lt::session>(params("127.0.0.1:28142", false));
    lt::session &give = *give_p, &take = *take_p;
    auto a = lt::load_torrent_buffer(torrent), b = lt::load_torrent_buffer(torrent);
    a.save_path = g_home + "/src";
    a.flags |= lt::torrent_flags::seed_mode;
    b.save_path = dir + "/dst";
    int pieces = b.ti->num_pieces(), next = pieces;
    if (p.window) {
        next = (int)std::min<long long>(pieces, p.window / PIECE);
        b.piece_priorities.assign((size_t)pieces, lt::dont_download);
        for (int i = 0; i < next; i++) b.piece_priorities[(size_t)i] = lt::default_priority;
    }
    if (p.in_order) b.flags |= lt::torrent_flags::sequential_download;
    std::vector<bool> have((size_t)pieces);
    int first = 0, got = 0;
    give.add_torrent(a);
    auto h = take.add_torrent(b);
    h.connect_peer({lt::make_address("127.0.0.1"), 28141});
    long long t0 = now_ms(), last = t0, worst = 0, first_ms = 0;
    double c0 = cpu_s();
    std::string error;
    while (got < pieces && error.empty() && !g_stop && !g_skip && now_ms() - t0 < RUN_MS) {
        take.wait_for_alert(lt::milliseconds(200));
        std::vector<lt::alert *> al;
        take.pop_alerts(&al);
        for (auto *x : al) {
            if (auto *f = lt::alert_cast<lt::piece_finished_alert>(x)) {
                int i = static_cast<int>(f->piece_index);
                if (!have[(size_t)i]) got++;
                have[(size_t)i] = true;
                long long n = now_ms();
                if (got == 1) first_ms = n - t0;
                worst = std::max(worst, n - last);
                last = n;
            } else if (auto *e = lt::alert_cast<lt::file_error_alert>(x)) {
                error = e->error.message();
            }
        }
        while (first < pieces && have[(size_t)first]) first++;
        if (p.window)
            for (; next < pieces && next < first + p.window / PIECE; next++) h.piece_priority(lt::piece_index_t(next), lt::default_priority);
    }
    double got_s = (double)(now_ms() - t0) / 1000;
    int fd = open((dir + "/dst/data.bin").c_str(), O_RDWR);
    h.flush_cache();
    bool flushed = false;
    for (long long t = now_ms(); !flushed && now_ms() - t < 30000;) {
        take.wait_for_alert(lt::milliseconds(200));
        std::vector<lt::alert *> al;
        take.pop_alerts(&al);
        for (auto *x : al) flushed |= lt::alert_cast<lt::cache_flushed_alert>(x) != nullptr;
    }
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
    double s = (double)(now_ms() - t0) / 1000, done = (double)got * PIECE;
    log_line("drive: %s: %s %d of %d pieces, %.0f MB/s (%.0f MB/s with the flush), longest silence %.1f s, first piece after %.1f s, "
             "sizing %.1f s, %.0f%% of one cpu, %ld MB at most%s%s",
             p.name, got == pieces ? "all" : "ONLY", got, pieces, mb(done) / got_s, mb(done) / s, (double)worst / 1000,
             (double)first_ms / 1000, (double)g_sizing_ms / 1000, (cpu_s() - c0) / s * 100, rss_mb(), error.empty() ? "" : ", error: ",
             error.c_str());
    log_step("closing the sessions");
    t0 = now_ms();
    {
        auto pa = give.abort(), pb = take.abort();
        give_p.reset();
        take_p.reset();
    }
    log_line("drive: both sessions closed in %lld ms", now_ms() - t0);
    if (got == pieces) {
        log_step("comparing the files");
        std::vector<char> u(4 << 20), v(4 << 20);
        int f1 = open((g_home + "/src/data.bin").c_str(), O_RDONLY), f2 = open((dir + "/dst/data.bin").c_str(), O_RDONLY);
        bool same = f1 >= 0 && f2 >= 0;
        t0 = now_ms();
        for (long long at = 0; same && at < g_size; at += (long long)u.size())
            same = read(f1, u.data(), u.size()) == (ssize_t)u.size() && read(f2, v.data(), v.size()) == (ssize_t)v.size() && u == v;
        if (f1 >= 0) close(f1);
        if (f2 >= 0) close(f2);
        log_line("drive: %s: the copy is %s (read back at %.0f MB/s)", p.name, same ? "identical" : "DIFFERENT",
                 mb((double)g_size) * 1000 / (double)std::max<long long>(1, now_ms() - t0));
    }
    fs::remove_all(dir + "/dst", ec);
    g_skip = false;
}

static void test_drives()
{
    std::vector<char> torrent;
    if (free_bytes(g_home) < g_size * 2 + (1LL << 30)) {
        log_line("drive: the internal drive needs %.0f MB free, skipped", mb((double)g_size * 2 + (1 << 30)));
        return;
    }
    if (!make_source(torrent)) return;
    static const plan_t internal[] = {{"internal, any order", SIZE_SET, 0, false}};
    static const plan_t usb[] = {
        {"USB, window 256 MB in order", SIZE_GROW, 256LL << 20, true},
        {"USB, window 256 MB any order", SIZE_GROW, 256LL << 20, false},
        {"USB, size set first, any order", SIZE_SET, 0, false},
        {"USB, filled with zeros first, any order", SIZE_FILL, 0, false},
    };
    for (auto &p : internal)
        if (!g_stop) run_drive(torrent, g_int, p);
    if (g_usb.empty()) log_line("drive: no USB drive found, its tests were skipped");
    else if (free_bytes(g_usb) < g_size + (1LL << 30)) log_line("drive: the USB drive needs %.0f MB free, skipped", mb((double)g_size + (1 << 30)));
    else
        for (auto &p : usb)
            if (!g_stop) run_drive(torrent, g_usb, p);
}

/* ------------------------------------------------- 3. the network, with a magnet the user gives */

static std::string host_of(std::string const &url)
{
    size_t a = url.find("://");
    if (a == std::string::npos) return "?";
    return url.substr(0, url.find_first_of("/?", a + 3));
}

static void run_magnet(std::string const &magnet, std::string const &where)
{
    log_step("magnet");
    bool usb = where == "usb";
    if (usb && g_usb.empty()) {
        log_line("net: no USB drive");
        return;
    }
    std::string dir = (usb ? g_usb : g_int) + "/net";
    std::error_code ec;
    fs::create_directories(dir, ec);
    lt::error_code le;
    auto p = lt::parse_magnet_uri(magnet, le);
    if (le) {
        log_line("net: not a magnet: %s", le.message().c_str());
        return;
    }
    g_sizing = usb ? SIZE_GROW : SIZE_SET;
    auto s_p = std::make_unique<lt::session>(params("0.0.0.0:28130,[::]:28130", true));
    lt::session &s = *s_p;
    p.save_path = dir;
    if (usb) p.flags |= lt::torrent_flags::sequential_download;
    auto h = s.add_torrent(p);
    long long t0 = now_ms(), told = 0, meta = 0, done = 0;
    double c0 = cpu_s();
    int64_t down0 = 0;
    int pieces = 0, first = 0, next = 0, win = 0, dht = 0, in_tcp = 0, best = 0, tries = 0;
    int m_dht = lt::find_metric_idx("dht.dht_nodes"), m_in = lt::find_metric_idx("net.has_incoming_connections");
    std::vector<bool> have;
    log_line("net: started, to %s", dir.c_str());
    while (!g_stop && !g_skip) {
        s.wait_for_alert(lt::milliseconds(250));
        std::vector<lt::alert *> al;
        s.pop_alerts(&al);
        for (auto *x : al) {
            if (auto *f = lt::alert_cast<lt::piece_finished_alert>(x)) {
                size_t i = (size_t)static_cast<int>(f->piece_index);
                if (i < have.size()) have[i] = true;
            } else if (auto *st = lt::alert_cast<lt::session_stats_alert>(x)) {
                auto c = st->counters();
                if (m_dht >= 0) dht = (int)c[m_dht];
                if (m_in >= 0) in_tcp = (int)c[m_in];
            } else if (auto *tr = lt::alert_cast<lt::tracker_reply_alert>(x)) {
                log_line("net: tracker %s answered with %d peers", host_of(tr->tracker_url()).c_str(), tr->num_peers);
            } else if (auto *te = lt::alert_cast<lt::tracker_error_alert>(x)) {
                if (te->error.message().rfind("skipping", 0) != 0 && tries++ < 40) log_line("net: tracker %s failed: %s %s", host_of(te->tracker_url()).c_str(), te->error.message().c_str(), te->failure_reason());
            } else if (lt::alert_cast<lt::listen_failed_alert>(x) || lt::alert_cast<lt::listen_succeeded_alert>(x) ||
                       lt::alert_cast<lt::portmap_error_alert>(x) || lt::alert_cast<lt::portmap_alert>(x) ||
                       lt::alert_cast<lt::dht_bootstrap_alert>(x) || lt::alert_cast<lt::file_error_alert>(x) ||
                       lt::alert_cast<lt::torrent_error_alert>(x) || lt::alert_cast<lt::metadata_received_alert>(x)) {
                log_line("net: %s", x->message().c_str());
            }
        }
        long long n = now_ms();
        if (!meta && h.torrent_file()) {
            meta = n;
            auto ti = h.torrent_file();
            pieces = ti->num_pieces();
            have.assign((size_t)pieces, false);
            log_line("net: details after %.1f s: %.0f MB, %d files, pieces of %d KB", (double)(n - t0) / 1000, mb((double)ti->total_size()),
                     ti->num_files(), ti->piece_length() / 1024);
            if (usb) {
                win = (int)std::max<long long>(16, (256LL << 20) / ti->piece_length());
                next = std::min(win, pieces);
                std::vector<lt::download_priority_t> pr((size_t)pieces, lt::dont_download);
                for (int i = 0; i < next; i++) pr[(size_t)i] = lt::default_priority;
                h.prioritize_pieces(pr);
            }
        }
        while (first < pieces && have[(size_t)first]) first++;
        if (usb && pieces)
            for (; next < pieces && next < first + win; next++) h.piece_priority(lt::piece_index_t(next), lt::default_priority);
        if (n - told >= 10000) {
            auto st = h.status();
            s.post_session_stats();
            double sec = told ? (double)(n - told) / 1000 : 1;
            best = std::max(best, st.download_payload_rate);
            log_line("net: %s %.1f%%, down %.1f MB/s (average %.1f), up %.2f MB/s, %d peers, %d seeds, DHT %d nodes, incoming %s, sent %.1f MB, %.0f%% cpu, %ld MB",
                     st.is_seeding ? "seeding" : "downloading", st.total ? (double)st.total_done * 100 / (double)st.total : 0.0, mb(st.download_payload_rate),
                     mb((double)(st.total_payload_download - down0)) / sec, mb(st.upload_payload_rate), st.num_peers, st.num_seeds, dht,
                     in_tcp || st.has_incoming ? "yes" : "not yet", mb((double)st.total_payload_upload), (cpu_s() - c0) / sec * 100, rss_mb());
            down0 = st.total_payload_download;
            c0 = cpu_s();
            told = n;
            if (st.is_seeding && !done) {
                done = n;
                log_line("net: finished in %.0f s, best %.1f MB/s. It seeds until Next or Stop is pressed", (double)(n - t0) / 1000, mb(best));
                notify_ps5("Torrent probe: download finished");
            }
        }
    }
    s.remove_torrent(h, lt::session::delete_files);
    log_step("closing the network session");
    t0 = now_ms();
    s_p.reset();
    log_line("net: closed in %lld ms", now_ms() - t0);
    fs::remove_all(dir, ec);
    g_skip = false;
}

/* ------------------------------------------------- the page */

static const char PAGE[] =
    "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width'><title>Torrent probe</title>"
    "<style>body{font:15px sans-serif;margin:16px;background:#111;color:#eee}textarea,button,select{font:inherit;padding:8px;margin:4px 0}"
    "textarea{width:100%;box-sizing:border-box}pre{white-space:pre-wrap;font-size:12px;background:#000;padding:8px}</style>"
    "<h2>PS5 Download Manager: torrent probe</h2><p>The drive tests run by themselves. Wait for \"ready for a magnet\", then press Start: the box holds Ubuntu Server (4 GB). Try both drives, and press Next to end each one.</p>"
    "<textarea id=m rows=3>magnet:?xt=urn:btih:a3b4136a174e30b121a6bb6ab75b577ea7eda5f3&amp;dn=ubuntu-24.04.5-live-server-amd64.iso"
    "&amp;tr=https%3A%2F%2Ftorrent.ubuntu.com%2Fannounce&amp;tr=https%3A%2F%2Fipv6.torrent.ubuntu.com%2Fannounce</textarea><br><select id=d><option value=int>Internal drive<option value=usb>USB drive</select> "
    "<button onclick=\"fetch('/go?dir='+d.value,{method:'POST',body:m.value})\">Start</button> "
    "<button onclick=\"fetch('/next',{method:'POST'})\">Next</button> <button onclick=\"fetch('/stop',{method:'POST'})\">Stop the probe</button><pre id=l></pre>"
    "<script>setInterval(async()=>{try{l.textContent=await(await fetch('/log')).text()}catch(e){l.textContent='The probe is not running'}},2000)</script>";

static void answer(int fd, const char *type, std::string const &body)
{
    std::string r = "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: " + std::string(type) + "; charset=utf-8\r\nContent-Length: " +
                    std::to_string(body.size()) + "\r\n\r\n" + body;
    for (size_t at = 0; at < r.size();) {
        ssize_t n = write(fd, r.data() + at, r.size() - at);
        if (n <= 0) break;
        at += (size_t)n;
    }
}

static void serve()
{
    log_thread_name("page");
    int s = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(PORT);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(s, 16) != 0) log_line("page: port %d refused (%s)", PORT, strerror(errno));
    while (!g_stop) {
        struct pollfd p = {s, POLLIN, 0};
        if (poll(&p, 1, 300) <= 0) continue;
        int fd = accept(s, NULL, NULL);
        if (fd < 0) continue;
        std::string q;
        char buf[4096];
        size_t want = std::string::npos;
        struct pollfd c = {fd, POLLIN, 0};
        while (q.size() < 65536 && q.size() < want && poll(&c, 1, 2000) > 0) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n <= 0) break;
            q.append(buf, (size_t)n);
            size_t e = q.find("\r\n\r\n");
            if (e != std::string::npos && want == std::string::npos) {
                size_t l = q.find("ontent-Length: ");
                if (l == std::string::npos) l = q.find("ontent-length: ");
                want = e + 4 + (l != std::string::npos && l < e ? (size_t)atol(q.c_str() + l + 15) : 0);
            }
        }
        size_t e = q.find("\r\n\r\n");
        std::string body = e == std::string::npos ? "" : q.substr(e + 4);
        if (q.rfind("GET /log", 0) == 0) {
            std::ifstream f(g_log, std::ios::binary);
            answer(fd, "text/plain", std::string(std::istreambuf_iterator<char>(f), {}));
        } else if (q.rfind("POST /go", 0) == 0) {
            std::lock_guard<std::mutex> l(g_lock);
            g_magnet = body;
            g_magnet_dir = q.find("dir=usb") < q.find("\r\n") ? "usb" : "int";
            answer(fd, "text/plain", "ok");
        } else if (q.rfind("POST /next", 0) == 0) {
            g_skip = true;
            answer(fd, "text/plain", "ok");
        } else if (q.rfind("POST /stop", 0) == 0) {
            answer(fd, "text/plain", "ok");
            g_stop = true;
        } else {
            answer(fd, "text/html", PAGE);
        }
        close(fd);
    }
    close(s);
}

/* ------------------------------------------------- start */

static void find_drives()
{
#ifdef __PROSPERO__
    static const char *roots[] = {"/data", "/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3", "/mnt/usb4", "/mnt/usb5", "/mnt/usb6", "/mnt/usb7", "/mnt/ext0", "/mnt/ext1"};
    g_home = g_int = "/data/ps5dm-probe";
    for (const char *r : roots) {
        struct statfs v;
        if (statfs(r, &v) != 0 || (strcmp(r, "/data") && strcmp(v.f_mntonname, r))) continue;
        log_line("drives: %s is %s, %.0f GB free, block %lld", r, v.f_fstypename, mb((double)free_bytes(r)) / 1000, (long long)v.f_bsize);
        if (g_usb.empty() && !strncmp(r, "/mnt/usb", 8)) g_usb = std::string(r) + "/ps5dm-probe";
    }
#else
    const char *h = getenv("PROBE_HOME");
    g_home = g_int = std::string(h ? h : "/tmp") + "/ps5dm-probe";
    g_usb = g_home + "-usb";
    if (getenv("PROBE_MB")) g_size = atoll(getenv("PROBE_MB")) << 20;
#endif
}

int main()
{
    signal(SIGPIPE, SIG_IGN);
#ifdef __PROSPERO__
    g_log = "/data/ps5dm-probe.txt";
#else
    g_log = "/tmp/ps5dm-probe.txt";
#endif
    unlink(g_log.c_str());
    log_init(g_log.c_str());
    log_thread_name("probe");
    log_catch_crashes("Torrent probe stopped by an error (signal %d). Log: /data/ps5dm-probe.txt");
    char ip[64] = "?", fw[16] = "";
    local_ipv4(ip, sizeof(ip));
    console_firmware(fw, sizeof(fw));
    log_line("torrent probe 1, firmware %s, libtorrent %s", fw, lt::version());
#ifdef __PROSPERO__
    uint8_t caps[16];
    memset(caps, 0xff, sizeof(caps));
    int a = kernel_set_ucred_authid(-1, 0x4800000000010003ULL), c = kernel_set_ucred_caps(-1, caps);
    log_line("rights raised: %d %d", a, c);
#endif
    find_drives();
    std::error_code ec;
    for (auto &d : {g_home, g_usb}) {
        if (d.empty()) continue;
        fs::remove_all(d, ec);
        fs::create_directories(d, ec);
        if (ec) log_line("drives: %s not created (%s)", d.c_str(), ec.message().c_str());
    }
    std::string pem = g_home + "/roots.pem";
    std::ofstream(pem, std::ios::binary).write(CERTS_PEM, CERTS_PEM_LEN);
    setenv("SSL_CERT_FILE", pem.c_str(), 1);

    std::thread page(serve);
    notify_ps5("Torrent probe running. Open http://%s:%d on your phone or PC", ip, PORT);
    try {
        test_system();
        test_drives();
        fs::remove_all(g_home + "/src", ec);
        log_line("ready for a magnet");
        notify_ps5("Torrent probe: drive tests done. Paste a magnet at http://%s:%d", ip, PORT);
        while (!g_stop) {
            std::string m, d;
            {
                std::lock_guard<std::mutex> l(g_lock);
                m.swap(g_magnet);
                d = g_magnet_dir;
            }
            g_skip = false;
            if (!m.empty()) {
                run_magnet(m, d);
                log_line("ready for a magnet");
            }
            sleep_ms(200);
        }
    } catch (std::exception const &e) {
        log_line("ERROR: exception: %s", e.what());
        notify_ps5("Torrent probe: error, see the page");
        while (!g_stop) sleep_ms(200);
    }
    page.join();
    log_step("cleaning");
    fs::remove_all(g_home, ec);
    if (!g_usb.empty()) fs::remove_all(g_usb, ec);
    log_line("stopped");
    notify_ps5("Torrent probe stopped");
    log_close();
    return 0;
}
