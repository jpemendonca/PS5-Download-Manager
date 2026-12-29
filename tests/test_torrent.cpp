/* The torrent engine against real libtorrent sessions on 127.0.0.1. Nothing leaves this computer. */
#include "torrent.h"
extern "C" {
#include "fs.h"
#include "log.h"
#include "settings.h"
#include "util.h"
}

#include <libtorrent/alert_types.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/hex.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

namespace lt = libtorrent;
namespace fs = std::filesystem;
using sp = lt::settings_pack;

#define WAIT_S 30

static int g_checks, g_failures;
static int GIVER = 28551, OURS = 28552, TAKER = 28553; /* each case has its own, so they run side by side */
static fs::path g_root;

static void check(bool ok, const char *what)
{
    g_checks++;
    if (!ok) {
        g_failures++;
        printf("FAIL: %s\n", what);
    }
}

static std::string slurp(fs::path const &p)
{
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}

static void put(fs::path const &p, std::string const &data)
{
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

static std::string noise(size_t n, unsigned seed)
{
    std::mt19937_64 r(seed);
    std::string s(n, 0);
    for (size_t i = 0; i < n; i++) s[i] = (char)r();
    return s;
}

/* Another person's client */
struct other_t {
    std::unique_ptr<lt::session> ses;
    lt::torrent_handle h;
    long long met = 0;
    /* part: how many pieces in a hundred it has, and it asks for no others */
    other_t(int listen, std::vector<char> const &torrent, fs::path const &dir, int up_limit = 0, int part = 100)
    {
        sp p;
        p.set_str(sp::listen_interfaces, "127.0.0.1:" + std::to_string(listen));
        for (int b : {sp::enable_dht, sp::enable_lsd, sp::enable_upnp, sp::enable_natpmp}) p.set_bool(b, false);
        p.set_bool(sp::allow_multiple_connections_per_ip, true);
        p.set_int(sp::min_reconnect_time, 1);
        p.set_int(sp::peer_connect_timeout, 2);
        p.set_bool(sp::enable_outgoing_utp, false); /* a lost uTP attempt would cost 15 s */
        ses = std::make_unique<lt::session>(lt::session_params(p));
        auto a = lt::load_torrent_buffer(torrent);
        a.save_path = dir.string();
        a.upload_limit = up_limit;
        if (part < 100) {
            std::mt19937 r((unsigned)listen);
            a.have_pieces.resize(a.ti->num_pieces(), false);
            for (lt::piece_index_t i : a.ti->piece_range())
                if ((int)(r() % 100) < part) a.have_pieces.set_bit(i);
            a.piece_priorities.assign((size_t)a.ti->num_pieces(), lt::dont_download);
            a.flags |= lt::torrent_flags::no_verify_files;
        }
        h = ses->add_torrent(a);
    }
    void meet()
    {
        /* Not over a connection being made: the two would close each other */
        if (now_ms() - met < 700 || h.status().num_connections > 0) return;
        met = now_ms();
        h.connect_peer({lt::make_address("127.0.0.1"), (unsigned short)OURS});
    }
    bool has_all() { return h.status().is_seeding; }
};

static std::vector<char> make_torrent(fs::path const &what, lt::create_flags_t kind = {})
{
    lt::create_torrent ct(lt::list_files(what.string()), 64 * 1024, kind);
    lt::set_piece_hashes(ct, what.parent_path().string());
    return ct.generate_buf();
}

static std::string state_json()
{
    jb_t b;
    jb_init(&b);
    jb_printf(&b, "{");
    tor_state_json(&b);
    jb_printf(&b, "}");
    std::string s(b.buf, b.len);
    jb_free(&b);
    return s;
}

/* A field of one torrent in /api/state, as text */
static std::string field(int id, const char *key)
{
    std::string s = state_json();
    const char *item;
    for (const char *p = json_get(s.c_str(), "torrents"); p && (p = json_next(p, &item)) != NULL;) {
        if (json_num(item, "id", 0) != id) continue;
        char text[2048];
        if (json_str(item, key, text, sizeof(text))) return text;
        return std::to_string(json_num(item, key, -1));
    }
    return "gone";
}

static bool until(std::function<bool()> const &ok, std::function<void()> const &meanwhile = nullptr, int seconds = WAIT_S)
{
    for (long long t0 = now_ms(); now_ms() - t0 < seconds * 1000;) {
        if (ok()) return true;
        if (meanwhile) meanwhile();
        sleep_ms(100);
    }
    printf("  waited in vain: %s\n", state_json().c_str());
    return false;
}

static void start_ours(bool accept = true)
{
    tor_init((g_root / "state").c_str(), NULL);
    if (accept) tor_settings("{\"accepted\":true,\"ratio\":-1,\"up_limit\":0}");
}

/* The indexes of files, as the page reads them. Padding files are counted too, so they are not 0, 1, 2. */
static std::vector<int> indexes(int id, std::vector<std::string> const &names)
{
    jb_t b;
    jb_init(&b);
    std::vector<int> out;
    const char *item;
    tor_detail_json(id, &b);
    for (const char *p = b.buf ? json_get(b.buf, "files") : NULL; p && (p = json_next(p, &item)) != NULL;) {
        char path[1024];
        json_str(item, "path", path, sizeof(path));
        if (names.empty()) out.push_back((int)json_num(item, "i", -1));
        for (auto &n : names)
            if (n == path) out.push_back((int)json_num(item, "i", -1));
    }
    jb_free(&b);
    return out;
}

/* names empty: all of them */
static int add_all(std::vector<char> const &torrent, fs::path const &dir, std::vector<std::string> const &names = {}, int stream = -1, int keep = 1)
{
    char err[200] = "";
    fs::create_directories(dir);
    int id = tor_add_data(torrent.data(), torrent.size(), dir.c_str(), err, sizeof(err));
    std::vector<int> files = indexes(id, names);
    if (id && !tor_start(id, files.data(), (int)files.size(), dir.c_str(), stream, keep, err, sizeof(err))) printf("  not started: %s\n", err);
    if (!id) printf("  not added: %s\n", err);
    return id;
}

static const char *const NAMES[] = {"game/a.pkg", "game/readme.txt", "game/data/b.bin"};
static fs::path g_src;
static std::vector<char> g_game;

static bool same(fs::path const &dir, const char *name) { return slurp(dir / name) == slurp(g_src / name) && fs::exists(dir / name); }

static void test_tor_add_before_the_notice_is_refused(void)
{
    char err[200] = "";
    start_ours(false);
    int id = tor_add_data(g_game.data(), g_game.size(), g_root.c_str(), err, sizeof(err));
    check(id == 0 && strstr(err, "notice"), "nothing is added before the notice is accepted");
    tor_stop();
}

static void test_tor_add_broken_torrents_are_refused(void)
{
    char err[200] = "";
    std::string cut(g_game.begin(), g_game.begin() + (long)g_game.size() / 2), junk = noise(5000, 3), deep(200000, 'l');
    std::string huge(TOR_FILE_MAX + 1, 'x');
    for (std::string const &s : {cut, junk, deep, huge, std::string()}) check(tor_add_data(s.data(), s.size(), g_root.c_str(), err, sizeof(err)) == 0, "a broken .torrent is refused");
    check(!tor_add_link("magnet:?xt=urn:btih:zz", g_root.c_str(), err, sizeof(err)), "a broken magnet is refused");
    check(!tor_add_link("ftp://x/y.torrent", g_root.c_str(), err, sizeof(err)), "another kind of link is refused");
    check(!tor_add_data(g_game.data(), g_game.size(), "/etc", err, sizeof(err)), "a folder outside the drives is refused");
    check(!strcmp(state_json().substr(0, 15).c_str(), "{\"torrents\":[],"), "none of them stays in the list");
}

static void test_tor_download_one_file_left_out_arrives_whole(void)
{
    /* arrange */
    fs::path to = g_root / "one";
    other_t giver(GIVER, g_game, g_src);
    /* act */
    int id = add_all(g_game, to, {NAMES[0], NAMES[2]});
    bool ok = until([&] { return field(id, "state") == "seeding"; }, [&] { giver.meet(); });
    /* assert */
    check(ok, "it downloads and then seeds");
    check(same(to, NAMES[0]) && same(to, NAMES[2]), "the wanted files are the same byte for byte");
    check(!fs::exists(to / NAMES[1]), "the one left out was not written");
    check(field(id, "pkg") == (to / NAMES[0]).string(), "its package is offered to install");
    check(tor_unfinished_path((to / NAMES[0]).c_str()) == 0, "it counts as finished");

    /* the left out file is asked for later */
    std::vector<int> all = indexes(id, {});
    char err[200] = "";
    check(tor_set_files(id, all.data(), (int)all.size(), err, sizeof(err)) == 1, "the choice can change");
    check(until([&] { return field(id, "state") == "seeding" && same(to, NAMES[1]); }, [&] { giver.meet(); }), "then the file left out arrives");
    tor_remove(id, 1);
    check(until([&] { return !fs::exists(to / "game"); }), "removing with files deletes them and their folders");
    check(fs::exists(to), "and nothing above them");
}

static void test_tor_magnet_details_come_before_the_choice(void)
{
    fs::path to = g_root / "magnet";
    fs::create_directories(to);
    char err[200] = "";
    other_t giver(GIVER, g_game, g_src);
    auto ti = lt::load_torrent_buffer(g_game);
    std::string link = "magnet:?xt=urn:btih:" + lt::aux::to_hex(ti.info_hashes.v1) + "&dn=game&x.pe=127.0.0.1:" + std::to_string(GIVER);
    int id = tor_add_link(link.c_str(), to.c_str(), err, sizeof(err));
    check(id > 0, "a magnet is added");
    check(until([&] { return field(id, "state") == "choosing"; }, [&] { giver.meet(); }), "its details arrive");
    check(field(id, "files") == "3", "with its files");
    check(fs::is_empty(to), "nothing was written before the choice");
    check(tor_add_link(link.c_str(), to.c_str(), err, sizeof(err)) == id, "pasted again, it is the same one");
    std::vector<int> all = indexes(id, {});
    check(tor_start(id, all.data(), (int)all.size(), to.c_str(), -1, 1, err, sizeof(err)) == 1, "it starts");
    check(until([&] { return field(id, "state") == "seeding"; }, [&] { giver.meet(); }), "and completes");
    check(same(to, NAMES[0]) && same(to, NAMES[1]) && same(to, NAMES[2]), "byte for byte");
    check(!tor_add_link(link.c_str(), to.c_str(), err, sizeof(err)) && strstr(err, "already"), "a torrent of the list is not added twice");
    tor_remove(id, 1);
    until([&] { return field(id, "state") == "gone" && !fs::exists(to / "game"); });
}

static void restart_case(bool in_order)
{
    fs::path to = g_root / (in_order ? "again-usb" : "again");
    std::string big = noise(24 << 20, 9);
    put(g_root / "src2/big.bin", big);
    auto torrent = make_torrent(g_root / "src2/big.bin");
    if (in_order) setenv("PS5DM_IN_ORDER", "1", 1);
    int id = 0;
    long long had = 0;
    {
        other_t giver(GIVER, torrent, g_root / "src2", 6 << 20);
        id = add_all(torrent, to);
        until([&] { return atoll(field(id, "done").c_str()) > (5 << 20); }, [&] { giver.meet(); });
        check(tor_is_active() == 1, "a download counts as work");
        check(tor_busy_path(to.c_str()) == 1, "its folder is in use");
        check(tor_unfinished_path((to / "big.bin").c_str()) == 1, "its file counts as unfinished");
        check(tor_pause(id) == 1, "it pauses");
        check(until([&] { return field(id, "sub") == "paused" && tor_busy_path(to.c_str()) == 0; }), "paused, its folder is free");
        had = atoll(field(id, "done").c_str());
        if (in_order) check((long long)fs::file_size(to / "big.bin") < (long long)big.size(), "without sparse files, the file grows as it is written");
        else check(fs::file_size(to / "big.bin") == big.size(), "with sparse files, it has its size at once");
    }
    tor_stop();
    start_ours();
    check(field(id, "state") == "downloading" && field(id, "sub") == "paused", "after a restart it is still paused");
    check(atoll(field(id, "done").c_str()) >= had, "with what it had");
    other_t giver(GIVER, torrent, g_root / "src2");
    check(tor_resume(id) == 1, "it resumes");
    check(until([&] { return field(id, "state") == "seeding"; }, [&] { giver.meet(); }), "and completes");
    check(slurp(to / "big.bin") == big, "byte for byte");
    long long again = giver.h.status().total_payload_upload;
    check(again <= (long long)big.size() - had + (2 << 20), "what it had was not fetched again");
    tor_remove(id, 0);
    check(until([&] { return field(id, "state") == "gone"; }) && fs::exists(to / "big.bin"), "removing without files keeps them");
    unsetenv("PS5DM_IN_ORDER");
}

static void test_tor_restart_paused_download_goes_on(void) { restart_case(false); }
static void test_tor_restart_drive_without_sparse_files_goes_on(void) { restart_case(true); }

static void test_tor_seed_gives_moves_and_stops(void)
{
    /* arrange: everything is on the drive already */
    fs::path to = g_root / "seed", elsewhere = g_root / "library";
    fs::create_directories(to);
    fs::create_directories(elsewhere);
    fs::copy(g_src / "game", to / "game", fs::copy_options::recursive);
    int id = add_all(g_game, to);
    check(until([&] { return field(id, "state") == "seeding"; }), "files already there are recognised and seeded");
    /* act: moved while it seeds */
    int token = tor_let_go((to / "game").c_str());
    check(token > 0, "the files are let go");
    fs::rename(to / "game", elsewhere / "Game 2");
    tor_path_changed((to / "game").c_str(), (elsewhere / "Game 2").c_str());
    tor_let_go_end(token);
    /* assert: somebody else gets it from the new place */
    {
        other_t taker(TAKER, g_game, g_root / "taker");
        check(until([&] { return taker.has_all(); }, [&] { taker.meet(); }), "from the new place it goes on seeding");
        check(same(g_root / "taker", NAMES[0]) && same(g_root / "taker", NAMES[2]), "what it gives is right");
    }
    check(field(id, "path") == (elsewhere / "Game 2").string(), "the list knows the new place");
    check(tor_seed(id, 1, 50) == 1, "a goal can be set");
    check(until([&] { return field(id, "state") == "finished"; }), "past its ratio, it stops by itself");
    check(field(id, "why") == "ratio", "and says why");
    check(tor_seed(id, 1, TOR_GOAL_FOREVER) == 1 && until([&] { return field(id, "state") == "seeding" && tor_busy_path(elsewhere.c_str()) == 0; }), "it can seed again");
    check(tor_seed(id, 0, 0) == 1 && field(id, "state") == "finished" && field(id, "why") == "user", "and stop by hand");
    check(fs::exists(elsewhere / "Game 2/a.pkg"), "the files stay");
    tor_seed(id, 1, TOR_GOAL_FOREVER);
    until([&] { return field(id, "peers") == "0" && field(id, "state") == "seeding"; });
    /* a part of it deleted: it does not come back by itself */
    token = tor_let_go((elsewhere / "Game 2/a.pkg").c_str());
    fs::remove(elsewhere / "Game 2/a.pkg");
    tor_path_changed((elsewhere / "Game 2/a.pkg").c_str(), NULL);
    tor_let_go_end(token);
    sleep_ms(1500);
    check(field(id, "state") == "finished" && field(id, "why") == "deleted", "a deleted file ends the seeding");
    check(!fs::exists(elsewhere / "Game 2/a.pkg"), "and is not written again");
    tor_remove(id, 0);
    until([&] { return field(id, "state") == "gone"; });
}

static void test_tor_seed_files_gone_between_runs_does_not_download(void)
{
    fs::path to = g_root / "lost";
    fs::create_directories(to);
    fs::copy(g_src / "game", to / "game", fs::copy_options::recursive);
    int id = add_all(g_game, to);
    until([&] { return field(id, "state") == "seeding"; });
    tor_stop();
    fs::remove(to / NAMES[2]);
    other_t giver(GIVER, g_game, g_src);
    start_ours();
    check(until([&] { return field(id, "state") == "finished"; }, [&] { giver.meet(); }), "a seed with a missing file ends");
    check(field(id, "why") == "missing", "and says why");
    sleep_ms(500);
    check(!fs::exists(to / NAMES[2]) || fs::file_size(to / NAMES[2]) == 0, "the file is not downloaded again");
    tor_remove(id, 0);
    until([&] { return field(id, "state") == "gone"; });
}

static void test_tor_start_foreign_file_with_its_name_is_left_alone(void)
{
    fs::path to = g_root / "foreign";
    put(to / NAMES[0], "my own file, not from the torrent");
    other_t giver(GIVER, g_game, g_src);
    int id = add_all(g_game, to);
    check(until([&] { return field(id, "state") == "seeding"; }, [&] { giver.meet(); }), "it completes");
    check(slurp(to / NAMES[0]) == "my own file, not from the torrent", "a file that is not its own is not written over");
    check(field(id, "path") == (to / "game (1)").string(), "it goes beside it, with another name");
    check(slurp(to / "game (1)/a.pkg") == slurp(g_src / NAMES[0]), "byte for byte");
    tor_remove(id, 1);
    check(until([&] { return !fs::exists(to / "game (1)"); }), "removed with its files");
    check(fs::exists(to / NAMES[0]), "the other one is still there");
}

static void test_tor_check_damaged_piece_is_fetched_again(void)
{
    fs::path to = g_root / "damaged";
    auto first = std::make_unique<other_t>(GIVER, g_game, g_src);
    int id = add_all(g_game, to);
    until([&] { return field(id, "state") == "seeding"; }, [&] { first->meet(); });
    first.reset(); /* it knows us as a seed, and seeds do not call each other */
    other_t giver(TAKER, g_game, g_src);
    {
        std::fstream f(to / NAMES[0], std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(300000);
        f << "damage";
    }
    check(!same(to, NAMES[0]), "the file is damaged");
    check(tor_check(id) == 1, "a check is asked for");
    check(until([&] { return field(id, "state") == "seeding" && same(to, NAMES[0]); }, [&] { giver.meet(); }), "the damaged piece is found and fetched again");
    tor_remove(id, 1);
    until([&] { return field(id, "state") == "gone"; });
}

static void test_tor_download_hostile_names_stay_in_the_folder(void)
{
    /* arrange: a torrent with bad names and a link, as a stranger could make it */
    std::string data = noise(150000, 5);
    lt::entry info;
    std::string pieces;
    for (size_t at = 0; at < data.size(); at += 65536) {
        std::string p = data.substr(at, 65536);
        pieces += lt::hasher(p).final().to_string();
    }
    auto file = [](std::vector<std::string> path, long long n) {
        lt::entry e;
        e["length"] = n;
        for (auto &x : path) e["path"].list().push_back(lt::entry(x));
        return e;
    };
    info["name"] = "bad: name?";
    info["piece length"] = 65536;
    info["pieces"] = pieces;
    info["files"].list().push_back(file({"..", "..", "escape.bin"}, 50000));
    info["files"].list().push_back(file({"a<b>.bin"}, 50000));
    info["files"].list().push_back(file({"A<B>.bin"}, 50000));
    lt::entry link = file({"link"}, 0);
    link["attr"] = "l";
    link["symlink path"].list().push_back(lt::entry("a<b>.bin"));
    info["files"].list().push_back(link);
    lt::entry top;
    top["info"] = info;
    std::vector<char> torrent;
    lt::bencode(std::back_inserter(torrent), top);
    /* the giver keeps them under safe names */
    fs::path src = g_root / "hostile-src", to = g_root / "hostile";
    put(src / "0", data.substr(0, 50000));
    put(src / "1", data.substr(50000, 50000));
    put(src / "2", data.substr(100000));
    auto p = lt::load_torrent_buffer(torrent);
    p.save_path = src.string();
    for (int i = 0; i < 3; i++) p.renamed_files[lt::file_index_t(i)] = std::to_string(i);
    sp s;
    s.set_str(sp::listen_interfaces, "127.0.0.1:" + std::to_string(GIVER));
    for (int b : {sp::enable_dht, sp::enable_lsd, sp::enable_upnp, sp::enable_natpmp}) s.set_bool(b, false);
    lt::session giver{lt::session_params(s)};
    auto h = giver.add_torrent(p);
    /* act */
    int id = add_all(torrent, to);
    bool ok = until([&] { return field(id, "state") == "seeding"; }, [&] { h.connect_peer({lt::make_address("127.0.0.1"), (unsigned short)OURS}); });
    /* assert */
    check(ok, "it completes");
    int files = 0, odd = 0;
    for (auto &e : fs::recursive_directory_iterator(to)) {
        files += e.is_regular_file();
        odd += e.is_symlink() || !fs_name_ok(e.path().filename().c_str());
    }
    check(files == 3 && odd == 0, "three files, with names every drive takes, and no link");
    check(!fs::exists(g_root / "escape.bin") && !fs::exists(g_root.parent_path() / "escape.bin"), "nothing got out of the folder");
    check(slurp(to / "bad_ name_/a_b_.bin") == data.substr(50000, 50000), "names that differ only in case do not write over each other");
    tor_remove(id, 1);
    until([&] { return field(id, "state") == "gone"; });
}

/* Reads n bytes at off as the package's reader does. waits is how long they may take. */
static std::string read_back(std::string const &hash, int file, long long off, size_t n, other_t *giver, int waits)
{
    struct ctx_t { other_t *giver; long long until; } ctx = {giver, now_ms() + waits};
    std::string out;
    while (out.size() < n) {
        char buf[100000];
        size_t k = std::min(sizeof(buf), n - out.size());
        int got = tor_read(hash.c_str(), file, off + (long long)out.size(), buf, k, (long long)(n - out.size()), [](void *p) {
            auto *c = (ctx_t *)p;
            return now_ms() > c->until ? 1 : 0;
        }, &ctx);
        if (got <= 0) break;
        out.append(buf, (size_t)got);
    }
    return out;
}

static void test_tor_read_package_is_given_while_it_arrives(void)
{
    /* arrange: a slow giver, and a package that is neither the first file nor at the start of a piece */
    fs::path to = g_root / "live", src = g_root / "live-src";
    std::string pkg = noise((20 << 20) + 12345, 21), before = noise((6 << 20) + 777, 22);
    put(src / "set/a.bin", before);
    put(src / "set/b.pkg", pkg);
    put(src / "set/c.bin", noise(6 << 20, 23));
    auto torrent = make_torrent(src / "set");
    std::string hash = lt::aux::to_hex(lt::load_torrent_buffer(torrent).info_hashes.get_best());
    other_t giver(GIVER, torrent, src, 5 << 20);
    char err[200] = "";
    fs::create_directories(to);
    int id = tor_add_data(torrent.data(), torrent.size(), to.c_str(), err, sizeof(err));
    std::vector<int> all = indexes(id, {});
    int file = indexes(id, {"set/b.pkg"}).at(0), other = indexes(id, {"set/a.bin"}).at(0);
    tor_stream_t s;
    /* act and assert: what cannot be */
    check(!tor_start(id, all.data(), (int)all.size(), to.c_str(), other, 1, err, sizeof(err)) && strstr(err, "cannot be installed"), "only a package can be");
    setenv("PS5DM_IN_ORDER", "1", 1);
    check(!tor_start(id, all.data(), (int)all.size(), to.c_str(), file, 1, err, sizeof(err)) && strstr(err, "this drive"), "not on a drive that fills holes with zeros");
    unsetenv("PS5DM_IN_ORDER");
    check(tor_start(id, all.data(), (int)all.size(), to.c_str(), file, 1, err, sizeof(err)) == 1, "it starts");
    check(tor_stream_at(0, &s) && s.id == id && s.file == file && s.hash == hash && s.size == (long long)pkg.size() && !s.handed && !tor_stream_at(1, &s), "and is listed");
    check(until([&] { return field(id, "peers") != "0"; }, [&] { giver.meet(); }), "somebody gives it");
    /* the end first, as the installer asks */
    std::string end = read_back(hash, file, (long long)pkg.size() - 65536, 65536, &giver, 20000);
    long long done = atoll(field(id, "done").c_str());
    check(end == pkg.substr(pkg.size() - 65536), "the end comes when it is asked for");
    check(done < (long long)pkg.size() / 2, "long before the rest");
    /* two readers side by side, as the installer has */
    std::string even, odd;
    std::thread one([&] { for (size_t at = 0; at < pkg.size(); at += 8 << 20) even += read_back(hash, file, (long long)at, std::min<size_t>(4 << 20, pkg.size() - at), &giver, 60000); });
    for (size_t at = 4 << 20; at < pkg.size(); at += 8 << 20) odd += read_back(hash, file, (long long)at, std::min<size_t>(4 << 20, pkg.size() - at), &giver, 60000);
    one.join();
    std::string even_want, odd_want;
    for (size_t at = 0; at < pkg.size(); at += 8 << 20) even_want += pkg.substr(at, 4 << 20);
    for (size_t at = 4 << 20; at < pkg.size(); at += 8 << 20) odd_want += pkg.substr(at, 4 << 20);
    check(even == even_want && odd == odd_want, "every byte is right, though it was not whole yet");
    check(field(id, "state") == "downloading", "the other files still arrive");
    check(tor_stream_at(0, &s) && s.ready == s.size, "the package came before them");
    tor_stream_handed(hash.c_str(), "");
    tor_stop();
    start_ours();
    check(tor_stream_at(0, &s) && s.handed && s.file == file, "after a restart it is still known");
    check(until([&] { return field(id, "state") == "seeding"; }, [&] { giver.meet(); }), "it completes and seeds");
    check(read_back(hash, file, 1000, 300000, &giver, 5000) == pkg.substr(1000, 300000), "finished, it is read from the drive");
    check(slurp(to / "set/b.pkg") == pkg && slurp(to / "set/a.bin") == before, "byte for byte");
    char b[8];
    check(tor_read(hash.c_str(), other, 0, b, sizeof(b), 1, NULL, NULL) == -1, "another file is not given");
    tor_remove(id, 1);
    check(tor_read(hash.c_str(), file, 0, b, sizeof(b), 1, NULL, NULL) == -1 && !tor_stream_at(0, &s), "off the list, a reader is let go");
    until([&] { return field(id, "state") == "gone"; });
}

/* The one who has everything hangs up in the middle: the reader waits, and goes on when somebody else comes */
static void test_tor_read_giver_leaves_and_another_comes(void)
{
    /* arrange */
    fs::path to = g_root / "live2";
    std::string pkg = noise(16 << 20, 31);
    put(g_root / "live2-src/x.pkg", pkg);
    auto torrent = make_torrent(g_root / "live2-src/x.pkg");
    std::string hash = lt::aux::to_hex(lt::load_torrent_buffer(torrent).info_hashes.get_best()), got;
    auto first = std::make_unique<other_t>(GIVER, torrent, g_root / "live2-src", 4 << 20);
    int id = add_all(torrent, to, {}, 0);
    until([&] { return atoll(field(id, "done").c_str()) > (2 << 20); }, [&] { first->meet(); });
    /* act */
    std::thread reader([&] { got = read_back(hash, 0, 0, pkg.size(), nullptr, 60000); });
    first.reset();
    sleep_ms(6500); /* past the time when a piece is asked for with urgency */
    bool waited = field(id, "state") == "downloading";
    other_t second(TAKER, torrent, g_root / "live2-src");
    until([&] { return field(id, "state") == "seeding"; }, [&] { second.meet(); });
    reader.join();
    /* assert */
    check(waited, "with nobody to give it, it waits");
    check(got == pkg, "and goes on byte for byte");
    tor_remove(id, 1);
    until([&] { return field(id, "state") == "gone"; });
}

/* Several readers wait for the start while people with only parts of the torrent give it too. libtorrent left out the pieces
 * they wait for (5. in tools/patch_libtorrent.py), and everything else came first. */
static void test_tor_read_with_people_who_have_parts_the_start_comes_first(void)
{
    /* arrange */
    fs::path to = g_root / "live3", src = g_root / "live3-src";
    std::string pkg = noise(96 << 20, 41);
    put(src / "x.pkg", pkg);
    auto torrent = make_torrent(src / "x.pkg");
    std::string hash = lt::aux::to_hex(lt::load_torrent_buffer(torrent).info_hashes.get_best());
    const size_t start = 24 << 20, part = 2 << 20;
    other_t giver(GIVER, torrent, src, 6 << 20);
    std::vector<std::unique_ptr<other_t>> parts;
    for (int i = 0; i < 6; i++) parts.push_back(std::make_unique<other_t>(TAKER + 1 + i, torrent, src, 700 << 10, 40));
    int id = add_all(torrent, to, {}, 0);
    check(until([&] { return field(id, "peers") == "7"; }, [&] { giver.meet(); for (auto &o : parts) o->meet(); }), "all of them give it");
    /* act */
    std::atomic<size_t> next{0}, right{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 6; i++)
        readers.emplace_back([&] { for (size_t at; (at = next.fetch_add(part)) < start;) right += read_back(hash, 0, (long long)at, part, nullptr, 60000) == pkg.substr(at, part); });
    for (auto &r : readers) r.join();
    long long here = atoll(field(id, "done").c_str());
    printf("  %lld MB here when the first %zu were read\n", here >> 20, start >> 20);
    /* assert */
    check(right == start / part, "the start is right");
    check(here < (long long)(start + (40 << 20)), "and did not wait for the rest");
    tor_remove(id, 1);
    until([&] { return field(id, "state") == "gone"; });
}

/* A package that is not kept, between two other files, with small units instead of 1 GB */
struct passing_t {
    fs::path to, src;
    std::string pkg, before, after, hash;
    std::vector<char> torrent;
    int id = 0, file = 0;
    /* v1: the old kind of torrent, where a piece can hold the end of a file and the start of the next */
    explicit passing_t(const char *name, bool v1, const char *unit = "8") : to(g_root / name), src(g_root / (std::string(name) + "-src"))
    {
        tor_stop();
        setenv("PS5DM_TOR_UNIT", unit, 1);
        start_ours();
        pkg = noise((96 << 20) + 12345, 41);
        before = noise((3 << 20) + 777, 42);
        after = noise((2 << 20) + 5, 43);
        put(src / "set/a.bin", before);
        put(src / "set/b.pkg", pkg);
        put(src / "set/c.bin", after);
        torrent = make_torrent(src / "set", v1 ? lt::create_torrent::v1_only : lt::create_flags_t{});
        hash = lt::aux::to_hex(lt::load_torrent_buffer(torrent).info_hashes.get_best());
    }
    void start()
    {
        char err[200] = "";
        fs::create_directories(to);
        id = tor_add_data(torrent.data(), torrent.size(), to.c_str(), err, sizeof(err));
        std::vector<int> all = indexes(id, {});
        file = indexes(id, {"set/b.pkg"}).at(0);
        check(tor_start(id, all.data(), (int)all.size(), to.c_str(), file, 0, err, sizeof(err)) == 1, "it starts");
    }
    fs::path parts() const { return to / ("." + hash + ".parts"); }
    long long room() const
    {
        struct stat st;
        return stat(parts().c_str(), &st) == 0 ? (long long)st.st_blocks * 512 : 0;
    }
    /* Everything in the folder that is not one of the other two files */
    int odd() const
    {
        int n = 0;
        for (auto &e : fs::recursive_directory_iterator(to)) n += e.is_regular_file() && e.path().filename() != "a.bin" && e.path().filename() != "c.bin";
        return n;
    }
};

static void test_tor_pass_package_goes_through_and_nothing_stays(void)
{
    /* arrange */
    /* The window moves once a second, so a second of download has to be small beside a unit: on the PS5 it is a fortieth */
    passing_t p("pass", true, "16");
    long long size = (long long)p.pkg.size(), most = 0;
    other_t giver(GIVER, p.torrent, p.src, 16 << 20), taker(TAKER, p.torrent, g_root / "pass-taker");
    taker.h.set_download_limit(200 << 10);
    p.start();
    tor_stream_t s;
    check(tor_stream_at(0, &s) && !s.keep && !s.over, "it is known not to be kept");
    check(until([&] { return field(p.id, "peers") != "0"; }, [&] { giver.meet(); }), "somebody gives it");
    until([&] { return field(p.id, "peers") == "2"; }, [&] { taker.meet(); }, 10);
    long long met = giver.met;
    sleep_ms(4000); /* with nothing read, what is ahead fills up */
    check(p.room() > (16 << 20) && p.room() <= (36 << 20), "nobody reads: it does not run ahead");
    /* act: the end, then forward with two readers */
    check(read_back(p.hash, p.file, size - 65536, 65536, &giver, 20000) == p.pkg.substr(p.pkg.size() - 65536), "the end comes when it is asked for");
    tor_stream_handed(p.hash.c_str(), "");
    const size_t part = 1 << 20;
    std::string got[2];
    std::thread readers[2];
    for (size_t k = 0; k < 2; k++)
        readers[k] = std::thread([&, k] { for (size_t at = k * part; at < p.pkg.size(); at += 2 * part) got[k] += read_back(p.hash, p.file, (long long)at, std::min(part, p.pkg.size() - at), nullptr, 60000); });
    std::atomic<bool> reading{true};
    std::thread meter([&] { while (reading) { most = std::max(most, p.room()); sleep_ms(20); } });
    for (auto &r : readers) r.join();
    /* assert */
    std::string want[2];
    for (size_t at = 0; at < p.pkg.size(); at += part) want[at / part % 2] += p.pkg.substr(at, part);
    check(got[0] == want[0] && got[1] == want[1], "every byte is right");
    /* act: a part that left the drive is asked for again */
    long long given = giver.h.status().total_payload_upload;
    bool told = until([&] {
        std::vector<lt::peer_info> v;
        taker.h.get_peer_info(v);
        return !v.empty() && v[0].pieces.size() > 0 && !v[0].pieces[lt::piece_index_t(160)];
    }, nullptr, 15);
    std::string again = read_back(p.hash, p.file, 6 << 20, 3 << 20, &giver, 30000);
    reading = false;
    meter.join();
    printf("  %lld KB on the drive at most, for a package of %lld KB\n", most >> 10, size >> 10);
    /* assert */
    check(told, "who is connected is told that a piece left");
    check(again == p.pkg.substr(6 << 20, 3 << 20), "what left comes again, right");
    check(giver.h.status().total_payload_upload - given >= (2 << 20), "from the others, not from the drive");
    check(giver.met == met, "and who gives it was never hung up on");
    check(most > 0 && most <= (80 << 20), "it never took more than its room");
    check(field(p.id, "state") == "downloading" && field(p.id, "pkg").empty(), "it is not over while the PS5 does not say so");
    check(!fs::exists(p.to / "set/b.pkg"), "and the package was never a file");
    /* act: the PS5 is done with it */
    check(until([&] { tor_stream_ended(p.hash.c_str(), 1); return field(p.id, "state") == "finished"; }, [&] { giver.meet(); }), "installed, it ends");
    check(field(p.id, "why") == "installed" && field(p.id, "done") == field(p.id, "size"), "and says why");
    check(until([&] { return p.odd() == 0; }, nullptr, 5), "nothing of the package is left");
    check(slurp(p.to / "set/a.bin") == p.before && slurp(p.to / "set/c.bin") == p.after, "the other files are whole");
    char b[8];
    check(tor_stream_at(0, &s) && s.over && tor_read(p.hash.c_str(), p.file, 0, b, sizeof(b), 1, NULL, NULL) == -1, "nothing more is read from it");
    check(!tor_seed(p.id, 1, TOR_GOAL_FOREVER) && !tor_check(p.id), "it cannot be seeded or checked");
    tor_remove(p.id, 1);
    check(until([&] { return field(p.id, "state") == "gone" && fs::is_empty(p.to); }), "removed with its files, the folder is empty");
}

static void test_tor_pass_stops_in_the_middle_leave_nothing(void)
{
    /* arrange: a file with the package's name is there already, and it is somebody else's */
    passing_t p("mid", false);
    other_t giver(GIVER, p.torrent, p.src, 25 << 20);
    put(p.to / "set/b.pkg", "mine");
    p.start();
    check(field(p.id, "path") != (p.to / "set").string(), "it goes beside what was there");
    auto meet = [&] { return until([&] { return field(p.id, "peers") != "0"; }, [&] { giver.meet(); }); };
    auto read = [&](size_t at, size_t n) { return meet() && read_back(p.hash, p.file, (long long)at, n, &giver, 30000) == p.pkg.substr(at, n); };
    check(read(0, 14 << 20), "a part of it is read");
    tor_stream_handed(p.hash.c_str(), "");
    /* act and assert: what is on the drive goes bad before it is read */
    check(until([&] { return p.room() > (12 << 20); }, nullptr, 10), "some of it is on the drive");
    sleep_ms(500);
    {
        std::fstream f(p.parts(), std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(64 << 10);
        std::string junk = noise((size_t)fs::file_size(p.parts()) - (64 << 10), 44);
        f.write(junk.data(), (long)junk.size());
    }
    check(read(14 << 20, 2 << 20), "a wrong byte is never given");
    check(slurp(g_root / "log.txt").find("came back wrong") != std::string::npos, "the piece is downloaded again");
    /* paused */
    tor_pause(p.id);
    check(until([&] { return field(p.id, "sub") == "paused" && p.odd() == 1 && tor_busy_path(p.to.c_str()) == 0; }), "paused, nothing of it stays");
    /* the console is turned off in the middle: the file libtorrent used is still there */
    put(p.parts(), "left behind");
    tor_stop();
    start_ours();
    check(!fs::exists(p.parts()), "what a console turned off left is deleted");
    tor_resume(p.id);
    check(atoll(field(p.id, "done").c_str()) >= (15 << 20), "what was read counts as passed");
    check(read(16 << 20, 4 << 20), "it goes on from where it was");
    /* closed in the middle */
    tor_stop();
    check(p.odd() == 1, "closed, nothing of it stays");
    start_ours();
    check(read(20 << 20, 4 << 20), "and it goes on");
    /* the installation fails */
    tor_stream_ended(p.hash.c_str(), 0);
    check(field(p.id, "state") == "failed" && field(p.id, "error") == "the PS5 did not install the package", "a failed installation is said");
    check(until([&] { return p.odd() == 1 && field(p.id, "peers") == "0"; }) && atoll(field(p.id, "done").c_str()) < (6 << 20), "nothing of it stays, and it does not count as here");
    tor_stream_t s;
    check(tor_stream_at(0, &s) && s.over && !s.handed, "the PS5 gets nothing more");
    /* tried again, and removed in the middle */
    tor_resume(p.id);
    check(read(0, 8 << 20) && p.room() > 0, "another try starts from the beginning");
    tor_remove(p.id, 1);
    check(until([&] { return field(p.id, "state") == "gone" && p.odd() == 1; }), "removed in the middle, nothing of it stays");
    check(slurp(p.to / "set/b.pkg") == "mine" && std::distance(fs::directory_iterator(p.to), {}) == 1, "and what was there is as it was");
}

/* Several readers wait for the start while people with only parts of the torrent give it too. libtorrent then forgets the
 * pieces with its top priority (by_order() in torrent.cpp), and everything else would come first. */
static void test_tor_pass_with_people_who_have_parts_the_start_comes_first(void)
{
    /* arrange: a package that is wanted whole, so nothing but the order brings its start */
    passing_t p("crowd", true, "64");
    const size_t start = 24 << 20, part = 2 << 20;
    other_t giver(GIVER, p.torrent, p.src, 6 << 20);
    std::vector<std::unique_ptr<other_t>> parts;
    for (int i = 0; i < 6; i++) parts.push_back(std::make_unique<other_t>(TAKER + 1 + i, p.torrent, p.src, 700 << 10, 40));
    p.start();
    check(until([&] { return field(p.id, "peers") == "7"; }, [&] { giver.meet(); for (auto &o : parts) o->meet(); }), "all of them give it");
    /* act */
    std::atomic<size_t> next{0}, right{0};
    std::vector<std::thread> readers;
    for (int i = 0; i < 6; i++)
        readers.emplace_back([&] { for (size_t at; (at = next.fetch_add(part)) < start;) right += read_back(p.hash, p.file, (long long)at, part, nullptr, 60000) == p.pkg.substr(at, part); });
    for (auto &r : readers) r.join();
    long long here = atoll(field(p.id, "done").c_str());
    printf("  %lld MB here when the first %zu were read\n", here >> 20, start >> 20);
    /* assert */
    check(right == start / part, "the start is right");
    check(here < (long long)(start + (40 << 20)), "and did not wait for the rest");
}

static void test_tor_extra_packages_list_and_cleanup(void)
{
    /* arrange: a torrent with a streamed main package and two DLC packages in DLC/ */
    fs::path src = g_root / "ex-src", to = g_root / "ex-to";
    fs::create_directories(to);
    std::string main_pkg = noise(2 << 20, 71), d1 = noise(100000, 72), d2 = noise(120000, 73);
    put(src / "set/game.pkg", main_pkg);
    put(src / "set/DLC/dlc1.pkg", d1);
    put(src / "set/DLC/dlc2.pkg", d2);
    std::vector<char> torrent = make_torrent(src / "set", lt::create_torrent::v1_only);
    std::string hash = lt::aux::to_hex(lt::load_torrent_buffer(torrent).info_hashes.get_best());
    other_t giver(GIVER, torrent, src, 25 << 20);
    char err[200] = "";
    int id = tor_add_data(torrent.data(), torrent.size(), to.c_str(), err, sizeof(err));
    std::vector<int> all = indexes(id, {});
    int f_game = indexes(id, {"set/game.pkg"}).at(0);
    int f_d1 = indexes(id, {"set/DLC/dlc1.pkg"}).at(0);
    int f_d2 = indexes(id, {"set/DLC/dlc2.pkg"}).at(0);
    check(id > 0 && f_game >= 0 && f_d1 >= 0 && f_d2 >= 0, "multi-pkg torrent added");
    check(tor_start(id, all.data(), (int)all.size(), to.c_str(), f_game, 0, err, sizeof(err)) == 1, "started without keeping main pkg");
    tor_extra_t e;
    check(tor_extra_next(hash.c_str(), -1, 0, &e) == 0, "extras are not ready while downloading");
    check(tor_extra_next(hash.c_str(), -1, 1, &e) == 1 && !e.gone && e.state == TOR_EXTRA_NONE, "all=1 lists extras while downloading");

    /* act: install main package and finish the two DLCs */
    check(until([&] { return field(id, "peers") != "0" || field(id, "done") == field(id, "size"); }, [&] { giver.meet(); }), "giver connects");
    check(read_back(hash, f_game, 0, 64 << 10, &giver, 20000) == main_pkg.substr(0, 64 << 10), "main start read");
    tor_stream_handed(hash.c_str(), "");
    check(until([&] { tor_stream_ended(hash.c_str(), 1); return field(id, "state") == "finished"; }, [&] { giver.meet(); }), "torrent finishes after main installed and DLCs fetched");
    check(fs::exists(to / "set/DLC/dlc1.pkg") && fs::exists(to / "set/DLC/dlc2.pkg"), "both DLC files exist on disk");
    std::string sj = state_json();
    check(sj.find("dlc1.pkg") != std::string::npos && sj.find("dlc2.pkg") != std::string::npos && sj.find("\"pkgs\":[") != std::string::npos, "state json lists all extra pkgs");

    /* assert: tor_extra_next enumerates both */
    check(tor_extra_next(hash.c_str(), -1, 0, &e) == 1 && !e.keep && !e.queued, "first extra returned");
    int first = e.file;
    check(tor_extra_next(hash.c_str(), first, 0, &e) == 1 && !e.keep && !e.queued, "second extra returned");
    int second = e.file;
    check(tor_extra_next(hash.c_str(), second, 0, &e) == 0, "no more extras");

    /* queued state hides from pkgs list and survives restart */
    tor_extra_state(hash.c_str(), first, TOR_EXTRA_QUEUED, 0);
    std::string first_name = first == f_d1 ? "dlc1.pkg" : "dlc2.pkg";
    std::string second_name = second == f_d1 ? "dlc1.pkg" : "dlc2.pkg";
    sj = state_json();
    check(sj.find(first_name) == std::string::npos && sj.find(second_name) != std::string::npos, "queued extra is omitted from pkgs list");
    tor_stop();
    start_ours();
    check(tor_extra_next(hash.c_str(), -1, 0, &e) == 1 && e.file == first && e.queued == 1, "queued extra state persists across restart");

    /* removing both cleans files, empty DLC/ folder, and clears torrent path */
    tor_extra_state(hash.c_str(), first, TOR_EXTRA_DONE, 1);
    check(!fs::exists(to / "set/DLC" / first_name) && fs::exists(to / "set/DLC" / second_name), "first extra removed, second stays");
    tor_extra_state(hash.c_str(), second, TOR_EXTRA_DONE, 1);
    check(!fs::exists(to / "set/DLC" / second_name) && !fs::exists(to / "set/DLC"), "second extra and empty DLC folder removed");
    check(field(id, "path").empty(), "torrent path clears when nothing remains");
    tor_stop();
    start_ours();
    check(tor_extra_next(hash.c_str(), -1, 0, &e) == 0 && field(id, "path").empty(), "done and gone state persist across restart");
    check(tor_extra_next(hash.c_str(), -1, 1, &e) == 1 && e.gone == 1 && e.state == TOR_EXTRA_DONE, "all=1 still lists removed extras");
}

static void test_tor_pass_room_is_for_what_passes(void)
{
    /* arrange: a package larger than the drive */
    passing_t p("room", true);
    long long size = ((long long)fs::space(g_root).available >> 26 << 26) + (64LL << 26);
    std::vector<lt::create_file_entry> files;
    files.emplace_back("huge.pkg", size);
    lt::create_torrent ct(files, 64 << 20, lt::create_torrent::v1_only);
    for (lt::piece_index_t i : ct.piece_range()) ct.set_hash(i, lt::sha1_hash("aaaaaaaaaaaaaaaaaaaa"));
    std::vector<char> t = ct.generate_buf();
    char err[200] = "";
    int first = 0, id = tor_add_data(t.data(), t.size(), g_root.c_str(), err, sizeof(err));
    /* act and assert */
    check(!tor_start(id, &first, 1, g_root.c_str(), 0, 1, err, sizeof(err)) && strstr(err, "not enough space"), "kept, it does not fit");
    check(tor_start(id, &first, 1, g_root.c_str(), 0, 0, err, sizeof(err)) == 1, "not kept, it needs little room");
    tor_remove(id, 1);
    until([&] { return field(id, "state") == "gone"; });
}

static void test_tor_start_slow_peer_does_not_hold_up_ready(void)
{
    const size_t size = 24 << 20;
    const long long want_ready = 1 << 20;
    fs::path src = g_root / "start-src";
    put(src / "game/game.pkg", noise(size, 91));
    lt::create_torrent ct(lt::list_files((src / "game").string()), 256 * 1024, lt::create_torrent::v1_only);
    lt::set_piece_hashes(ct, src.string());
    std::vector<char> torrent = ct.generate_buf();

    for (int keep : {1, 0}) {
        fs::path to = g_root / (keep ? "start-keep" : "start-pass");
        size_t log_pos = fs::exists(g_root / "log.txt") ? (size_t)fs::file_size(g_root / "log.txt") : 0;
        other_t slow(TAKER + 1 + keep * 2, torrent, src, 512);
        char err[200] = "";
        fs::create_directories(to);
        int id = tor_add_data(torrent.data(), torrent.size(), to.c_str(), err, sizeof(err));
        check(id > 0, "slow-start torrent added");
        std::vector<int> f_pkg_v = indexes(id, {"game/game.pkg"});
        check(f_pkg_v.size() == 1, "found game/game.pkg index");
        int f_pkg = f_pkg_v.at(0);
        check(tor_start(id, &f_pkg, 1, to.c_str(), f_pkg, keep, err, sizeof(err)) == 1, "slow-start torrent started");
        check(until([&] { return field(id, "peers") == "1"; }, [&] { slow.meet(); }), "slow peer connects first");
        sleep_ms(1500);
        /* 2 MB/s takes ~12 s for 24 MB, so end-game mode cannot unblock piece 0 before the 5 s deadline fires */
        other_t fast(TAKER + 2 + keep * 2, torrent, src, 2 << 20);
        long long t0 = now_ms();
        tor_stream_t s{};
        bool ok = until([&] { return tor_stream_at(0, &s) && s.ready >= want_ready; }, [&] { fast.meet(); slow.meet(); }, 15);
        long long took = now_ms() - t0;
        printf("  keep=%d: ready=%lld/%zu in %lld ms\n", keep, s.ready, size, took);
        check(ok, keep ? "keep=1: ready unblocks despite slow peer" : "keep=0: ready unblocks despite slow peer");
        std::string log = slurp(g_root / "log.txt");
        check(log.find("held up at start, asking others", log_pos) != std::string::npos,
              keep ? "keep=1: logged asking others at start" : "keep=0: logged asking others at start");
        tor_remove(id, 1);
        check(until([&] { return field(id, "state") == "gone"; }), "slow-start torrent removed");
    }
}

typedef struct {
    const char *name;
    void (*fn)(void);
} case_t;

static const case_t CASES[] = {
    {"notice", test_tor_add_before_the_notice_is_refused},
    {"broken", test_tor_add_broken_torrents_are_refused},
    {"left_out", test_tor_download_one_file_left_out_arrives_whole},
    {"magnet", test_tor_magnet_details_come_before_the_choice},
    {"restart", test_tor_restart_paused_download_goes_on},
    {"restart_usb", test_tor_restart_drive_without_sparse_files_goes_on},
    {"seed", test_tor_seed_gives_moves_and_stops},
    {"gone", test_tor_seed_files_gone_between_runs_does_not_download},
    {"foreign", test_tor_start_foreign_file_with_its_name_is_left_alone},
    {"check", test_tor_check_damaged_piece_is_fetched_again},
    {"hostile", test_tor_download_hostile_names_stay_in_the_folder},
    {"live", test_tor_read_package_is_given_while_it_arrives},
    {"live_lost", test_tor_read_giver_leaves_and_another_comes},
    {"live_crowd", test_tor_read_with_people_who_have_parts_the_start_comes_first},
    {"live_start", test_tor_start_slow_peer_does_not_hold_up_ready},
    {"pass", test_tor_pass_package_goes_through_and_nothing_stays},
    {"pass_mid", test_tor_pass_stops_in_the_middle_leave_nothing},
    {"pass_room", test_tor_pass_room_is_for_what_passes},
    {"pass_crowd", test_tor_pass_with_people_who_have_parts_the_start_comes_first},
    {"extras", test_tor_extra_packages_list_and_cleanup},
};
#define NCASES (sizeof(CASES) / sizeof(CASES[0]))

static void run_case(size_t n)
{
    char tmp[] = "/tmp/psdm-tor-XXXXXX";
    long long t0 = now_ms();
    GIVER += (int)n * 10;
    OURS += (int)n * 10;
    TAKER += (int)n * 10;
    g_root = fs::canonical(mkdtemp(tmp));
    const char *roots[] = {g_root.c_str()};
    fs_set_roots(roots, 1);
    fs::create_directories(g_root / "state");
    log_init((g_root / "log.txt").c_str());
    setenv("PS5DM_TOR_LOCAL", std::to_string(OURS).c_str(), 1);
    settings_init((g_root / "state").c_str());
    g_src = g_root / "src";
    put(g_src / NAMES[0], noise(3000001, 1));
    put(g_src / NAMES[1], "read me");
    put(g_src / NAMES[2], noise(5000000, 2));
    g_game = make_torrent(g_src / "game");
    if (n) start_ours();
    CASES[n].fn();
    tor_stop();
    printf("test_torrent %s: %d checks, %d failures, %lld ms\n", CASES[n].name, g_checks, g_failures, now_ms() - t0);
    log_close();
    fs::remove_all(g_root);
}

/* With a name, that case alone. Without, all of them side by side, each in its own process. */
int main(int argc, char **argv)
{
    if (argc > 1) {
        for (size_t i = 0; i < NCASES; i++)
            if (!strcmp(argv[1], CASES[i].name)) run_case(i);
        return g_failures != 0 || g_checks == 0;
    }
    std::vector<FILE *> runs;
    int bad = 0;
    for (auto &c : CASES) runs.push_back(popen((std::string(argv[0]) + " " + c.name + " 2>&1").c_str(), "r"));
    for (FILE *f : runs) {
        char line[4096];
        while (f && fgets(line, sizeof(line), f)) fputs(line, stdout);
        bad += !f || pclose(f) != 0;
    }
    printf("test_torrent: %zu groups of checks, %d failures\n", NCASES, bad);
    return bad != 0;
}
