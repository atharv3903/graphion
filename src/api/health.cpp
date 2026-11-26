#include "api/health.h"

#include <drogon/drogon.h>

#include <chrono>

#include "util/build_info.h"

namespace graphion {

using drogon::HttpRequestPtr;
using drogon::HttpResponse;
using drogon::HttpResponsePtr;
using Callback = std::function<void(const HttpResponsePtr&)>;

namespace {

HttpResponsePtr json(Json::Value body, drogon::HttpStatusCode code) {
  auto resp = HttpResponse::newHttpJsonResponse(std::move(body));
  resp->setStatusCode(code);
  return resp;
}

Json::Value pool_json(const PoolStats& s) {
  Json::Value v;
  v["capacity"] = Json::UInt64(s.capacity);
  v["total"] = Json::UInt64(s.total);
  v["idle"] = Json::UInt64(s.idle);
  v["acquires"] = Json::UInt64(s.acquires);
  v["waits"] = Json::UInt64(s.waits);
  v["timeouts"] = Json::UInt64(s.timeouts);
  v["created"] = Json::UInt64(s.created);
  v["discarded"] = Json::UInt64(s.discarded);
  return v;
}

}  // namespace

void register_health_routes(AppContext& ctx) {
  auto& app = drogon::app();

  // Liveness: answered directly on the event-loop thread (no blocking work).
  app.registerHandler(
      "/healthz",
      [](const HttpRequestPtr&, Callback&& cb) {
        auto resp = HttpResponse::newHttpResponse();
        resp->setContentTypeCode(drogon::CT_TEXT_PLAIN);
        resp->setBody("ok");
        cb(resp);
      },
      {drogon::Get});

  // Readiness: the DB ping is blocking, so it runs on a worker thread. The Drogon callback may be
  // invoked from any thread; Drogon hands the response back to the connection's own event loop.
  app.registerHandler(
      "/readyz",
      [&ctx](const HttpRequestPtr&, Callback&& cb) {
        auto shared_cb = std::make_shared<Callback>(std::move(cb));
        const bool queued = ctx.workers.try_submit([&ctx, shared_cb] {
          Json::Value body;
          const auto t0 = std::chrono::steady_clock::now();
          try {
            auto lease = ctx.db.acquire(std::chrono::milliseconds(ctx.cfg.db_acquire_timeout_ms));
            if (!lease) {
              body["status"] = "not_ready";
              body["reason"] = "db pool exhausted";
              (*shared_cb)(json(body, drogon::k503ServiceUnavailable));
              return;
            }
            (*lease)->ping();
            const auto us =
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
            if (ctx.not_ready_reason) {
              if (auto why = ctx.not_ready_reason(); !why.empty()) {
                body["status"] = "not_ready";
                body["reason"] = why;
                (*shared_cb)(json(body, drogon::k503ServiceUnavailable));
                return;
              }
            }
            body["status"] = "ready";
            body["db_ping_us"] = Json::Int64(us);
            (*shared_cb)(json(body, drogon::k200OK));
          } catch (const mysql::Error& e) {
            body["status"] = "not_ready";
            body["reason"] = e.what();
            (*shared_cb)(json(body, drogon::k503ServiceUnavailable));
          }
        });
        if (!queued) {
          Json::Value body;
          body["status"] = "not_ready";
          body["reason"] = "worker queue full";
          (*shared_cb)(json(body, drogon::k503ServiceUnavailable));
        }
      },
      {drogon::Get});

  app.registerHandler(
      "/version",
      [](const HttpRequestPtr&, Callback&& cb) {
        const auto& b = build_info();
        Json::Value v;
        v["service"] = "graphion";
        v["stage"] = b.stage;
        v["build_type"] = b.build_type;
        v["sanitizer"] = b.sanitizer;
        v["compiler"] = b.compiler;
        v["built_at"] = b.built_at;
        cb(json(v, drogon::k200OK));
      },
      {drogon::Get});

  app.registerHandler(
      "/debug/pools",
      [&ctx](const HttpRequestPtr&, Callback&& cb) {
        Json::Value v;
        v["db"] = pool_json(ctx.db.stats());
        const auto w = ctx.workers.stats();
        Json::Value wj;
        wj["threads"] = Json::UInt64(w.threads);
        wj["queue_capacity"] = Json::UInt64(w.capacity);
        wj["queued"] = Json::UInt64(w.queued);
        wj["submitted"] = Json::UInt64(w.submitted);
        wj["rejected"] = Json::UInt64(w.rejected);
        wj["completed"] = Json::UInt64(w.completed);
        wj["failed"] = Json::UInt64(w.failed);
        v["workers"] = wj;
        cb(json(v, drogon::k200OK));
      },
      {drogon::Get});
}

}  // namespace graphion
