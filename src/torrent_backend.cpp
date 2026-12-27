#include "torrent.h"
#include "version.h"

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/alert.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/span.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>

#include <array>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace lt = libtorrent;

namespace {

struct torrent_slot_t {
    bool used = false;
    bool paused = false;
    bool done = false;
    int id = 0;
    std::string dir;
    std::string name;
    std::string error;
    lt::torrent_handle handle;
};

std::array<torrent_slot_t, TORRENT_MAX_JOBS> g_slots;
std::unique_ptr<lt::session> g_session;
std::mutex g_lock;

void safe_copy(char *out, size_t n, std::string const& value)
{
    if (n) std::snprintf(out, n, "%s", value.c_str());
}

torrent_slot_t *find_id(int id)
{
    for (auto& slot : g_slots)
        if (slot.used && slot.id == id) return &slot;
    return nullptr;
}

torrent_slot_t *free_slot()
{
    for (auto& slot : g_slots)
        if (!slot.used) return &slot;
    return nullptr;
}

torrent_slot_t *find_handle(lt::torrent_handle const& handle)
{
    for (auto& slot : g_slots)
        if (slot.used && slot.handle.is_valid() && slot.handle == handle) return &slot;
    return nullptr;
}

void pump_alerts()
{
    if (!g_session) return;
    std::vector<lt::alert*> alerts;
    g_session->pop_alerts(&alerts);
    for (lt::alert const *alert : alerts) {
        if (auto const *a = lt::alert_cast<lt::torrent_error_alert>(alert)) {
            if (auto *slot = find_handle(a->handle)) slot->error = a->error.message();
        } else if (auto const *a = lt::alert_cast<lt::torrent_finished_alert>(alert)) {
            if (auto *slot = find_handle(a->handle)) {
                slot->done = true;
                try { slot->handle.pause(); } catch (...) {}
            }
        }
    }
}

int add(int id, lt::add_torrent_params params, const char *dir, char *err, size_t errn)
{
    if (!g_session) {
        std::snprintf(err, errn, "the BitTorrent session is not available");
        return 0;
    }
    torrent_slot_t *slot = free_slot();
    if (!slot) {
        std::snprintf(err, errn, "the torrent queue is full");
        return 0;
    }
    params.save_path = dir;
    params.storage_mode = lt::storage_mode_allocate;
    params.flags |= lt::torrent_flags::auto_managed;
    params.flags &= ~lt::torrent_flags::paused;
    lt::error_code ec;
    try {
        lt::torrent_handle handle = g_session->add_torrent(std::move(params), ec);
        if (ec || !handle.is_valid()) {
            std::snprintf(err, errn, "libtorrent could not add this torrent: %s", ec ? ec.message().c_str() : "invalid handle");
            return 0;
        }
        *slot = torrent_slot_t{};
        slot->used = true;
        slot->id = id;
        slot->dir = dir;
        slot->handle = handle;
        lt::torrent_status status = handle.status();
        slot->name = status.name;
        if (slot->name.empty()) slot->name = "Torrent";
        handle.set_max_connections(128);
        return 1;
    } catch (std::exception const& e) {
        std::snprintf(err, errn, "libtorrent could not add this torrent: %s", e.what());
        return 0;
    }
}

} // namespace

extern "C" int torrent_backend_init(void)
{
    std::lock_guard<std::mutex> guard(g_lock);
    for (auto& slot : g_slots) slot = torrent_slot_t{};
    try {
        lt::settings_pack settings;
        settings.set_str(lt::settings_pack::user_agent, "PS5DownloadManager/" PSDM_VERSION);
        settings.set_str(lt::settings_pack::listen_interfaces, "0.0.0.0:0");
        settings.set_bool(lt::settings_pack::enable_dht, true);
        settings.set_bool(lt::settings_pack::enable_lsd, true);
        settings.set_bool(lt::settings_pack::enable_outgoing_utp, true);
        settings.set_bool(lt::settings_pack::enable_incoming_utp, true);
        settings.set_bool(lt::settings_pack::enable_upnp, false);
        settings.set_bool(lt::settings_pack::enable_natpmp, false);
        settings.set_bool(lt::settings_pack::announce_to_all_tiers, true);
        settings.set_bool(lt::settings_pack::announce_to_all_trackers, true);
        settings.set_int(lt::settings_pack::active_downloads, TORRENT_MAX_JOBS);
        settings.set_int(lt::settings_pack::connections_limit, 256);
        settings.set_int(lt::settings_pack::max_peerlist_size, 2000);
        settings.set_int(lt::settings_pack::alert_mask,
            lt::alert_category::error | lt::alert_category::status |
            lt::alert_category::storage | lt::alert_category::tracker |
            lt::alert_category::peer | lt::alert_category::dht);
        lt::session_params params(settings);
        g_session = std::make_unique<lt::session>(std::move(params));
        return 1;
    } catch (...) {
        g_session.reset();
        return 0;
    }
}

extern "C" void torrent_backend_stop(void)
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (g_session) {
        for (auto& slot : g_slots)
            if (slot.used && slot.handle.is_valid()) {
                try { slot.handle.pause(); } catch (...) {}
            }
        try { g_session->pause(); } catch (...) {}
        g_session.reset();
    }
    for (auto& slot : g_slots) slot = torrent_slot_t{};
}

extern "C" int torrent_backend_add_magnet(int id, const char *magnet, const char *dir, char *err, size_t errn)
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (!magnet || !dir || find_id(id)) return 0;
    lt::error_code ec;
    lt::add_torrent_params params = lt::parse_magnet_uri(magnet, ec);
    if (ec) {
        std::snprintf(err, errn, "invalid magnet link: %s", ec.message().c_str());
        return 0;
    }
    return add(id, std::move(params), dir, err, errn);
}

extern "C" int torrent_backend_add_file(int id, const void *data, size_t len, const char *dir, char *err, size_t errn)
{
    std::lock_guard<std::mutex> guard(g_lock);
    if (!data || !len || !dir || find_id(id)) return 0;
    try {
        lt::span<char const> bytes(reinterpret_cast<char const*>(data), static_cast<std::ptrdiff_t>(len));
        lt::add_torrent_params params = lt::load_torrent_buffer(bytes);
        return add(id, std::move(params), dir, err, errn);
    } catch (std::exception const& e) {
        std::snprintf(err, errn, "invalid .torrent file: %s", e.what());
        return 0;
    }
}

extern "C" int torrent_backend_pause(int id)
{
    std::lock_guard<std::mutex> guard(g_lock);
    torrent_slot_t *slot = find_id(id);
    if (!slot || !slot->handle.is_valid()) return 0;
    try { slot->handle.pause(); slot->paused = true; return 1; }
    catch (...) { return 0; }
}

extern "C" int torrent_backend_resume(int id)
{
    std::lock_guard<std::mutex> guard(g_lock);
    torrent_slot_t *slot = find_id(id);
    if (!slot || !slot->handle.is_valid() || slot->done) return 0;
    try { slot->handle.resume(); slot->paused = false; return 1; }
    catch (...) { return 0; }
}

extern "C" int torrent_backend_remove(int id)
{
    std::lock_guard<std::mutex> guard(g_lock);
    torrent_slot_t *slot = find_id(id);
    if (!slot) return 0;
    if (g_session && slot->handle.is_valid()) {
        try { g_session->remove_torrent(slot->handle); }
        catch (...) { return 0; }
    }
    *slot = torrent_slot_t{};
    return 1;
}

extern "C" int torrent_backend_count(void)
{
    std::lock_guard<std::mutex> guard(g_lock);
    int count = 0;
    for (auto const& slot : g_slots) if (slot.used) count++;
    return count;
}

extern "C" int torrent_backend_get(int index, torrent_view_t *out)
{
    if (!out) return 0;
    std::lock_guard<std::mutex> guard(g_lock);
    pump_alerts();
    int current = 0;
    for (auto& slot : g_slots) {
        if (!slot.used) continue;
        if (current++ != index) continue;
        std::memset(out, 0, sizeof(*out));
        out->id = slot.id;
        safe_copy(out->name, sizeof(out->name), slot.name);
        safe_copy(out->dir, sizeof(out->dir), slot.dir);
        if (!slot.error.empty()) {
            std::snprintf(out->state, sizeof(out->state), "failed");
            safe_copy(out->error, sizeof(out->error), slot.error);
            return 1;
        }
        if (slot.done) {
            std::snprintf(out->state, sizeof(out->state), "done");
            out->done = out->size;
            return 1;
        }
        if (slot.paused) {
            std::snprintf(out->state, sizeof(out->state), "paused");
            return 1;
        }
        if (!slot.handle.is_valid()) {
            std::snprintf(out->state, sizeof(out->state), "failed");
            std::snprintf(out->error, sizeof(out->error), "torrent handle is no longer valid");
            return 1;
        }
        try {
            lt::torrent_status status = slot.handle.status();
            if (!status.name.empty()) safe_copy(out->name, sizeof(out->name), status.name);
            out->size = static_cast<long long>(status.total_wanted);
            out->done = static_cast<long long>(status.total_wanted_done);
            out->speed = status.download_rate;
            out->peers = status.num_peers;
            if (status.errc) {
                std::snprintf(out->state, sizeof(out->state), "failed");
                safe_copy(out->error, sizeof(out->error), status.errc.message());
            } else if (status.is_seeding || status.progress >= 1.0f) {
                slot.done = true;
                std::snprintf(out->state, sizeof(out->state), "done");
                out->done = out->size;
                try { slot.handle.pause(); } catch (...) {}
            } else if (!status.has_metadata) {
                std::snprintf(out->state, sizeof(out->state), "metadata");
            } else if (status.state == lt::torrent_status::checking_files || status.state == lt::torrent_status::checking_resume_data) {
                std::snprintf(out->state, sizeof(out->state), "checking");
            } else {
                std::snprintf(out->state, sizeof(out->state), "downloading");
            }
        } catch (std::exception const& e) {
            std::snprintf(out->state, sizeof(out->state), "failed");
            std::snprintf(out->error, sizeof(out->error), "%s", e.what());
        }
        return 1;
    }
    return 0;
}
