// Trial probe: with the library alone (no gateway, no ZeroMQ), does a first request to a new server ever stall?
// Each round starts a server on a free port, asks it once at once, and stops it.
#include <httplib.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

int main(int argc, char** argv)
{
    const int rounds = argc > 1 ? std::atoi(argv[1]) : 3000;
    int slow = 0;
    int failed = 0;
    for (int round = 0; round < rounds; ++round)
    {
        httplib::Server server{};
        server.Get("/x", [](const httplib::Request&, httplib::Response& response)
            {
                response.set_content("x", "text/plain");
            });
        const int port = server.bind_to_any_port("127.0.0.1");
        std::thread serving{[&server] { server.listen_after_bind(); }};
        server.wait_until_ready();

        const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        httplib::Client client{"127.0.0.1", port};
        const httplib::Result result = client.Get("/x");
        const long long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        if (!result)
        {
            ++failed;
            std::printf("round %d: no answer after %lld ms: %s\n", round, elapsedMs,
                        httplib::to_string(result.error()).c_str());
        }
        else if (elapsedMs > 1000)
        {
            ++slow;
            std::printf("round %d: answered after %lld ms\n", round, elapsedMs);
        }

        server.stop();
        serving.join();
    }

    std::printf("%d rounds: %d without an answer, %d slower than 1 s\n", rounds, failed, slow);
    return 0;
}
