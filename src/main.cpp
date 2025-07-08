#include <drogon/drogon.h>

#include <cstdio>
#include <functional>
#include <string>
#include <variant>
#include <vector>

#include "config/config.h"
#include "util/build_info.h"

int main(int argc, char** argv) {
  using namespace graphion;
  auto parsed = parse_config(std::vector<std::string>(argv, argv + argc));
  if (auto* exit = std::get_if<ParseExit>(&parsed)) {
    std::fprintf(exit->code == 0 ? stdout : stderr, "%s\n", exit->message.c_str());
    return exit->code;
  }
  const auto& cfg = std::get<ServerConfig>(parsed);
  using Callback = std::function<void(const drogon::HttpResponsePtr&)>;
  auto& app = drogon::app();
  app.registerHandler(
      "/healthz",
      [](const drogon::HttpRequestPtr&, Callback&& respond) {
        auto response = drogon::HttpResponse::newHttpResponse();
        response->setBody("ok");
        respond(response);
      },
      {drogon::Get});
  app.registerHandler(
      "/version",
      [](const drogon::HttpRequestPtr&, Callback&& respond) {
        Json::Value version;
        version["service"] = "graphion";
        version["stage"] = build_info().stage;
        respond(drogon::HttpResponse::newHttpJsonResponse(version));
      },
      {drogon::Get});
  app.addListener(cfg.listen_host, static_cast<uint16_t>(cfg.port)).setThreadNum(cfg.io_threads).run();
}
