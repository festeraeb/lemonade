#include "lemon/mesh_routing.h"

#include <algorithm>
#include <future>

#include <lemon/utils/aixlog.hpp>

#include "lemon/nexus_manager.h"
#include "lemon/runtime_config.h"

namespace lemon::mesh_routing {
namespace {
using json = nlohmann::json;

constexpr const char* kHealthPath = "/api/v1/health";
constexpr std::chrono::milliseconds kWaitStep{1000};
constexpr int kDisabledRecheckSeconds = 5;

double seconds_between(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double>(to - from).count();
}
}  // namespace

Settings settings_from(const RuntimeConfig& config) {
    Settings s;
    s.enabled = config.mesh_routing_enabled();
    s.poll_seconds = std::max(1, config.mesh_routing_poll_seconds());
    s.queue_timeout_seconds = std::max(0, config.mesh_routing_queue_timeout_seconds());
    s.dead_peer_timeout_seconds = std::max(0, config.mesh_routing_dead_peer_timeout_seconds());
    s.fast_link_rtt_ms = config.mesh_routing_fast_link_rtt_ms();
    return s;
}

std::optional<std::vector<PeerModel>> parse_peer_health(const std::string& body) {
    const json doc = json::parse(body, nullptr, false);
    if (!doc.is_object() || !doc.contains("all_models_loaded") || !doc["all_models_loaded"].is_array()) {
        return std::nullopt;
    }
    std::vector<PeerModel> models;
    for (const auto& item : doc["all_models_loaded"]) {
        if (!item.is_object() || !item.contains("model_name") || !item["model_name"].is_string()) continue;
        if (item.contains("status") && item["status"].is_string()) {
            const auto status = item["status"].get<std::string>();
            if (status != "ready" && status != "in_use") continue;
        }
        PeerModel model;
        model.names.push_back(item["model_name"].get<std::string>());
        if (item.contains("aliases") && item["aliases"].is_array()) {
            for (const auto& alias : item["aliases"]) {
                if (alias.is_string()) model.names.push_back(alias.get<std::string>());
            }
        }
        model.busy = item.contains("is_busy") && item["is_busy"].is_boolean() && item["is_busy"].get<bool>();
        models.push_back(std::move(model));
    }
    return models;
}

const char* link_name(Link link) { return link == Link::Fast ? "fast" : "slow"; }

Link label_link(double rtt_ms, double fast_link_rtt_ms) {
    return rtt_ms <= fast_link_rtt_ms ? Link::Fast : Link::Slow;
}

double PeerEntry::rtt_ms() const {
    if (rtt_samples_ms.empty()) return 0.0;
    std::vector<double> sorted(rtt_samples_ms.begin(), rtt_samples_ms.end());
    std::sort(sorted.begin(), sorted.end());
    const size_t n = sorted.size();
    return n % 2 ? sorted[n / 2] : (sorted[n / 2 - 1] + sorted[n / 2]) / 2.0;
}

bool PeerEntry::stale(Clock::time_point now, int poll_seconds) const {
    if (!seen || relay_failed || missed >= kMissedPollsStale) return true;
    return seconds_between(last_seen, now) > static_cast<double>(kMissedPollsStale) * poll_seconds;
}

const PeerModel* PeerEntry::find(const std::string& model) const {
    for (const auto& m : models) {
        if (std::find(m.names.begin(), m.names.end(), model) != m.names.end()) return &m;
    }
    return nullptr;
}

bool PeerEntry::busy(const PeerModel& model) const {
    if (!model.busy) return false;
    return !(relayed && last_relay_end >= last_seen);
}

Pick pick_peer(const std::vector<PeerEntry>& peers, const std::string& model, Clock::time_point now,
               int poll_seconds) {
    Pick result;
    const PeerEntry* best = nullptr;
    for (const auto& peer : peers) {
        if (peer.stale(now, poll_seconds)) continue;
        const PeerModel* loaded = peer.find(model);
        if (!loaded) continue;
        if (result.kind == Pick::Kind::None) result.kind = Pick::Kind::AllBusy;
        if (peer.busy(*loaded)) continue;
        if (!best || peer.rtt_ms() < best->rtt_ms() ||
            (peer.rtt_ms() == best->rtt_ms() && peer.node_id < best->node_id)) {
            best = &peer;
        }
    }
    if (best) {
        result.kind = Pick::Kind::Found;
        result.node_id = best->node_id;
    }
    return result;
}

bool fall_back_to_local(bool relay_failed, bool response_started) {
    return relay_failed && !response_started;
}

bool should_route(bool enabled, bool loaded_locally, bool from_mesh_peer) {
    return enabled && !loaded_locally && !from_mesh_peer;
}

Pick wait_for_peer(const std::function<Pick()>& pick, std::chrono::milliseconds timeout,
                   std::chrono::milliseconds step, const std::function<void(std::chrono::milliseconds)>& sleep) {
    std::chrono::milliseconds waited{0};
    for (;;) {
        Pick p = pick();
        if (p.kind != Pick::Kind::AllBusy || waited >= timeout) return p;
        sleep(step);
        waited += step;
    }
}

void PeerDirectory::record_success(const std::string& node_id, std::vector<PeerModel> models, double rtt_ms,
                                   Clock::time_point now) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& entry = peers_[node_id];
    entry.node_id = node_id;
    entry.models = std::move(models);
    entry.rtt_samples_ms.push_back(rtt_ms);
    while (entry.rtt_samples_ms.size() > kRttWindow) entry.rtt_samples_ms.pop_front();
    entry.last_seen = now;
    entry.seen = true;
    entry.missed = 0;
    entry.relay_failed = false;
}

void PeerDirectory::record_miss(const std::string& node_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto& entry = peers_[node_id];
    entry.node_id = node_id;
    ++entry.missed;
}

void PeerDirectory::record_relay_failure(const std::string& node_id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = peers_.find(node_id);
    if (it != peers_.end()) it->second.relay_failed = true;
}

void PeerDirectory::record_relay_end(const std::string& node_id, Clock::time_point now) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = peers_.find(node_id);
    if (it == peers_.end()) return;
    it->second.last_relay_end = now;
    it->second.relayed = true;
}

void PeerDirectory::keep_only(const std::vector<std::string>& node_ids) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto it = peers_.begin(); it != peers_.end();) {
        if (std::find(node_ids.begin(), node_ids.end(), it->first) == node_ids.end()) it = peers_.erase(it);
        else ++it;
    }
}

std::vector<PeerEntry> PeerDirectory::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<PeerEntry> out;
    for (const auto& [id, entry] : peers_) out.push_back(entry);
    return out;
}

Pick PeerDirectory::pick(const std::string& model, Clock::time_point now, int poll_seconds) const {
    return pick_peer(snapshot(), model, now, poll_seconds);
}

json PeerDirectory::to_json(const Settings& settings, Clock::time_point now) const {
    const auto wall = std::chrono::system_clock::now();
    json peers = json::array();
    for (const auto& peer : snapshot()) {
        json models = json::array();
        for (const auto& m : peer.models) {
            json entry = {{"model_name", m.names.empty() ? std::string() : m.names.front()}, {"busy", m.busy}};
            if (m.names.size() > 1) entry["aliases"] = std::vector<std::string>(m.names.begin() + 1, m.names.end());
            models.push_back(std::move(entry));
        }
        json item = {{"node_id", peer.node_id}, {"models", std::move(models)}, {"missed_polls", peer.missed},
                     {"stale", peer.stale(now, settings.poll_seconds)}};
        if (peer.seen) {
            const double age = seconds_between(peer.last_seen, now);
            item["rtt_ms"] = peer.rtt_ms();
            item["link"] = link_name(label_link(peer.rtt_ms(), settings.fast_link_rtt_ms));
            item["age_seconds"] = age;
            item["last_seen"] = std::chrono::duration_cast<std::chrono::seconds>(
                (wall - std::chrono::duration_cast<std::chrono::system_clock::duration>(
                            std::chrono::duration<double>(age))).time_since_epoch()).count();
        } else {
            item["rtt_ms"] = nullptr;
            item["link"] = nullptr;
            item["age_seconds"] = nullptr;
            item["last_seen"] = nullptr;
        }
        peers.push_back(std::move(item));
    }
    return {{"config", {{"enabled", settings.enabled}, {"poll_seconds", settings.poll_seconds},
                        {"queue_timeout_seconds", settings.queue_timeout_seconds},
                        {"dead_peer_timeout_seconds", settings.dead_peer_timeout_seconds},
                        {"fast_link_rtt_ms", settings.fast_link_rtt_ms}}},
            {"peers", std::move(peers)}};
}

MeshRouter::MeshRouter(const RuntimeConfig& config, Hooks hooks) : config_(config), hooks_(std::move(hooks)) {
    worker_ = std::thread([this] { run(); });
}

MeshRouter::~MeshRouter() { stop(); }

void MeshRouter::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void MeshRouter::run() {
    for (;;) {
        const Settings settings = settings_from(config_);
        if (settings.enabled) {
            try { poll_once(); }
            catch (const std::exception& e) { LOG(WARNING, "MeshRouting") << "Peer poll failed: " << e.what() << std::endl; }
        }
        std::unique_lock<std::mutex> lock(mutex_);
        const int wait = settings.enabled ? settings.poll_seconds : kDisabledRecheckSeconds;
        if (wake_.wait_for(lock, std::chrono::seconds(wait), [this] { return stopping_; })) return;
    }
}

void MeshRouter::poll_once() {
    const auto ids = hooks_.peer_ids ? hooks_.peer_ids() : std::vector<std::string>();
    directory_.keep_only(ids);
    std::vector<std::future<void>> polls;
    for (const auto& id : ids) {
        polls.push_back(std::async(std::launch::async, [this, id] {
            std::string body;
            const auto start = Clock::now();
            int status = 0;
            try { status = hooks_.peer_get(id, kHealthPath, body); }
            catch (const std::exception&) { status = 0; }
            const auto end = Clock::now();
            auto models = status == 200 ? parse_peer_health(body) : std::nullopt;
            if (models) {
                directory_.record_success(id, std::move(*models),
                                          std::chrono::duration<double, std::milli>(end - start).count(), end);
            } else {
                directory_.record_miss(id);
            }
        }));
    }
    for (auto& poll : polls) poll.wait();
}

bool MeshRouter::try_relay(const std::string& model, const httplib::Request& req, const std::string& body,
                           httplib::Response& res) {
    const Settings settings = settings_from(config_);
    if (!settings.enabled) return false;
    if (!should_route(true, hooks_.loaded_locally && hooks_.loaded_locally(model), nexus_access::request_from_mesh_peer())) {
        return false;
    }
    const auto pick = [&] { return directory_.pick(model, Clock::now(), settings.poll_seconds); };
    Pick chosen = pick();
    if (chosen.kind == Pick::Kind::AllBusy) {
        LOG(INFO, "MeshRouting") << "Every peer with " << model << " is busy; waiting up to "
                                 << settings.queue_timeout_seconds << " s" << std::endl;
        chosen = wait_for_peer(pick, std::chrono::seconds(settings.queue_timeout_seconds), kWaitStep,
                               [this](std::chrono::milliseconds step) {
                                   std::unique_lock<std::mutex> lock(mutex_);
                                   wake_.wait_for(lock, step, [this] { return stopping_; });
                               });
    }
    if (chosen.kind != Pick::Kind::Found) return false;
    LOG(INFO, "MeshRouting") << "Sending " << model << " request to peer " << chosen.node_id << std::endl;
    if (!hooks_.relay(chosen.node_id, req, body, res, settings.dead_peer_timeout_seconds)) {
        // The relay failed before any reply began, so nothing has reached the client.
        if (fall_back_to_local(true, false)) {
            LOG(WARNING, "MeshRouting") << "Relay to peer " << chosen.node_id << " failed; serving " << model
                                        << " locally" << std::endl;
            directory_.record_relay_failure(chosen.node_id);
            res.status = -1;
            res.headers.clear();
            res.body.clear();
            return false;
        }
    }
    directory_.record_relay_end(chosen.node_id, Clock::now());
    res.set_header("X-Lemonade-Served-By", chosen.node_id);
    return true;
}

json MeshRouter::routes_json() const {
    return directory_.to_json(settings_from(config_), Clock::now());
}

}  // namespace lemon::mesh_routing
