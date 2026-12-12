#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

namespace lemon {

class RuntimeConfig;
class Router;

// Mesh routing, slow layer: a request for a model this server has not loaded goes whole
// to the mesh peer that has it loaded and is idle. Off unless mesh_routing.enabled is set.
namespace mesh_routing {

using Clock = std::chrono::steady_clock;

struct Settings {
    bool enabled = false;
    int poll_seconds = 10;
    int queue_timeout_seconds = 30;
    int dead_peer_timeout_seconds = 5;
    double fast_link_rtt_ms = 2.0;
};

Settings settings_from(const RuntimeConfig& config);

// One loaded model of a peer. The names are the model name and its aliases.
struct PeerModel {
    std::vector<std::string> names;
    bool busy = false;
};

// Reads the body of a peer's health reply (`all_models_loaded`). Models that are not
// serving yet (`status` loading, evicting, ...) are left out. Empty when the body is not
// a health reply.
std::optional<std::vector<PeerModel>> parse_peer_health(const std::string& body);

enum class Link { Fast, Slow };
const char* link_name(Link link);
Link label_link(double rtt_ms, double fast_link_rtt_ms);

constexpr int kMissedPollsStale = 3;
constexpr size_t kRttWindow = 5;

struct PeerEntry {
    std::string node_id;
    std::vector<PeerModel> models;
    std::deque<double> rtt_samples_ms;
    Clock::time_point last_seen{};
    bool seen = false;
    int missed = 0;
    bool relay_failed = false;  // cleared by the next successful poll
    // When a relay of ours to this peer last finished. A busy flag read by a poll that ended
    // before this describes our own finished request, so it is not trusted.
    Clock::time_point last_relay_end{};
    bool relayed = false;

    double rtt_ms() const;  // median of the window
    bool stale(Clock::time_point now, int poll_seconds) const;
    const PeerModel* find(const std::string& model) const;
    // The peer's busy flag for a model, ignoring one that a poll read before our last relay ended.
    bool busy(const PeerModel& model) const;
};

struct Pick {
    enum class Kind { None, AllBusy, Found };
    Kind kind = Kind::None;
    std::string node_id;
};

// Among fresh peers that have the model loaded, the idle one with the lowest rtt (ties by
// node id). AllBusy when peers have it but all are busy; None when no fresh peer has it.
Pick pick_peer(const std::vector<PeerEntry>& peers, const std::string& model, Clock::time_point now,
               int poll_seconds);

// After a failed relay: serve locally only if nothing has reached the client yet.
bool fall_back_to_local(bool relay_failed, bool response_started);

// Whether a request for `model` should look at the mesh at all. A request that itself came
// from a mesh peer is never sent on, so two servers cannot bounce it.
bool should_route(bool enabled, bool loaded_locally, bool from_mesh_peer);

// Calls `pick` until it is not AllBusy or `timeout` has passed, waiting `step` between calls
// through `sleep`. Returns the last pick.
Pick wait_for_peer(const std::function<Pick()>& pick, std::chrono::milliseconds timeout,
                   std::chrono::milliseconds step, const std::function<void(std::chrono::milliseconds)>& sleep);

class PeerDirectory {
public:
    void record_success(const std::string& node_id, std::vector<PeerModel> models, double rtt_ms, Clock::time_point now);
    void record_miss(const std::string& node_id);
    // A relay to the peer failed: it is skipped until its next successful poll.
    void record_relay_failure(const std::string& node_id);
    // A relay to the peer finished: busy flags polled before `now` no longer count.
    void record_relay_end(const std::string& node_id, Clock::time_point now);
    // Drops peers that are no longer members.
    void keep_only(const std::vector<std::string>& node_ids);
    std::vector<PeerEntry> snapshot() const;
    Pick pick(const std::string& model, Clock::time_point now, int poll_seconds) const;
    nlohmann::json to_json(const Settings& settings, Clock::time_point now) const;

private:
    mutable std::mutex mutex_;
    std::map<std::string, PeerEntry> peers_;
};

struct Hooks {
    std::function<std::vector<std::string>()> peer_ids;  // empty when not a mesh member
    // GET `path` on a peer through the mesh relay; returns the HTTP status (0 when unreachable).
    std::function<int(const std::string& node_id, const std::string& path, std::string& body)> peer_get;
    // Sends the request whole to a peer through the mesh relay. First asks the peer's health
    // within `probe_seconds` (0: no probe) so that a gone peer is found at once; a live peer
    // that is slow to answer the request itself is waited for as before.
    // Returns false when the probe or the relay failed before any reply began.
    std::function<bool(const std::string& node_id, const httplib::Request& req, const std::string& body,
                       httplib::Response& res, int probe_seconds)> relay;
    std::function<bool(const std::string& model)> loaded_locally;
};

class MeshRouter {
public:
    MeshRouter(const RuntimeConfig& config, Hooks hooks);
    ~MeshRouter();
    void stop();

    // Relays the request and returns true when a peer has the model loaded and took it.
    // False: serve it locally as before.
    bool try_relay(const std::string& model, const httplib::Request& req, const std::string& body,
                   httplib::Response& res);
    nlohmann::json routes_json() const;

private:
    void run();
    void poll_once();

    const RuntimeConfig& config_;
    Hooks hooks_;
    PeerDirectory directory_;
    std::mutex mutex_;
    std::condition_variable wake_;
    bool stopping_ = false;
    std::thread worker_;
};

}  // namespace mesh_routing
}  // namespace lemon
