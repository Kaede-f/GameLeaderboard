#include "HealthHandler.h"

#include <nlohmann/json.hpp>

void registerHealthHandler(httplib::Server& server)
{
    server.Get("/health", [](const httplib::Request&, httplib::Response& response) {
        const nlohmann::json body{{"status", "ok"}};
        response.status = 200;
        response.set_content(body.dump(), "application/json");
    });
}
