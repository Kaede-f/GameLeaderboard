#include "HealthHandler.h"

#include <exception>
#include <iostream>
#include <string>
#include <thread>

int main()
{
    httplib::Server server;
    std::thread listener;
    bool listenSucceeded = false; // Read by the control thread only after join.
    std::exception_ptr listenerError;
    try
    {
        registerHealthHandler(server);
        if (!server.bind_to_port("127.0.0.1", 8080))
        {
            std::cerr << "HTTP bind failed for 127.0.0.1:8080.\n";
            return 1;
        }
        listener = std::thread([&] {
            try { listenSucceeded = server.listen_after_bind(); }
            catch (...) { listenerError = std::current_exception(); }
            if (!listenSucceeded) server.decommission();
        });
        server.wait_until_ready();
        if (server.is_running())
        {
            std::cout << "HTTP listening at http://127.0.0.1:8080; press Enter to stop.\n" << std::flush;
            std::string input;
            std::getline(std::cin, input); // Enter or EOF is the console shutdown contract.
        }
        server.stop();
        listener.join();
        if (listenerError || !listenSucceeded)
        {
            std::cerr << "HTTP listener failed.\n";
            return 1;
        }
        std::cout << "HTTP stopped normally.\n";
        return 0;
    }
    catch (...)
    {
        server.stop();
        if (listener.joinable()) listener.join();
        std::cerr << "HTTP startup or shutdown failed.\n";
        return 1;
    }
}
