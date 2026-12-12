#include <atomic>
#include <chrono>
#include <thread>
#include <cstdio>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include <lemon/mesh_routing.h>
#include <lemon/runtime_config.h>

#include "test_config_helpers.h"

using json = nlohmann::json;
using namespace lemon::mesh_routing;
using test_helpers::check;
using namespace std::chrono_literals;

namespace {

PeerModel model(const std::string& name, bool busy) {
    PeerModel m;
    m.names = {name};
    m.busy = busy;
    return m;
}

constexpr int kPoll = 10;

}  // namespace

int main() {
    std::puts("=== RUNNING MESH ROUTING TESTS ===");
    const auto t0 = Clock::now();

    // Peer health parsing
    {
        const std::string body = R"({"status":"ok","all_models_loaded":[
            {"model_name":"A","is_busy":true,"status":"in_use","aliases":["A-alias"]},
            {"model_name":"B","is_busy":false,"status":"ready"},
            {"model_name":"C","status":"loading"},
            {"model_name":"D"},
            {"checkpoint":"no-name"}]})";
        const auto parsed = parse_peer_health(body);
        check(parsed.has_value() && parsed->size() == 3, "health: loading and unnamed entries are skipped");
        check(parsed && (*parsed)[0].busy && (*parsed)[0].names.size() == 2 && (*parsed)[0].names[1] == "A-alias",
              "health: busy flag and aliases are read");
        check(parsed && !(*parsed)[1].busy && !(*parsed)[2].busy, "health: missing is_busy means idle");
        check(parse_peer_health(R"({"status":"ok","all_models_loaded":[]})")->empty(), "health: no models is an empty list");
        check(!parse_peer_health("not json").has_value(), "health: invalid JSON is rejected");
        check(!parse_peer_health(R"({"status":"ok"})").has_value(), "health: a reply without all_models_loaded is rejected");
        check(!parse_peer_health(R"({"all_models_loaded":{}})").has_value(), "health: a non-array model list is rejected");
    }

    // Link label and rtt median
    {
        check(label_link(1.5, 2.0) == Link::Fast && label_link(2.0, 2.0) == Link::Fast, "link: rtt at or below the limit is fast");
        check(label_link(2.1, 2.0) == Link::Slow, "link: rtt above the limit is slow");
        PeerDirectory dir;
        for (double rtt : {10.0, 100.0, 12.0}) dir.record_success("n1", {model("A", false)}, rtt, t0);
        check(dir.snapshot().at(0).rtt_ms() == 12.0, "rtt: the median ignores one outlier");
        dir.record_success("n1", {model("A", false)}, 14.0, t0);
        check(dir.snapshot().at(0).rtt_ms() == 13.0, "rtt: an even window averages the middle two");
        for (int i = 0; i < 10; ++i) dir.record_success("n1", {model("A", false)}, 50.0, t0);
        check(dir.snapshot().at(0).rtt_ms() == 50.0 && dir.snapshot().at(0).rtt_samples_ms.size() == kRttWindow,
              "rtt: the window keeps only the latest samples");
    }

    // Peer pick
    {
        PeerDirectory dir;
        dir.record_success("far", {model("A", false)}, 40.0, t0);
        dir.record_success("near", {model("A", false)}, 3.0, t0);
        dir.record_success("other", {model("B", false)}, 1.0, t0);
        auto p = dir.pick("A", t0, kPoll);
        check(p.kind == Pick::Kind::Found && p.node_id == "near", "pick: the idle peer with the lowest rtt wins");
        p = dir.pick("Z", t0, kPoll);
        check(p.kind == Pick::Kind::None, "pick: no peer has the model");

        dir.record_success("near", {model("A", true)}, 3.0, t0);
        p = dir.pick("A", t0, kPoll);
        check(p.kind == Pick::Kind::Found && p.node_id == "far", "pick: a busy peer is skipped for an idle one");

        dir.record_success("far", {model("A", true)}, 40.0, t0);
        p = dir.pick("A", t0, kPoll);
        check(p.kind == Pick::Kind::AllBusy && p.node_id.empty(), "pick: all peers busy is reported, none chosen");

        PeerDirectory ties;
        ties.record_success("b", {model("A", false)}, 5.0, t0);
        ties.record_success("a", {model("A", false)}, 5.0, t0);
        check(ties.pick("A", t0, kPoll).node_id == "a", "pick: equal rtt falls back to node id");
    }

    // A busy flag read while our own request ran does not hold the next one
    {
        PeerDirectory dir;
        dir.record_success("n1", {model("A", true)}, 3.0, t0);
        check(dir.pick("A", t0 + 1s, kPoll).kind == Pick::Kind::AllBusy, "own relay: a busy peer is busy before any relay of ours");
        dir.record_relay_end("n1", t0 + 1s);
        check(dir.pick("A", t0 + 1s, kPoll).kind == Pick::Kind::Found,
              "own relay: busy read before our relay ended is ignored");
        dir.record_success("n1", {model("A", true)}, 3.0, t0 + 2s);
        check(dir.pick("A", t0 + 2s, kPoll).kind == Pick::Kind::AllBusy,
              "own relay: busy read after our relay ended counts again");
        dir.record_relay_end("unknown", t0 + 3s);
        check(dir.snapshot().size() == 1, "own relay: an unknown peer is not added");
    }

    // Stale peers
    {
        PeerDirectory dir;
        dir.record_success("n1", {model("A", false)}, 3.0, t0);
        check(dir.pick("A", t0 + 29s, kPoll).kind == Pick::Kind::Found, "stale: within 3 polls the peer counts");
        check(dir.pick("A", t0 + 31s, kPoll).kind == Pick::Kind::None, "stale: older than 3 polls is ignored");
        dir.record_success("n2", {model("A", false)}, 9.0, t0);
        dir.record_miss("n2");
        dir.record_miss("n2");
        check(dir.pick("A", t0, kPoll).node_id == "n1" || dir.pick("A", t0, kPoll).node_id == "n2", "stale: two misses do not drop a peer");
        dir.record_miss("n2");
        dir.record_miss("n1");
        dir.record_miss("n1");
        dir.record_miss("n1");
        check(dir.pick("A", t0, kPoll).kind == Pick::Kind::None, "stale: 3 missed polls drop a peer");
        dir.record_success("n1", {model("A", false)}, 3.0, t0);
        check(dir.pick("A", t0, kPoll).node_id == "n1", "stale: an answer brings the peer back");
        dir.record_miss("never-answered");
        check(dir.snapshot().size() == 3, "stale: a peer that never answered is listed");
        dir.keep_only({"n1"});
        check(dir.snapshot().size() == 1, "directory: members that left are dropped");
    }

    // busy -> wait -> timeout, and busy -> idle during the wait
    {
        int calls = 0;
        std::chrono::milliseconds slept{0};
        const auto sleep = [&](std::chrono::milliseconds d) { slept += d; };
        const auto always_busy = [&] { ++calls; return Pick{Pick::Kind::AllBusy, ""}; };
        auto p = wait_for_peer(always_busy, 5s, 1s, sleep);
        check(p.kind == Pick::Kind::AllBusy && slept == 5s, "wait: all busy waits the whole timeout, then gives up");
        check(calls == 6, "wait: the directory is re-checked each step");

        calls = 0;
        slept = 0ms;
        const auto frees_up = [&] {
            return ++calls < 3 ? Pick{Pick::Kind::AllBusy, ""} : Pick{Pick::Kind::Found, "n1"};
        };
        p = wait_for_peer(frees_up, 30s, 1s, sleep);
        check(p.kind == Pick::Kind::Found && p.node_id == "n1" && slept == 2s, "wait: stops as soon as a peer is idle");

        slept = 0ms;
        p = wait_for_peer([] { return Pick{Pick::Kind::None, ""}; }, 30s, 1s, sleep);
        check(p.kind == Pick::Kind::None && slept == 0ms, "wait: no peer with the model does not wait");

        slept = 0ms;
        p = wait_for_peer(always_busy, 0s, 1s, sleep);
        check(p.kind == Pick::Kind::AllBusy && slept == 0ms, "wait: a zero timeout does not wait");
    }

    // Relay failure: skip the peer, fall back only before the first byte
    {
        PeerDirectory dir;
        dir.record_success("near", {model("A", false)}, 3.0, t0);
        dir.record_success("far", {model("A", false)}, 40.0, t0);
        dir.record_relay_failure("near");
        check(dir.pick("A", t0, kPoll).node_id == "far", "relay failure: the failed peer is skipped");
        dir.record_relay_failure("far");
        check(dir.pick("A", t0, kPoll).kind == Pick::Kind::None, "relay failure: with every peer failed, serve locally");
        dir.record_success("near", {model("A", false)}, 3.0, t0 + 1s);
        check(dir.pick("A", t0 + 1s, kPoll).node_id == "near", "relay failure: the next successful poll clears it");
        check(fall_back_to_local(true, false), "fallback: a relay failure before any byte falls back");
        check(!fall_back_to_local(true, true), "fallback: not once the reply has started");
        check(!fall_back_to_local(false, false), "fallback: not when the relay worked");
    }

    // No loops
    {
        check(should_route(true, false, false), "route: a miss on a client request is routed");
        check(!should_route(true, false, true), "route: a request from a mesh peer is never sent on");
        check(!should_route(true, true, false), "route: a model loaded here is served here");
        check(!should_route(false, false, false), "route: off means off");
    }

    // Directory JSON
    {
        PeerDirectory dir;
        dir.record_success("n1", {model("A", true)}, 1.0, t0);
        dir.record_miss("n2");
        Settings settings;
        const auto j = dir.to_json(settings, t0 + 2s);
        check(j["config"]["enabled"] == false && j["config"]["poll_seconds"] == 10 &&
              j["config"]["queue_timeout_seconds"] == 30 && j["config"]["fast_link_rtt_ms"] == 2.0,
              "json: config values are reported");
        check(j["peers"].size() == 2 && j["peers"][0]["node_id"] == "n1" && j["peers"][0]["link"] == "fast" &&
              j["peers"][0]["models"][0]["busy"] == true && j["peers"][0]["stale"] == false,
              "json: a peer lists node, link, models and busy");
        check(j["peers"][1]["rtt_ms"].is_null() && j["peers"][1]["stale"] == true, "json: a peer that never answered has no rtt");
        const auto text = j.dump();
        check(text.find("Bearer") == std::string::npos && text.find("key") == std::string::npos, "json: no credentials in the output");
    }

    // Config
    {
        lemon::RuntimeConfig defaults(json{{"config_version", 2}});
        const auto s = settings_from(defaults);
        check(!s.enabled && s.poll_seconds == 10 && s.queue_timeout_seconds == 30 && s.fast_link_rtt_ms == 2.0 &&
                  s.dead_peer_timeout_seconds == 5,
              "config: defaults are off, 10 s, 30 s, 2 ms, 5 s");
        lemon::RuntimeConfig cfg(json{{"config_version", 2}});
        cfg.set(json{{"mesh_routing", {{"enabled", true}, {"poll_seconds", 3}}}});
        const auto t = settings_from(cfg);
        check(t.enabled && t.poll_seconds == 3 && t.queue_timeout_seconds == 30, "config: set keys apply, the rest keep defaults");
        cfg.set(json{{"mesh_routing", {{"enabled", false}}}});
        const auto u = settings_from(cfg);
        check(!u.enabled && u.poll_seconds == 3, "config: a later partial set keeps the keys set before");
        cfg.set(json{{"mesh_routing", {{"dead_peer_timeout_seconds", 8}}}});
        const auto v = settings_from(cfg);
        check(v.dead_peer_timeout_seconds == 8 && v.poll_seconds == 3 && !v.enabled, "config: dead_peer_timeout_seconds applies alone");
        bool refused = false;
        try { cfg.set(json{{"mesh_routing", {{"dead_peer_timeout_seconds", 0}}}}); } catch (const std::invalid_argument&) { refused = true; }
        check(refused, "config: dead_peer_timeout_seconds 0 is refused");
        refused = false;
        try { cfg.set(json{{"mesh_routing", {{"poll_seconds", 0}}}}); } catch (const std::invalid_argument&) { refused = true; }
        check(refused, "config: poll_seconds 0 is refused");
        refused = false;
        try { cfg.set(json{{"mesh_routing", {{"nope", 1}}}}); } catch (const std::invalid_argument&) { refused = true; }
        check(refused, "config: an unknown mesh_routing key is refused");
    }

    // A relay that fails its probe is served locally, with the configured probe time passed on
    {
        lemon::RuntimeConfig cfg(json{{"config_version", 2},
                                      {"mesh_routing", {{"enabled", true}, {"poll_seconds", 1}, {"dead_peer_timeout_seconds", 7}}}});
        std::atomic<int> probe_seen{-1};
        std::atomic<int> relays{0};
        Hooks hooks;
        hooks.peer_ids = [] { return std::vector<std::string>{"n1"}; };
        std::atomic<int> polls{0};
        hooks.peer_get = [&polls](const std::string&, const std::string&, std::string& body) {
            if (polls++ > 0) return 0;  // later polls miss, so only the failed relay can change the peer
            body = R"({"all_models_loaded":[{"model_name":"A","is_busy":false,"status":"ready"}]})";
            return 200;
        };
        hooks.relay = [&](const std::string&, const httplib::Request&, const std::string&, httplib::Response&, int probe) {
            probe_seen = probe;
            ++relays;
            return false;
        };
        hooks.loaded_locally = [](const std::string&) { return false; };
        MeshRouter router(cfg, hooks);
        for (int i = 0; i < 50 && router.routes_json()["peers"].empty(); ++i) std::this_thread::sleep_for(100ms);
        for (int i = 0; i < 50 && router.routes_json()["peers"][0]["models"].empty(); ++i) std::this_thread::sleep_for(100ms);
        httplib::Request req;
        httplib::Response res;
        const bool served = router.try_relay("A", req, "{}", res);
        check(!served && relays == 1 && probe_seen == 7, "probe: a failed relay is served locally and got the configured probe time");
        httplib::Response res2;
        check(!router.try_relay("A", req, "{}", res2) && relays == 1, "probe: the failed peer is skipped until its next good poll");
        router.stop();
    }

    return test_helpers::report_results("mesh routing");
}
