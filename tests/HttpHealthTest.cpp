#include "http/HealthHandler.h"

#include <nlohmann/json.hpp>

#include <exception>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace
{
void require(bool condition, const char* message)
{ if (!condition) throw std::runtime_error(message); }

class Tests
{
public:
    template<class Body> bool run(const char* name, Body&& body)
    {
        ++total_;
        try { body(); std::cout << "[PASS] " << name << '\n'; return true; }
        catch (const std::exception& e) { std::cerr << "[FAIL] " << name << ": " << e.what() << '\n'; }
        catch (...) { std::cerr << "[FAIL] " << name << ": unknown exception\n"; }
        ++failed_; return false;
    }
    int finish() const
    {
        std::cout << "HTTP_HEALTH_SUMMARY total=" << total_ << " passed=" << total_ - failed_
                  << " failed=" << failed_ << " skipped=0\n";
        return failed_ ? 1 : 0;
    }
private:
    int total_ = 0, failed_ = 0;
};
}

int main()
{
    Tests tests;
    httplib::Server server;
    std::thread listener;
    bool listenSucceeded = false;
    std::exception_ptr listenerError;
    int port = -1;
    const auto stop = [&] {
        server.stop();
        if (listener.joinable()) listener.join();
    };
    if (!tests.run("startup/real-loopback-ephemeral-port", [&] {
        registerHealthHandler(server);
        port = server.bind_to_any_port("127.0.0.1");
        require(port > 0, "Loopback bind failed");
        listener = std::thread([&] {
            try { listenSucceeded = server.listen_after_bind(); }
            catch (...) { listenerError = std::current_exception(); }
            if (!listenSucceeded) server.decommission();
        });
        server.wait_until_ready();
        require(server.is_running(), "Listener did not become ready");
    })) { stop(); return tests.finish(); }

    try
    {
        httplib::Client client("127.0.0.1", port);
        client.set_connection_timeout(1, 0);
        client.set_read_timeout(1, 0);
        client.set_write_timeout(1, 0);
        tests.run("GET-health/HTTP-200", [&] {
            auto result = client.Get("/health");
            require(result && result->status == 200, "Expected an actual HTTP 200 reply");
        });
        tests.run("GET-health/exact-body-and-media-type", [&] {
            auto result = client.Get("/health");
            require(result && result->body == R"({"status":"ok"})", "Unexpected response bytes");
            require(result->get_header_value("Content-Type") == "application/json", "Expected application/json");
        });
        tests.run("GET-health/JSON-object-status-ok", [&] {
            auto result = client.Get("/health"); require(static_cast<bool>(result), "HTTP request failed");
            const auto body = nlohmann::json::parse(result->body);
            require(body.is_object() && body.size() == 1 && body.at("status") == "ok", "JSON contract differs");
        });
        tests.run("unknown-route/HTTP-404", [&] {
            auto result = client.Get("/not-registered");
            require(result && result->status == 404, "Unregistered route should be 404");
        });
        tests.run("shutdown/stop-and-join", [&] {
            stop();
            require(!server.is_running() && listenSucceeded && !listenerError, "Listener did not end normally");
        });
        tests.run("shutdown/new-HTTP-request-fails", [&] {
            auto result = client.Get("/health");
            require(!result, "Stopped listener still accepted a request");
        });
    }
    catch (...)
    {
        tests.run("client/unexpected-exception", [] { throw; });
    }
    stop();
    return tests.finish();
}
