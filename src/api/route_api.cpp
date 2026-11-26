#include "api/route_api.h"

#include <drogon/drogon.h>

#include <charconv>
#include <optional>
#include <string>

namespace graphion {

using drogon::HttpRequestPtr;
using drogon::HttpResponse;
using drogon::HttpResponsePtr;
using Callback = std::function<void(const HttpResponsePtr&)>;

namespace {

HttpResponsePtr json(const Json::Value& body, drogon::HttpStatusCode code) {
  auto r = HttpResponse::newHttpJsonResponse(body);
  r->setStatusCode(code);
  return r;
}

HttpResponsePtr error(drogon::HttpStatusCode code, const std::string& kind, const std::string& msg) {
  Json::Value b;
  b["error"]["code"] = kind;
  b["error"]["message"] = msg;
  return json(b, code);
}

template <class T>
std::optional<T> parse_int(const std::string& s) {
  T v{};
  const auto* end = s.data() + s.size();
  auto [p, ec] = std::from_chars(s.data(), end, v);
  if (ec != std::errc() || p != end || s.empty()) return std::nullopt;
  return v;
}

Json::Value route_json(std::uint32_t src, std::uint32_t dst, const RouteOutcome& o) {
  const RouteResult& r = *o.route;
  Json::Value b;
  b["src"] = src;
  b["dst"] = dst;
  b["found"] = r.found;
  b["cost_ms"] = r.cost_ms;
  b["distance_m"] = r.length_m;
  Json::Value path(Json::arrayValue);
  for (auto v : r.path) path.append(v);
  b["path"] = path;
  b["hops"] = r.path.empty() ? 0u : static_cast<unsigned>(r.path.size() - 1);
  b["settled_nodes"] = r.settled;
  b["cache"] = o.route_cache_hit ? "route_hit" : "miss";
  b["epoch"] = Json::UInt64(o.epoch);
  b["adj"]["hits"] = o.adj_hits;
  b["adj"]["misses"] = o.adj_misses;
  b["timings_us"]["total"] = static_cast<Json::Int64>(o.total_us);
  b["timings_us"]["db"] = static_cast<Json::Int64>(o.db_us);
  b["timings_us"]["search"] = static_cast<Json::Int64>(o.search_us);
  return b;
}

// Optional speed_kmph / closed fields of one update; returns an error message or nothing.
std::optional<std::string> parse_update_fields(const Json::Value& body, EdgeUpdate& u) {
  if (body.isMember("speed_kmph")) {
    const auto& s = body["speed_kmph"];
    if (!s.isUInt() || s.asUInt() < 1 || s.asUInt() > 255) return std::string("speed_kmph must be an integer in 1..255");
    u.speed_kmph = s.asUInt();
  }
  if (body.isMember("closed")) {
    if (!body["closed"].isBool()) return std::string("closed must be a boolean");
    u.closed = body["closed"].asBool();
  }
  if (!u.speed_kmph && !u.closed) return std::string("give speed_kmph and/or closed");
  return std::nullopt;
}

Json::Value update_json(std::uint32_t edge_id, const EdgeUpdateResult& r) {
  Json::Value b;
  b["edge_id"] = edge_id;
  b["src_node"] = r.src_node;
  b["dst_node"] = r.dst_node;
  b["speed_kmph"] = r.speed_kmph;
  b["closed"] = r.closed;
  return b;
}

void handle_route(RouteApiContext& ctx, const HttpRequestPtr& req, Callback&& cb) {
  const std::uint32_t n = ctx.service.node_count();
  const auto& p = req->getParameters();
  auto get = [&](const char* k) -> std::string {
    auto it = p.find(k);
    return it == p.end() ? "" : it->second;
  };

  // Stage 8: read-your-writes. min_epoch=E (from an update's response) waits until this server has
  // applied epoch E, so the route reflects that update even if it was made through another server.
  std::uint64_t min_epoch = 0;
  if (p.count("min_epoch")) {
    auto e = parse_int<std::uint64_t>(get("min_epoch"));
    if (!e) return cb(error(drogon::k400BadRequest, "bad_request", "min_epoch must be a non-negative integer"));
    min_epoch = *e;
  }
  const bool must_wait = min_epoch > ctx.service.applied_epoch();

  const bool by_osm = p.count("src_osm") || p.count("dst_osm");
  std::optional<std::uint32_t> src, dst;
  std::optional<std::int64_t> src_osm, dst_osm;
  if (by_osm) {
    src_osm = parse_int<std::int64_t>(get("src_osm"));
    dst_osm = parse_int<std::int64_t>(get("dst_osm"));
    if (!src_osm || !dst_osm) return cb(error(drogon::k400BadRequest, "bad_request", "src_osm and dst_osm must be integers"));
  } else {
    src = parse_int<std::uint32_t>(get("src"));
    dst = parse_int<std::uint32_t>(get("dst"));
    if (!src || !dst) return cb(error(drogon::k400BadRequest, "bad_request", "src and dst must be non-negative integers"));
    if (*src >= n || *dst >= n)
      return cb(error(drogon::k404NotFound, "unknown_node", "node ids must be < " + std::to_string(n)));
    // Fast path on the event loop: a cached route needs no I/O (and no waiting).
    if (auto hit = must_wait ? RouteCache::Value{} : ctx.service.cached_route(*src, *dst)) {
      RouteOutcome o;
      o.route = std::move(hit);
      o.route_cache_hit = true;
      o.epoch = o.route->epoch;
      return cb(json(route_json(*src, *dst, o), drogon::k200OK));
    }
  }

  auto shared_cb = std::make_shared<Callback>(std::move(cb));
  const bool queued = ctx.workers.try_submit([&ctx, shared_cb, src, dst, src_osm, dst_osm, min_epoch]() mutable {
    try {
      if (min_epoch > 0 &&
          !ctx.service.wait_applied(min_epoch, std::chrono::milliseconds(ctx.cfg.min_epoch_timeout_ms)))
        return (*shared_cb)(error(drogon::k503ServiceUnavailable, "epoch_not_applied",
                                  "this server has not applied epoch " + std::to_string(min_epoch) + " yet"));
      if (src_osm) {
        src = ctx.service.node_by_osm(*src_osm);
        dst = ctx.service.node_by_osm(*dst_osm);
        if (!src || !dst) return (*shared_cb)(error(drogon::k404NotFound, "unknown_node", "OSM node not in the graph"));
      }
      auto o = ctx.service.route(*src, *dst);
      (*shared_cb)(json(route_json(*src, *dst, o), drogon::k200OK));
    } catch (const mysql::Error& e) {
      (*shared_cb)(error(drogon::k503ServiceUnavailable, "db_error", e.what()));
    } catch (const std::exception& e) {
      (*shared_cb)(error(drogon::k503ServiceUnavailable, "unavailable", e.what()));
    }
  });
  if (!queued) (*shared_cb)(error(drogon::k503ServiceUnavailable, "overloaded", "worker queue full"));
}

}  // namespace

void register_route_routes(RouteApiContext& ctx) {
  auto& app = drogon::app();

  auto route = [&ctx](const HttpRequestPtr& req, Callback&& cb) { handle_route(ctx, req, std::move(cb)); };
  app.registerHandler("/v1/route", route, {drogon::Get});
  app.registerHandler("/route", route, {drogon::Get});  // v1 compatibility

  app.registerHandler(
      "/v1/edges/{1}",
      [&ctx](const HttpRequestPtr& req, Callback&& cb, const std::string& id_str) {
        auto id = parse_int<std::uint32_t>(id_str);
        if (!id) return cb(error(drogon::k400BadRequest, "bad_request", "edge id must be an integer"));
        auto body = req->getJsonObject();
        if (!body || !body->isObject())
          return cb(error(drogon::k400BadRequest, "bad_request", "body must be a JSON object"));
        EdgeUpdate u;
        u.edge_id = *id;
        if (auto err = parse_update_fields(*body, u)) return cb(error(drogon::k400BadRequest, "bad_request", *err));
        const bool wait = req->getParameter("wait") == "1";

        auto shared_cb = std::make_shared<Callback>(std::move(cb));
        const bool queued = ctx.workers.try_submit([&ctx, shared_cb, u, wait] {
          try {
            const auto r = ctx.service.update_edge(u, wait);
            if (!r.found) return (*shared_cb)(error(drogon::k404NotFound, "unknown_edge", "no such edge"));
            Json::Value b = update_json(u.edge_id, r);
            b["ok"] = true;
            b["epoch"] = Json::UInt64(r.epoch);  // pass as min_epoch to any server for read-your-writes
            b["applied_epoch"] = Json::UInt64(ctx.service.applied_epoch());
            (*shared_cb)(json(b, drogon::k200OK));
          } catch (const std::invalid_argument& e) {
            (*shared_cb)(error(drogon::k400BadRequest, "bad_request", e.what()));
          } catch (const std::exception& e) {
            (*shared_cb)(error(drogon::k503ServiceUnavailable, "unavailable", e.what()));
          }
        });
        if (!queued) (*shared_cb)(error(drogon::k503ServiceUnavailable, "overloaded", "worker queue full"));
      },
      {drogon::Post});

  // Stage 8: many edges, ONE transaction, ONE epoch.
  //   POST /v1/edges:batch  {"updates": [{"edge_id": 12, "speed_kmph": 20}, {"edge_id": 40, "closed": true}], "wait": false}
  app.registerHandler(
      "/v1/edges:batch",
      [&ctx](const HttpRequestPtr& req, Callback&& cb) {
        auto body = req->getJsonObject();
        if (!body || !body->isObject() || !(*body)["updates"].isArray() || (*body)["updates"].empty())
          return cb(error(drogon::k400BadRequest, "bad_request", "body must be {\"updates\": [ ... ]} with at least one update"));
        const auto& arr = (*body)["updates"];
        if (arr.size() > 10000) return cb(error(drogon::k400BadRequest, "bad_request", "at most 10,000 updates per batch"));
        std::vector<EdgeUpdate> ups;
        ups.reserve(arr.size());
        for (const auto& item : arr) {
          if (!item.isObject() || !item["edge_id"].isUInt())
            return cb(error(drogon::k400BadRequest, "bad_request", "every update needs an integer edge_id"));
          EdgeUpdate u;
          u.edge_id = item["edge_id"].asUInt();
          if (auto err = parse_update_fields(item, u)) return cb(error(drogon::k400BadRequest, "bad_request", *err));
          ups.push_back(u);
        }
        const bool wait = (*body).isMember("wait") && (*body)["wait"].isBool() && (*body)["wait"].asBool();
        auto shared_cb = std::make_shared<Callback>(std::move(cb));
        const bool queued = ctx.workers.try_submit([&ctx, shared_cb, ups = std::move(ups), wait] {
          try {
            const auto r = ctx.service.apply_updates(ups, wait);
            Json::Value b;
            b["epoch"] = Json::UInt64(r.epoch);
            b["applied_epoch"] = Json::UInt64(ctx.service.applied_epoch());
            Json::Value res(Json::arrayValue);
            unsigned found = 0;
            for (std::size_t i = 0; i < ups.size(); ++i) {
              Json::Value one = update_json(ups[i].edge_id, r.results[i]);
              one["found"] = r.results[i].found;
              found += r.results[i].found ? 1u : 0u;
              res.append(one);
            }
            b["applied"] = found;
            b["results"] = res;
            (*shared_cb)(json(b, found ? drogon::k200OK : drogon::k404NotFound));
          } catch (const std::invalid_argument& e) {
            (*shared_cb)(error(drogon::k400BadRequest, "bad_request", e.what()));
          } catch (const std::exception& e) {
            (*shared_cb)(error(drogon::k503ServiceUnavailable, "unavailable", e.what()));
          }
        });
        if (!queued) (*shared_cb)(error(drogon::k503ServiceUnavailable, "overloaded", "worker queue full"));
      },
      {drogon::Post});

  app.registerHandler(
      "/v1/graph",
      [&ctx](const HttpRequestPtr&, Callback&& cb) {
        const auto& m = ctx.service.meta();
        const auto& c = ctx.service.config();
        Json::Value b;
        b["nodes"] = m.node_count;
        b["edges"] = m.edge_count;
        b["checksum"] = Json::UInt64(m.checksum);
        b["epoch"] = Json::UInt64(ctx.service.applied_epoch());  // stage 8: = applied changelog seq
        b["route_cache_epoch"] = Json::UInt64(ctx.service.route_cache().epoch());
        b["tailer_last_poll_age_s"] = ctx.service.tailer_last_poll_age_seconds();
        b["adj_cache_entries"] = Json::UInt64(c.adj_entries);
        b["adj_granularity"] = to_string(c.granularity);
        b["adj_unit_nodes"] = ctx.service.adj_unit_nodes();
        b["adj_cache"] = to_string(c.impl);
        b["adj_shards"] = Json::UInt64(c.impl == AdjCacheImpl::Sharded ? c.shards : 1);
        b["sampled_promotion"] = c.sampled_promotion;
        b["coalesce_misses"] = c.coalesce_misses;
        b["route_cache_entries"] = Json::UInt64(c.route_entries);
        b["route_cache_enabled"] = c.route_cache;
        b["epoch_checked_fills"] = c.epoch_checked_fills;
        cb(json(b, drogon::k200OK));
      },
      {drogon::Get});

  app.registerHandler(
      "/metrics",
      [&ctx](const HttpRequestPtr&, Callback&& cb) {
        auto r = HttpResponse::newHttpResponse();
        r->setContentTypeString("text/plain; version=0.0.4; charset=utf-8");
        r->setBody(ctx.metrics.render());
        cb(r);
      },
      {drogon::Get});

  if (ctx.cfg.enable_debug) {
    app.registerHandler(
        "/debug/cache/clear",
        [&ctx](const HttpRequestPtr&, Callback&& cb) {
          ctx.service.clear_caches();
          Json::Value b;
          b["cleared"] = true;
          cb(json(b, drogon::k200OK));
        },
        {drogon::Post});
  }
}

}  // namespace graphion
