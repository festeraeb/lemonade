#include "lemon/mesh_routing.h"
#include "lemon/server/api_route.h"

namespace lemon {
namespace {

using json = nlohmann::json;
using ordered_json = nlohmann::ordered_json;

class MeshRoutesRoute : public ApiRoute {
public:
    using ApiRoute::ApiRoute;

    RouteSpec spec() const override {
        RouteSpec s;
        s.id = "lemonade.mesh_routes";
        s.methods = {"GET"};
        s.paths = {"mesh/routes"};
        s.summary = "Read what this server knows about its mesh peers";
        s.description =
            "Reports the `mesh_routing` settings and, for each mesh peer, the models it has loaded, "
            "whether each is busy, the median round-trip time to it and how fast that link is. "
            "With `mesh_routing.enabled` off, `peers` is empty.";

        RouteResponse response;
        response.format = ResponseFormat::Json;
        response.schema = ordered_json::parse(R"json({
            "type": "object",
            "required": ["config", "peers"],
            "properties": {
                "config": {"type": "object", "description": "The `mesh_routing` settings in force.", "properties": {
                    "enabled": {"type": "boolean"},
                    "poll_seconds": {"type": "integer"},
                    "queue_timeout_seconds": {"type": "integer"},
                    "dead_peer_timeout_seconds": {"type": "integer"},
                    "fast_link_rtt_ms": {"type": "number"}
                }},
                "peers": {"type": "array", "items": {"type": "object", "properties": {
                    "node_id": {"type": "string", "description": "The peer's mesh node id."},
                    "models": {"type": "array", "description": "Models the peer has loaded, from its health reply.", "items": {"type": "object", "properties": {
                        "model_name": {"type": "string"},
                        "aliases": {"type": "array", "items": {"type": "string"}},
                        "busy": {"type": "boolean", "description": "Whether the peer reports the model busy."}
                    }}},
                    "rtt_ms": {"type": ["number", "null"], "description": "Median round-trip time of the last polls; `null` before the first answer."},
                    "link": {"type": ["string", "null"], "description": "`fast` when `rtt_ms` is at or below `fast_link_rtt_ms`, otherwise `slow`."},
                    "last_seen": {"type": ["integer", "null"], "description": "Unix time of the last answer."},
                    "age_seconds": {"type": ["number", "null"], "description": "Seconds since the last answer."},
                    "missed_polls": {"type": "integer", "description": "Polls without an answer since the last one."},
                    "stale": {"type": "boolean", "description": "True after 3 missed polls; a stale peer is not routed to."}
                }}}
            }
        })json");
        s.responses = {response};

        RouteExample example;
        example.format = ResponseFormat::Json;
        example.args = json::object();
        s.examples = {example};
        s.quiet_log = true;
        return s;
    }

    void handle(RouteRequest& req, httplib::Response& res) override {
        if (req.http.method == "HEAD") {
            res.status = 200;
            return;
        }
        const json body = ctx_.mesh_router ? ctx_.mesh_router->routes_json() : json{{"peers", json::array()}};
        res.set_content(body.dump(), "application/json");
    }
};

} // namespace

std::unique_ptr<ApiRoute> make_mesh_routes_route(ServerContext& ctx) {
    return std::make_unique<MeshRoutesRoute>(ctx);
}

} // namespace lemon
