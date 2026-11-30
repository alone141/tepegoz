#include <gtest/gtest.h>

#include "WebGateway.hpp"
#include "GatewayTestSupport.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <httplib.h>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <zmq.hpp>
#include <zmq_addon.hpp>

namespace
{

using Clock = std::chrono::steady_clock;
using gateway_test::Holds;
using gateway_test::ReadStream;
using gateway_test::SettingsFor;
using gateway_test::answer_timeout;
using gateway_test::ask_again_after;
using gateway_test::loopback;
using gateway_test::no_manager;
using gateway_test::ok;

// Statuses come closer together than the stream's quiet_period, which a stream would otherwise wait out.
constexpr std::chrono::milliseconds status_gap{150};

// A status as the broker writes it: a dealer with its connection, one known without it, and one unnamed connection.
constexpr std::string_view sample_status =
    R"({"version":1,"endpoint":"tcp://0.0.0.0:5557","started":1764500000000,"now":1764500090000,)"
    R"("totals":{"forwarded":1200,"notDelivered":3,"rejected":1},)"
    R"("dealers":[{"name":"BPM","address":"127.0.0.1:40112","since":1764500000500,"messages":600,)"
    R"("lastMessage":1764500089900},)"
    R"({"name":"keepalive","address":"unknown address","since":0,"messages":42,"lastMessage":0}],)"
    R"("unnamed":[{"address":"10.0.0.7:51234","since":1764500080000}]})";

// A status with one dealer, A, as the broker writes it.
std::string StatusJson(std::int64_t nowMs, std::uint64_t forwarded, std::uint64_t messagesOfA)
{
    return R"({"version":1,"endpoint":"tcp://0.0.0.0:5557","started":1000,"now":)" + std::to_string(nowMs) +
           R"(,"totals":{"forwarded":)" + std::to_string(forwarded) + R"(,"notDelivered":0,"rejected":0},)" +
           R"("dealers":[{"name":"A","address":"127.0.0.1:40000","since":1000,"messages":)" +
           std::to_string(messagesOfA) + R"(,"lastMessage":0}],"unnamed":[]})";
}

// The text is put in as it is: a test that needs escaping writes it escaped.
std::string EventJson(const std::string& kind, const std::string& name, const std::string& text)
{
    return R"({"version":1,"time":1764500012345,"level":"info","kind":")" + kind + R"(","name":")" + name +
           R"(","text":")" + text + R"("})";
}

// The part of an answer that tells which status it holds.
std::string NowMarker(std::int64_t nowMs)
{
    return "\"nowMs\":" + std::to_string(nowMs) + ",";
}

// A stand-in for the network manager as it publishes: a PUB socket on a free port of 127.0.0.1. Only the test's own
// thread publishes.
class StatusPublisher
{
public:
    StatusPublisher()
        : publisher{context, zmq::socket_type::pub}
    {
        publisher.set(zmq::sockopt::linger, 0);
        publisher.bind("tcp://127.0.0.1:*");
        endpoint = publisher.get(zmq::sockopt::last_endpoint);
    }

    StatusPublisher(const StatusPublisher&) = delete;
    StatusPublisher& operator=(const StatusPublisher&) = delete;

    void Publish(const std::string& topic, const std::string& payload)
    {
        const std::vector<zmq::const_buffer> frames{zmq::buffer(topic), zmq::buffer(payload)};
        (void)zmq::send_multipart(publisher, frames);
    }

    std::string endpoint;

private:
    zmq::context_t context;
    zmq::socket_t publisher;
};

// Reads the stream of events on a thread of its own, until it is destroyed.
class StreamReader
{
public:
    explicit StreamReader(int port)
        : thread{[this, port] { Read(port); }}
    {
    }

    // The stream sends at least once each quiet_period, so the reader notices soon that it should end.
    ~StreamReader()
    {
        reading = false;
        thread.join();
    }

    StreamReader(const StreamReader&) = delete;
    StreamReader& operator=(const StreamReader&) = delete;

    bool WaitFor(std::string_view part) const
    {
        const Clock::time_point deadline = Clock::now() + answer_timeout;
        while (!Holds(Text(), part))
        {
            if (Clock::now() > deadline)
            {
                return false;
            }

            std::this_thread::sleep_for(ask_again_after);
        }
        return true;
    }

    std::string Text() const
    {
        const std::lock_guard<std::mutex> lock{mutex};
        return text;
    }

private:
    // A stream that ends before the reader is told to stop says why at the end of the text.
    void Read(int port)
    {
        httplib::Client client{loopback, port};
        const httplib::Result result = client.Get("/api/events", [this](const char* data, std::size_t length)
            {
                const std::lock_guard<std::mutex> lock{mutex};
                text.append(data, length);
                return reading.load();
            });
        if (reading)
        {
            const std::lock_guard<std::mutex> lock{mutex};
            text += "[the stream ended: " + httplib::to_string(result.error()) + "]";
        }
    }

    std::atomic<bool> reading{true};
    mutable std::mutex mutex;
    std::string text;
    // Last, so it starts once the rest is there.
    std::thread thread;
};

web_gateway::Settings SettingsWithBroker(const std::string& broker)
{
    web_gateway::Settings settings = SettingsFor(no_manager);
    settings.broker = broker;
    return settings;
}

// One answer to GET /api/network. A request without an answer is a test failure that says why, and gives empty.
std::string NetworkAnswer(int port)
{
    httplib::Client client{loopback, port};
    const httplib::Result result = client.Get("/api/network");
    if (!result)
    {
        ADD_FAILURE() << "GET /api/network got no answer: " << httplib::to_string(result.error());
        return std::string{};
    }

    EXPECT_EQ(result->status, ok) << result->body;
    return result->body;
}

// Asks until the answer holds @p part, or answer_timeout passes. Giving up is a test failure that shows the last answer.
std::string AnswerHolding(int port, std::string_view part)
{
    const Clock::time_point deadline = Clock::now() + answer_timeout;
    std::string answer = NetworkAnswer(port);
    while (!Holds(answer, part))
    {
        if (Clock::now() > deadline)
        {
            ADD_FAILURE() << "No answer holding " << part << " within " << answer_timeout.count()
                          << " s; the last: " << answer;
            return answer;
        }

        std::this_thread::sleep_for(ask_again_after);
        answer = NetworkAnswer(port);
    }
    return answer;
}

// ZeroMQ's slow joiner: a SUB misses what is published before its subscription arrives. So @p status is published
// until the gateway has it; nothing published after that is lost.
bool Joined(StatusPublisher& broker, int port, const std::string& status, std::string_view part)
{
    const Clock::time_point deadline = Clock::now() + answer_timeout;
    while (true)
    {
        broker.Publish("status", status);
        if (Holds(NetworkAnswer(port), part))
        {
            return true;
        }

        if (Clock::now() > deadline)
        {
            ADD_FAILURE() << "The gateway had no status holding " << part << " within " << answer_timeout.count()
                          << " s";
            return false;
        }

        std::this_thread::sleep_for(ask_again_after);
    }
}

std::size_t Count(std::string_view text, std::string_view part)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(part); at != std::string_view::npos; at = text.find(part, at + part.size()))
    {
        ++count;
    }
    return count;
}

} // namespace

TEST(NetworkAreaTest, NetworkAnswerHasNoStatusBeforeTheFirst)
{
    StatusPublisher broker;
    web_gateway::WebGateway gateway{SettingsWithBroker(broker.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Get("/api/network");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, ok);
    EXPECT_EQ(result->get_header_value("Content-Type"), "application/json");
    EXPECT_EQ(result->body, "{\"following\":true,\"lastError\":\"\",\"ageMs\":null,\"status\":null,\"events\":[]}");
}

TEST(NetworkAreaTest, NetworkAnswerHoldsTheNewestStatus)
{
    StatusPublisher broker;
    web_gateway::WebGateway gateway{SettingsWithBroker(broker.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(Joined(broker, gateway.Port(), std::string{sample_status}, NowMarker(1764500090000)));

    const std::string answer = NetworkAnswer(gateway.Port());
    EXPECT_TRUE(Holds(answer, "{\"following\":true,\"lastError\":\"\",\"ageMs\":")) << answer;
    EXPECT_FALSE(Holds(answer, "\"ageMs\":null")) << answer;
    EXPECT_TRUE(Holds(answer, "\"status\":{\"endpoint\":\"tcp://0.0.0.0:5557\",\"startedMs\":1764500000000,"
                              "\"nowMs\":1764500090000,"
                              "\"totals\":{\"forwarded\":1200,\"notDelivered\":3,\"rejected\":1},"
                              "\"forwardedPerSecond\":null,"))
        << answer;
    EXPECT_TRUE(Holds(answer, "{\"name\":\"BPM\",\"address\":\"127.0.0.1:40112\",\"sinceMs\":1764500000500,"
                              "\"messages\":600,\"lastMessageMs\":1764500089900,\"perSecond\":null,"
                              "\"text\":{\"connectedFor\":\"1m 29s\",\"lastMessage\":\"0s ago\"}}"))
        << answer;
    // Times the broker does not know are 0, and have no text.
    EXPECT_TRUE(Holds(answer, "{\"name\":\"keepalive\",\"address\":\"unknown address\",\"sinceMs\":0,"
                              "\"messages\":42,\"lastMessageMs\":0,\"perSecond\":null,"
                              "\"text\":{\"connectedFor\":null,\"lastMessage\":null}}"))
        << answer;
    EXPECT_TRUE(Holds(answer, "\"unnamed\":[{\"address\":\"10.0.0.7:51234\",\"sinceMs\":1764500080000,"
                              "\"text\":{\"connectedFor\":\"10s\"}}],"
                              "\"text\":{\"upFor\":\"1m 30s\"}}"))
        << answer;
}

TEST(NetworkAreaTest, NetworkAnswerHoldsTheRatesBetweenTwoStatuses)
{
    StatusPublisher broker;
    web_gateway::WebGateway gateway{SettingsWithBroker(broker.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(Joined(broker, gateway.Port(), StatusJson(10000, 100, 10), NowMarker(10000)));

    broker.Publish("status", StatusJson(12000, 300, 30));
    const std::string answer = AnswerHolding(gateway.Port(), NowMarker(12000));
    EXPECT_TRUE(Holds(answer, "\"forwardedPerSecond\":100.0,")) << answer;
    EXPECT_TRUE(Holds(answer, "\"name\":\"A\",")) << answer;
    EXPECT_TRUE(Holds(answer, "\"messages\":30,\"lastMessageMs\":0,\"perSecond\":10.0,")) << answer;
}

TEST(NetworkAreaTest, NetworkAnswerHoldsTheEventsOldestFirst)
{
    StatusPublisher broker;
    web_gateway::WebGateway gateway{SettingsWithBroker(broker.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(Joined(broker, gateway.Port(), StatusJson(10000, 0, 0), NowMarker(10000)));

    broker.Publish("event", EventJson("joined", "A", "joined from 127.0.0.1:40000"));
    broker.Publish("event", EventJson("left", "A", "left 127.0.0.1:40000 after 2s, 1 message"));
    const std::string answer = AnswerHolding(gateway.Port(), "\"kind\":\"left\"");
    EXPECT_TRUE(Holds(answer, "\"events\":[{\"sequence\":1,\"timeMs\":1764500012345,\"level\":\"info\","
                              "\"kind\":\"joined\",\"name\":\"A\",\"text\":\"joined from 127.0.0.1:40000\"},"
                              "{\"sequence\":2,\"timeMs\":1764500012345,\"level\":\"info\",\"kind\":\"left\","
                              "\"name\":\"A\",\"text\":\"left 127.0.0.1:40000 after 2s, 1 message\"}]}"))
        << answer;
}

TEST(NetworkAreaTest, EventTextIsSentOnOneLine)
{
    StatusPublisher broker;
    web_gateway::WebGateway gateway{SettingsWithBroker(broker.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(Joined(broker, gateway.Port(), StatusJson(10000, 0, 0), NowMarker(10000)));

    // A line break in an event would end its line of the stream; a quote would end its text.
    broker.Publish("event", EventJson("rejected", "A -> B", R"(say \"hi\"\nbye)"));
    const std::string answer = AnswerHolding(gateway.Port(), "\"kind\":\"rejected\"");
    EXPECT_TRUE(Holds(answer, R"("name":"A -> B","text":"say \"hi\"\u000abye"})")) << answer;
}

TEST(NetworkAreaTest, NetworkAnswerSaysWhyTheBrokerIsNotFollowed)
{
    web_gateway::WebGateway gateway{SettingsWithBroker("bogus://nowhere")};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    const std::string answer = NetworkAnswer(gateway.Port());
    EXPECT_TRUE(Holds(answer, "{\"following\":false,\"lastError\":\"Cannot follow bogus://nowhere: ")) << answer;
    EXPECT_TRUE(Holds(answer, "\"status\":null")) << answer;
}

TEST(NetworkAreaTest, StreamSaysNothingOfTheNetworkBeforeTheFirstStatus)
{
    StatusPublisher broker;
    web_gateway::WebGateway gateway{SettingsWithBroker(broker.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    // What the stream sends when it opens comes at once, in one piece.
    const std::string text = ReadStream(gateway.Port(), "\n\n");
    EXPECT_TRUE(Holds(text, "event: quiet\n")) << text;
    EXPECT_FALSE(Holds(text, "event: network\n")) << text;
    EXPECT_FALSE(Holds(text, "event: brokerEvents\n")) << text;
}

TEST(NetworkAreaTest, StreamSendsTheNewestStatusWhenItOpens)
{
    StatusPublisher broker;
    web_gateway::WebGateway gateway{SettingsWithBroker(broker.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(Joined(broker, gateway.Port(), std::string{sample_status}, NowMarker(1764500090000)));

    const std::string text = ReadStream(gateway.Port(), "\"text\":{\"upFor\":");
    EXPECT_TRUE(Holds(text, "\n\nevent: network\ndata: {\"following\":true,\"lastError\":\"\",\"ageMs\":")) << text;
    EXPECT_TRUE(Holds(text, "\"status\":{\"endpoint\":\"tcp://0.0.0.0:5557\",")) << text;
    EXPECT_TRUE(Holds(text, "{\"name\":\"BPM\",")) << text;
    EXPECT_TRUE(Holds(text, "\"unnamed\":[{\"address\":\"10.0.0.7:51234\",")) << text;
}

TEST(NetworkAreaTest, StreamSendsEveryStatusAsItComes)
{
    StatusPublisher broker;
    web_gateway::WebGateway gateway{SettingsWithBroker(broker.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(Joined(broker, gateway.Port(), StatusJson(10000, 0, 0), NowMarker(10000)));

    const StreamReader reader{gateway.Port()};
    ASSERT_TRUE(reader.WaitFor(NowMarker(10000))) << reader.Text();
    // A stream that only looked each quiet_period would have the newest of these, not each.
    for (const std::int64_t nowMs : {11000, 12000, 13000})
    {
        broker.Publish("status", StatusJson(nowMs, 0, 0));
        std::this_thread::sleep_for(status_gap);
    }

    ASSERT_TRUE(reader.WaitFor(NowMarker(13000))) << reader.Text();
    const std::string text = reader.Text();
    EXPECT_TRUE(Holds(text, NowMarker(11000))) << text;
    EXPECT_TRUE(Holds(text, NowMarker(12000))) << text;
}

TEST(NetworkAreaTest, StreamSendsTheBrokerEventsItHasNotHad)
{
    StatusPublisher broker;
    web_gateway::WebGateway gateway{SettingsWithBroker(broker.endpoint)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    ASSERT_TRUE(Joined(broker, gateway.Port(), StatusJson(10000, 0, 0), NowMarker(10000)));
    broker.Publish("event", EventJson("joined", "A", "first"));
    broker.Publish("event", EventJson("left", "A", "second"));
    (void)AnswerHolding(gateway.Port(), "\"text\":\"second\"");

    const StreamReader reader{gateway.Port()};
    ASSERT_TRUE(reader.WaitFor("\"text\":\"second\"")) << reader.Text();
    broker.Publish("event", EventJson("takeover", "B", "third"));
    ASSERT_TRUE(reader.WaitFor("\"text\":\"third\"")) << reader.Text();

    const std::string text = reader.Text();
    EXPECT_TRUE(Holds(text, "event: brokerEvents\ndata: [{\"sequence\":1,\"timeMs\":1764500012345,"
                            "\"level\":\"info\",\"kind\":\"joined\",\"name\":\"A\",\"text\":\"first\"},"
                            "{\"sequence\":2,"))
        << text;
    EXPECT_TRUE(Holds(text, "event: brokerEvents\ndata: [{\"sequence\":3,\"timeMs\":1764500012345,"
                            "\"level\":\"info\",\"kind\":\"takeover\",\"name\":\"B\",\"text\":\"third\"}]\n\n"))
        << text;
    EXPECT_EQ(Count(text, "\"text\":\"first\""), 1U) << text;
}

TEST(NetworkAreaTest, ServesTheNetworkView)
{
    web_gateway::WebGateway gateway{SettingsFor(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};

    const httplib::Result page = client.Get("/");
    ASSERT_TRUE(page);
    EXPECT_TRUE(Holds(page->body, "<script src=\"network.js\"></script>")) << page->body;
    EXPECT_TRUE(Holds(page->body, "<link rel=\"stylesheet\" href=\"network.css\">")) << page->body;

    const httplib::Result script = client.Get("/network.js");
    ASSERT_TRUE(script);
    EXPECT_EQ(script->status, ok);
    EXPECT_EQ(script->get_header_value("Content-Type"), "text/javascript; charset=utf-8");
    EXPECT_TRUE(Holds(script->body, "window.Goz.on('network'")) << script->body;
    EXPECT_TRUE(Holds(script->body, "window.Goz.on('brokerEvents'")) << script->body;

    const httplib::Result style = client.Get("/network.css");
    ASSERT_TRUE(style);
    EXPECT_EQ(style->status, ok);
    EXPECT_EQ(style->get_header_value("Content-Type"), "text/css; charset=utf-8");
}
