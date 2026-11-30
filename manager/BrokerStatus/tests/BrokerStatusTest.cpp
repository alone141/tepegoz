#include <gtest/gtest.h>

#include "BrokerStatus.hpp"
#include "Logger.hpp"
#include "NetworkManager.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#include <zmq.hpp>
#include <zmq_addon.hpp>

namespace
{

using Clock = std::chrono::steady_clock;

constexpr const char* loopback_any_port = "tcp://127.0.0.1:*";
constexpr std::chrono::seconds wait_timeout{5};
constexpr std::chrono::milliseconds check_step{10};
constexpr std::chrono::milliseconds publish_step{20};
constexpr std::chrono::milliseconds status_period{100};
constexpr int receive_timeout_ms = 2000;
constexpr int routable_attempts = 50;
// More than a follower keeps.
constexpr std::size_t many_events = broker_status::max_events + 10;
constexpr std::size_t reader_threads = 4;
constexpr std::size_t read_events = 200;

// A status as the broker writes it: a dealer with its connection, one known without it, and one unnamed connection.
constexpr std::string_view sample_status =
    R"({"version":1,"endpoint":"tcp://0.0.0.0:5557","started":1764500000000,"now":1764500090000,)"
    R"("totals":{"forwarded":1200,"notDelivered":3,"rejected":1},)"
    R"("dealers":[{"name":"BPM","address":"127.0.0.1:40112","since":1764500000500,"messages":600,)"
    R"("lastMessage":1764500089900},)"
    R"({"name":"keepalive","address":"unknown address","since":0,"messages":42,"lastMessage":0}],)"
    R"("unnamed":[{"address":"10.0.0.7:51234","since":1764500080000}]})";

constexpr std::string_view sample_event = R"({"version":1,"time":1764500012345,"level":"info","kind":"joined",)"
                                          R"("name":"keepalive","text":"joined from 127.0.0.1:40200"})";

// The text of @p text with @p part replaced by @p by. A part that is not there fails the test.
std::string Replaced(std::string_view text, std::string_view part, std::string_view by)
{
    std::string result{text};
    const std::size_t at = result.find(part);
    if (at == std::string::npos)
    {
        ADD_FAILURE() << "The sample has no " << part;
        return result;
    }

    result.replace(at, part.size(), by);
    return result;
}

// Why ParseMessage finds the message malformed; empty when it does not.
std::string ReasonFor(std::string_view topic, std::string_view payload)
{
    broker_status::BrokerMessage out{};
    std::string reason;
    if (broker_status::ParseMessage(topic, payload, out, reason) != broker_status::ParseCode::Malformed)
    {
        return std::string{};
    }

    return reason;
}

broker_status::Dealer DealerEntry(const std::string& name, std::int64_t sinceMs, std::uint64_t messages)
{
    broker_status::Dealer dealer{};
    dealer.name = name;
    dealer.address = "127.0.0.1:40000";
    dealer.sinceMs = sinceMs;
    dealer.messages = messages;
    return dealer;
}

broker_status::BrokerStatus StatusAt(std::int64_t startedMs, std::int64_t nowMs, std::uint64_t forwarded,
                                     std::vector<broker_status::Dealer> dealers)
{
    broker_status::BrokerStatus status{};
    status.endpoint = "tcp://0.0.0.0:5557";
    status.startedMs = startedMs;
    status.nowMs = nowMs;
    status.forwarded = forwarded;
    status.dealers = std::move(dealers);
    return status;
}

// A status with one dealer, A, as the broker writes it.
std::string StatusJson(std::int64_t nowMs, std::uint64_t forwarded, std::uint64_t messagesOfA)
{
    return R"({"version":1,"endpoint":"tcp://0.0.0.0:5557","started":1000,"now":)" + std::to_string(nowMs) +
           R"(,"totals":{"forwarded":)" + std::to_string(forwarded) + R"(,"notDelivered":0,"rejected":0},)" +
           R"("dealers":[{"name":"A","address":"127.0.0.1:40000","since":1000,"messages":)" +
           std::to_string(messagesOfA) + R"(,"lastMessage":0}],"unnamed":[]})";
}

std::string EventJson(const std::string& kind, const std::string& name, const std::string& text)
{
    return R"({"version":1,"time":1764500012345,"level":"info","kind":")" + kind + R"(","name":")" + name +
           R"(","text":")" + text + R"("})";
}

// Checks @p done every check_step until it holds or wait_timeout has passed.
template <typename Check>
bool WaitUntil(Check done)
{
    const Clock::time_point deadline = Clock::now() + wait_timeout;
    while (!done())
    {
        if (Clock::now() > deadline)
        {
            return false;
        }

        std::this_thread::sleep_for(check_step);
    }

    return true;
}

// A stand-in broker: a PUB socket on a free port of 127.0.0.1. Only the test's own thread publishes.
class FakeBroker
{
public:
    FakeBroker()
        : publisher{context, zmq::socket_type::pub}
    {
        publisher.set(zmq::sockopt::linger, 0);
        publisher.bind(loopback_any_port);
        endpoint = publisher.get(zmq::sockopt::last_endpoint);
    }

    FakeBroker(const FakeBroker&) = delete;
    FakeBroker& operator=(const FakeBroker&) = delete;

    void Publish(const std::vector<std::string>& frames)
    {
        std::vector<zmq::const_buffer> buffers;
        for (const std::string& frame : frames)
        {
            buffers.push_back(zmq::buffer(frame));
        }

        (void)zmq::send_multipart(publisher, buffers);
    }

    // ZeroMQ's slow joiner: a SUB misses what is published before its subscription arrives. So @p status is
    // published until the follower has a status; nothing published after that is lost.
    bool Join(const broker_status::BrokerFollower& follower, const std::string& status)
    {
        const Clock::time_point deadline = Clock::now() + wait_timeout;
        while (follower.Latest().statuses == 0)
        {
            if (Clock::now() > deadline)
            {
                return false;
            }

            Publish({"status", status});
            std::this_thread::sleep_for(publish_step);
        }

        return true;
    }

    std::string endpoint;

private:
    zmq::context_t context;
    zmq::socket_t publisher;
};

// The process-wide log, which the real broker writes to, says nothing below an error for one test.
class QuietLog
{
public:
    QuietLog()
    {
        logger::Logger::Instance().SetMinimum(logger::Level::Error);
    }

    ~QuietLog()
    {
        logger::Logger::Instance().SetMinimum(logger::Level::Debug);
    }

    QuietLog(const QuietLog&) = delete;
    QuietLog& operator=(const QuietLog&) = delete;
};

// The real broker on free ports of 127.0.0.1, publishing its status every status_period. It forwards on a thread of
// its own until the test ends.
class RunningBroker
{
public:
    RunningBroker()
        : broker{loopback_any_port, Publishing()}
    {
        std::string error;
        bound = broker.Bind(error) == network_manager::BindCode::Ok;
        if (bound)
        {
            loop = std::thread{[this]
                {
                    std::string runError;
                    (void)broker.Run(runError);
                }};
        }
    }

    ~RunningBroker()
    {
        broker.RequestStop();
        if (loop.joinable())
        {
            loop.join();
        }
    }

    RunningBroker(const RunningBroker&) = delete;
    RunningBroker& operator=(const RunningBroker&) = delete;

    bool Bound() const
    {
        return bound;
    }

    std::string Endpoint() const
    {
        return broker.Endpoint();
    }

    std::string StatusEndpoint() const
    {
        return broker.StatusEndpoint();
    }

private:
    static network_manager::MonitorSettings Publishing()
    {
        network_manager::MonitorSettings settings{};
        settings.statusEndpoint = loopback_any_port;
        settings.statusPeriod = status_period;
        return settings;
    }

    network_manager::NetworkManager broker;
    bool bound = false;
    std::thread loop;
};

zmq::socket_t ConnectDealer(zmq::context_t& context, const std::string& identity, const std::string& endpoint)
{
    zmq::socket_t dealer{context, zmq::socket_type::dealer};
    dealer.set(zmq::sockopt::linger, 0);
    dealer.set(zmq::sockopt::rcvtimeo, receive_timeout_ms);
    dealer.set(zmq::sockopt::routing_id, identity);
    dealer.connect(endpoint);
    return dealer;
}

void Send(zmq::socket_t& dealer, const std::vector<std::string>& frames)
{
    std::vector<zmq::const_buffer> buffers;
    for (const std::string& frame : frames)
    {
        buffers.push_back(zmq::buffer(frame));
    }

    (void)zmq::send_multipart(dealer, buffers);
}

// The broker drops messages to a dealer it has not accepted yet, so the dealer pings itself until one comes back.
// That also names it at the broker.
bool WaitUntilRoutable(zmq::socket_t& dealer, const std::string& identity)
{
    zmq::pollitem_t item{dealer.handle(), 0, ZMQ_POLLIN, 0};
    for (int attempt = 0; attempt < routable_attempts; ++attempt)
    {
        Send(dealer, {identity, "ping"});
        if (zmq::poll(&item, 1, std::chrono::milliseconds{100}) == 0)
        {
            continue;
        }

        while (zmq::poll(&item, 1, std::chrono::milliseconds{50}) > 0)
        {
            zmq::message_t ignored{};
            while (dealer.recv(ignored, zmq::recv_flags::dontwait).has_value())
            {
            }
        }

        return true;
    }

    return false;
}

// The newest event of @p kind, and of @p name unless it is empty.
std::optional<broker_status::BrokerEvent> FindEvent(const broker_status::BrokerFollower& follower,
                                                    const std::string& kind, const std::string& name)
{
    std::optional<broker_status::BrokerEvent> found{};
    for (const broker_status::NumberedEvent& numbered : follower.EventsAfter(0))
    {
        if (numbered.event.kind == kind && (name.empty() || numbered.event.name == name))
        {
            found = numbered.event;
        }
    }

    return found;
}

// A pointer, not std::optional: the rate is read in place.
const broker_status::DealerRate* RateOf(const broker_status::Snapshot& snapshot, const std::string& name)
{
    for (const broker_status::DealerRate& rate : snapshot.rates)
    {
        if (rate.name == name)
        {
            return &rate;
        }
    }

    return nullptr;
}

bool StartsWith(std::string_view text, std::string_view start)
{
    return text.substr(0, start.size()) == start;
}

} // namespace

TEST(BrokerStatusTest, ParsesStatusWithEveryField)
{
    broker_status::BrokerMessage out{};
    std::string reason;
    ASSERT_EQ(broker_status::ParseMessage("status", sample_status, out, reason), broker_status::ParseCode::Ok);
    EXPECT_EQ(out.kind, broker_status::MessageKind::Status);
    const broker_status::BrokerStatus& status = out.status;
    EXPECT_EQ(status.endpoint, "tcp://0.0.0.0:5557");
    EXPECT_EQ(status.startedMs, 1764500000000);
    EXPECT_EQ(status.nowMs, 1764500090000);
    EXPECT_EQ(status.forwarded, 1200u);
    EXPECT_EQ(status.notDelivered, 3u);
    EXPECT_EQ(status.rejected, 1u);
    ASSERT_EQ(status.dealers.size(), 2u);
    EXPECT_EQ(status.dealers[0].name, "BPM");
    EXPECT_EQ(status.dealers[0].address, "127.0.0.1:40112");
    EXPECT_EQ(status.dealers[0].sinceMs, 1764500000500);
    EXPECT_EQ(status.dealers[0].messages, 600u);
    EXPECT_EQ(status.dealers[0].lastMessageMs, 1764500089900);
    EXPECT_EQ(status.dealers[1].name, "keepalive");
    EXPECT_EQ(status.dealers[1].address, "unknown address");
    EXPECT_EQ(status.dealers[1].sinceMs, 0);
    EXPECT_EQ(status.dealers[1].lastMessageMs, 0);
    ASSERT_EQ(status.unnamed.size(), 1u);
    EXPECT_EQ(status.unnamed[0].address, "10.0.0.7:51234");
    EXPECT_EQ(status.unnamed[0].sinceMs, 1764500080000);
}

TEST(BrokerStatusTest, ParsesStatusWithNobodyConnected)
{
    const std::string payload = R"({"version":1,"endpoint":"tcp://0.0.0.0:5557","started":1,"now":2,)"
                                R"("totals":{"forwarded":0,"notDelivered":0,"rejected":0},"dealers":[],"unnamed":[]})";
    broker_status::BrokerMessage out{};
    std::string reason;
    ASSERT_EQ(broker_status::ParseMessage("status", payload, out, reason), broker_status::ParseCode::Ok);
    EXPECT_TRUE(out.status.dealers.empty());
    EXPECT_TRUE(out.status.unnamed.empty());
}

TEST(BrokerStatusTest, ParsesEvent)
{
    broker_status::BrokerMessage out{};
    std::string reason;
    ASSERT_EQ(broker_status::ParseMessage("event", sample_event, out, reason), broker_status::ParseCode::Ok);
    EXPECT_EQ(out.kind, broker_status::MessageKind::Event);
    EXPECT_EQ(out.event.timeMs, 1764500012345);
    EXPECT_EQ(out.event.level, "info");
    EXPECT_EQ(out.event.kind, "joined");
    EXPECT_EQ(out.event.name, "keepalive");
    EXPECT_EQ(out.event.text, "joined from 127.0.0.1:40200");
}

TEST(BrokerStatusTest, ReadsTextEscapedAsTheBrokerWritesIt)
{
    // The broker escapes " and \ with a backslash, and the other bytes below 0x20 as \u00XX.
    const std::string payload = R"({"version":1,"time":1,"level":"warning","kind":"rejected",)"
                                R"("name":"say \"hi\" \\o/","text":"a\u0007b\u001fc"})";
    broker_status::BrokerMessage out{};
    std::string reason;
    ASSERT_EQ(broker_status::ParseMessage("event", payload, out, reason), broker_status::ParseCode::Ok) << reason;
    EXPECT_EQ(out.event.name, "say \"hi\" \\o/");
    EXPECT_EQ(out.event.text, "a\x07"
                              "b\x1f"
                              "c");
}

TEST(BrokerStatusTest, UnknownTopicIsSkippedAndLeavesOutUnchanged)
{
    broker_status::BrokerMessage out{};
    out.event.name = "before";
    std::string reason;
    EXPECT_EQ(broker_status::ParseMessage("health", sample_status, out, reason),
              broker_status::ParseCode::UnknownTopic);
    // A SUB subscribed to "status" also gets "statuses": a subscription matches the start of a topic.
    EXPECT_EQ(broker_status::ParseMessage("statuses", sample_status, out, reason),
              broker_status::ParseCode::UnknownTopic);
    EXPECT_EQ(broker_status::ParseMessage("", "not even JSON", out, reason), broker_status::ParseCode::UnknownTopic);
    EXPECT_EQ(out.event.name, "before");
    EXPECT_TRUE(reason.empty());
}

TEST(BrokerStatusTest, OtherVersionIsSkippedBeforeItsFieldsAreRead)
{
    broker_status::BrokerMessage out{};
    std::string reason;
    EXPECT_EQ(broker_status::ParseMessage("status", R"({"version":2,"something":"else"})", out, reason),
              broker_status::ParseCode::OtherVersion);
    EXPECT_EQ(broker_status::ParseMessage("event", Replaced(sample_event, R"("version":1,)", ""), out, reason),
              broker_status::ParseCode::OtherVersion);
    EXPECT_EQ(broker_status::ParseMessage("event", Replaced(sample_event, R"("version":1)", R"("version":"1")"), out,
                                          reason),
              broker_status::ParseCode::OtherVersion);
    EXPECT_TRUE(reason.empty());
}

TEST(BrokerStatusTest, PayloadThatIsNotJsonIsMalformed)
{
    EXPECT_TRUE(StartsWith(ReasonFor("status", R"({"version":1,"endpoint":"tcp)"), "status is not JSON: "));
    EXPECT_TRUE(StartsWith(ReasonFor("event", std::string{sample_event} + "}"), "event is not JSON: "));
    EXPECT_EQ(ReasonFor("event", "[1, 2]"), "event is not a JSON object");
    EXPECT_EQ(ReasonFor("event", ""), "event is not a JSON object");
    EXPECT_EQ(ReasonFor("status", "just words"), "status is not a JSON object");
}

TEST(BrokerStatusTest, MappingThatIsNotWrittenAsJsonIsMalformed)
{
    // The YAML parser reads both as a mapping: one cut short before its closing brace, and one in block style.
    const std::string cutShort{sample_event.substr(0, sample_event.size() - 1)};
    EXPECT_EQ(ReasonFor("event", cutShort), "event is not a JSON object");
    EXPECT_EQ(ReasonFor("event", "version: 1\ntime: 5\nlevel: info\nkind: joined\nname: a\ntext: b\n"),
              "event is not a JSON object");
    // Blanks around the object are allowed, as in JSON.
    broker_status::BrokerMessage out{};
    std::string reason;
    EXPECT_EQ(broker_status::ParseMessage("event", " \n" + std::string{sample_event} + "\r\n", out, reason),
              broker_status::ParseCode::Ok);
}

TEST(BrokerStatusTest, MissingFieldIsMalformedAndNamed)
{
    EXPECT_EQ(ReasonFor("status", Replaced(sample_status, R"("endpoint":"tcp://0.0.0.0:5557",)", "")),
              "status misses or mistypes a field: endpoint");
    EXPECT_EQ(ReasonFor("status", Replaced(sample_status, R"(,"rejected":1)", "")),
              "status misses or mistypes a field: totals.rejected");
    EXPECT_EQ(ReasonFor("status", Replaced(sample_status, R"(,"messages":42)", "")),
              "status misses or mistypes a field: dealers[1].messages");
    EXPECT_EQ(ReasonFor("event", Replaced(sample_event, R"(,"text":"joined from 127.0.0.1:40200")", "")),
              "event misses or mistypes a field: text");
}

TEST(BrokerStatusTest, MistypedFieldIsMalformedAndNamed)
{
    EXPECT_EQ(ReasonFor("status", Replaced(sample_status, R"("name":"BPM")", R"("name":7)")),
              "status misses or mistypes a field: dealers[0].name");
    EXPECT_EQ(ReasonFor("status", Replaced(sample_status, R"("messages":600)", R"("messages":"600")")),
              "status misses or mistypes a field: dealers[0].messages");
    EXPECT_EQ(ReasonFor("status", Replaced(sample_status, R"("forwarded":1200)", R"("forwarded":-1)")),
              "status misses or mistypes a field: totals.forwarded");
    EXPECT_EQ(ReasonFor("status", Replaced(sample_status, R"({"forwarded":1200,"notDelivered":3,"rejected":1})",
                                           "[1200,3,1]")),
              "status misses or mistypes a field: totals");
    EXPECT_EQ(ReasonFor("status", Replaced(sample_status, R"([{"address":"10.0.0.7:51234","since":1764500080000}])",
                                           R"({"address":"10.0.0.7:51234","since":1764500080000})")),
              "status misses or mistypes a field: unnamed");
    EXPECT_EQ(ReasonFor("status", Replaced(sample_status, R"({"address":"10.0.0.7:51234","since":1764500080000})",
                                           R"("10.0.0.7:51234")")),
              "status misses or mistypes a field: unnamed[0]");
    EXPECT_EQ(ReasonFor("event", Replaced(sample_event, R"("time":1764500012345)", R"("time":1.5)")),
              "event misses or mistypes a field: time");
}

TEST(BrokerStatusTest, MalformedMessageLeavesOutUnchanged)
{
    broker_status::BrokerMessage out{};
    out.kind = broker_status::MessageKind::Event;
    out.event.name = "before";
    std::string reason;
    EXPECT_EQ(broker_status::ParseMessage("status", Replaced(sample_status, R"("now":1764500090000,)", ""), out,
                                          reason),
              broker_status::ParseCode::Malformed);
    EXPECT_EQ(reason, "status misses or mistypes a field: now");
    EXPECT_EQ(out.kind, broker_status::MessageKind::Event);
    EXPECT_EQ(out.event.name, "before");
    EXPECT_TRUE(out.status.dealers.empty());
}

TEST(BrokerStatusTest, RatesWithoutAnEarlierStatusHaveNoFigure)
{
    const broker_status::BrokerStatus current =
        StatusAt(1000, 12000, 300, {DealerEntry("A", 1000, 30), DealerEntry("B", 2000, 5)});
    const std::vector<broker_status::DealerRate> rates = broker_status::MessageRates(nullptr, current);
    ASSERT_EQ(rates.size(), 2u);
    EXPECT_EQ(rates[0].name, "A");
    EXPECT_FALSE(rates[0].perSecond.has_value());
    EXPECT_EQ(rates[1].name, "B");
    EXPECT_FALSE(rates[1].perSecond.has_value());
    EXPECT_FALSE(broker_status::ForwardedRate(nullptr, current).has_value());
}

TEST(BrokerStatusTest, RatesBetweenTwoStatuses)
{
    const broker_status::BrokerStatus previous = StatusAt(1000, 10000, 100, {DealerEntry("A", 1000, 10)});
    const broker_status::BrokerStatus current = StatusAt(1000, 12000, 300, {DealerEntry("A", 1000, 30)});
    const std::vector<broker_status::DealerRate> rates = broker_status::MessageRates(&previous, current);
    ASSERT_EQ(rates.size(), 1u);
    ASSERT_TRUE(rates[0].perSecond.has_value());
    EXPECT_DOUBLE_EQ(rates[0].perSecond.value(), 10.0);
    const std::optional<double> forwarded = broker_status::ForwardedRate(&previous, current);
    ASSERT_TRUE(forwarded.has_value());
    EXPECT_DOUBLE_EQ(forwarded.value(), 100.0);
}

TEST(BrokerStatusTest, NewDealerHasNoRate)
{
    const broker_status::BrokerStatus previous = StatusAt(1000, 10000, 100, {DealerEntry("A", 1000, 10)});
    const broker_status::BrokerStatus current =
        StatusAt(1000, 11000, 120, {DealerEntry("A", 1000, 12), DealerEntry("B", 10500, 4)});
    const std::vector<broker_status::DealerRate> rates = broker_status::MessageRates(&previous, current);
    ASSERT_EQ(rates.size(), 2u);
    ASSERT_TRUE(rates[0].perSecond.has_value());
    EXPECT_DOUBLE_EQ(rates[0].perSecond.value(), 2.0);
    EXPECT_EQ(rates[1].name, "B");
    EXPECT_FALSE(rates[1].perSecond.has_value());
}

TEST(BrokerStatusTest, ReconnectedDealerHasNoRate)
{
    const broker_status::BrokerStatus previous = StatusAt(1000, 10000, 100, {DealerEntry("A", 1000, 10)});
    const broker_status::BrokerStatus current = StatusAt(1000, 11000, 150, {DealerEntry("A", 10600, 50)});
    const std::vector<broker_status::DealerRate> rates = broker_status::MessageRates(&previous, current);
    ASSERT_EQ(rates.size(), 1u);
    EXPECT_FALSE(rates[0].perSecond.has_value());
    // The broker itself did not restart, so its own rate has a figure.
    EXPECT_TRUE(broker_status::ForwardedRate(&previous, current).has_value());
}

TEST(BrokerStatusTest, DealerWhoseCountWentBackHasNoRate)
{
    const broker_status::BrokerStatus previous = StatusAt(1000, 10000, 100, {DealerEntry("A", 1000, 10)});
    const broker_status::BrokerStatus current = StatusAt(1000, 11000, 100, {DealerEntry("A", 1000, 3)});
    const std::vector<broker_status::DealerRate> rates = broker_status::MessageRates(&previous, current);
    ASSERT_EQ(rates.size(), 1u);
    EXPECT_FALSE(rates[0].perSecond.has_value());
}

TEST(BrokerStatusTest, RatesNeedTimeToAdvance)
{
    const broker_status::BrokerStatus previous = StatusAt(1000, 10000, 100, {DealerEntry("A", 1000, 10)});
    const broker_status::BrokerStatus same = StatusAt(1000, 10000, 100, {DealerEntry("A", 1000, 10)});
    const broker_status::BrokerStatus earlier = StatusAt(1000, 9000, 120, {DealerEntry("A", 1000, 12)});
    EXPECT_FALSE(broker_status::MessageRates(&previous, same)[0].perSecond.has_value());
    EXPECT_FALSE(broker_status::MessageRates(&previous, earlier)[0].perSecond.has_value());
    EXPECT_FALSE(broker_status::ForwardedRate(&previous, same).has_value());
    EXPECT_FALSE(broker_status::ForwardedRate(&previous, earlier).has_value());
}

TEST(BrokerStatusTest, ForwardedRateAfterBrokerRestartHasNoFigure)
{
    const broker_status::BrokerStatus previous = StatusAt(1000, 10000, 500, {DealerEntry("A", 1000, 10)});
    const broker_status::BrokerStatus restarted = StatusAt(10500, 11000, 3, {DealerEntry("A", 10600, 1)});
    EXPECT_FALSE(broker_status::ForwardedRate(&previous, restarted).has_value());
    EXPECT_FALSE(broker_status::MessageRates(&previous, restarted)[0].perSecond.has_value());
}

TEST(BrokerStatusTest, FormatAgeAsTheMonitorDoes)
{
    EXPECT_EQ(broker_status::FormatAge(45000), "45s");
    EXPECT_EQ(broker_status::FormatAge(999), "0s");
    EXPECT_EQ(broker_status::FormatAge(-5000), "0s");
    EXPECT_EQ(broker_status::FormatAge(60000), "1m 00s");
    EXPECT_EQ(broker_status::FormatAge((12 * 60 + 3) * 1000), "12m 03s");
    EXPECT_EQ(broker_status::FormatAge((5 * 3600 + 7 * 60 + 59) * 1000), "5h 07m");
    EXPECT_EQ(broker_status::FormatAge((2 * 86400 + 3 * 3600 + 59 * 60) * 1000LL), "2d 03h");
}

TEST(BrokerStatusTest, FollowerHasNothingBeforeTheFirstStatus)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    EXPECT_FALSE(follower.Latest().following);
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    const broker_status::Snapshot snapshot = follower.Latest();
    EXPECT_TRUE(snapshot.following);
    EXPECT_FALSE(snapshot.status.has_value());
    EXPECT_EQ(snapshot.statuses, 0u);
    EXPECT_EQ(snapshot.lastEvent, 0u);
    EXPECT_TRUE(snapshot.lastError.empty());
    EXPECT_TRUE(follower.EventsAfter(0).empty());
}

TEST(BrokerStatusTest, FollowerKeepsTheNewestStatusAndItsRates)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 100, 10)));
    const broker_status::Snapshot first = follower.Latest();
    ASSERT_TRUE(first.status.has_value());
    EXPECT_EQ(first.status->nowMs, 10000);
    ASSERT_EQ(first.rates.size(), 1u);
    EXPECT_FALSE(first.rates[0].perSecond.has_value());
    EXPECT_FALSE(first.forwardedRate.has_value());

    broker.Publish({"status", StatusJson(12000, 300, 30)});
    ASSERT_TRUE(WaitUntil([&follower]
        {
            const broker_status::Snapshot snapshot = follower.Latest();
            return snapshot.status.has_value() && snapshot.status->nowMs == 12000;
        }));
    const broker_status::Snapshot second = follower.Latest();
    EXPECT_GT(second.statuses, first.statuses);
    EXPECT_TRUE(second.statusAt > first.statusAt);
    ASSERT_EQ(second.rates.size(), 1u);
    EXPECT_EQ(second.rates[0].name, "A");
    ASSERT_TRUE(second.rates[0].perSecond.has_value());
    EXPECT_DOUBLE_EQ(second.rates[0].perSecond.value(), 10.0);
    ASSERT_TRUE(second.forwardedRate.has_value());
    EXPECT_DOUBLE_EQ(second.forwardedRate.value(), 100.0);
}

TEST(BrokerStatusTest, FollowerNumbersTheEventsInOrder)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 0, 0)));
    broker.Publish({"event", EventJson("joined", "A", "joined from 127.0.0.1:40000")});
    broker.Publish({"event", EventJson("left", "A", "left 127.0.0.1:40000 after 2s, 1 message")});
    broker.Publish({"event", EventJson("takeover", "B", "taken over by 127.0.0.1:40002")});
    ASSERT_TRUE(WaitUntil([&follower] { return follower.Latest().lastEvent == 3; }));

    const std::vector<broker_status::NumberedEvent> all = follower.EventsAfter(0);
    ASSERT_EQ(all.size(), 3u);
    EXPECT_EQ(all[0].sequence, 1u);
    EXPECT_EQ(all[0].event.kind, "joined");
    EXPECT_EQ(all[1].sequence, 2u);
    EXPECT_EQ(all[1].event.kind, "left");
    EXPECT_EQ(all[2].sequence, 3u);
    EXPECT_EQ(all[2].event.kind, "takeover");
    EXPECT_EQ(all[2].event.name, "B");

    const std::vector<broker_status::NumberedEvent> newer = follower.EventsAfter(2);
    ASSERT_EQ(newer.size(), 1u);
    EXPECT_EQ(newer[0].sequence, 3u);
    EXPECT_TRUE(follower.EventsAfter(3).empty());
}

TEST(BrokerStatusTest, FollowerKeepsOnlyTheLastEvents)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 0, 0)));
    for (std::size_t i = 0; i < many_events; ++i)
    {
        broker.Publish({"event", EventJson("notDelivered", "A -> B", "event " + std::to_string(i))});
    }
    ASSERT_TRUE(WaitUntil([&follower] { return follower.Latest().lastEvent == many_events; }));

    const std::vector<broker_status::NumberedEvent> kept = follower.EventsAfter(0);
    ASSERT_EQ(kept.size(), broker_status::max_events);
    EXPECT_EQ(kept.front().sequence, many_events - broker_status::max_events + 1);
    EXPECT_EQ(kept.front().event.text, "event " + std::to_string(many_events - broker_status::max_events));
    EXPECT_EQ(kept.back().sequence, many_events);
    EXPECT_EQ(kept.back().event.text, "event " + std::to_string(many_events - 1));
    // A caller further behind than what is kept gets everything kept, and sees the gap in the sequences.
    EXPECT_EQ(follower.EventsAfter(1).size(), broker_status::max_events);
}

TEST(BrokerStatusTest, FollowerCountsMalformedMessagesAndGoesOn)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 0, 0)));
    broker.Publish({"status", Replaced(StatusJson(11000, 0, 0), R"("totals":)", R"("sums":)")});
    broker.Publish({"event", EventJson("joined", "A", "joined"), "a third frame"});
    broker.Publish({"event", EventJson("joined", "A", "joined from 127.0.0.1:40000")});
    ASSERT_TRUE(WaitUntil([&follower] { return follower.Latest().lastEvent == 1; }));

    const broker_status::Snapshot snapshot = follower.Latest();
    EXPECT_EQ(snapshot.malformed, 2u);
    EXPECT_EQ(snapshot.lastError, "expected 2 frames (topic, JSON), got 3");
    EXPECT_TRUE(snapshot.following);
    ASSERT_TRUE(snapshot.status.has_value());
    EXPECT_EQ(snapshot.status->nowMs, 10000);
}

TEST(BrokerStatusTest, FollowerSkipsOtherVersionsAndTopics)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 0, 0)));
    broker.Publish({"status", R"({"version":2,"now":20000})"});
    broker.Publish({"statuses", StatusJson(30000, 0, 0)});
    broker.Publish({"event", EventJson("joined", "A", "joined from 127.0.0.1:40000")});
    ASSERT_TRUE(WaitUntil([&follower] { return follower.Latest().lastEvent == 1; }));

    const broker_status::Snapshot snapshot = follower.Latest();
    EXPECT_EQ(snapshot.skipped, 2u);
    EXPECT_EQ(snapshot.malformed, 0u);
    EXPECT_TRUE(snapshot.lastError.empty());
    ASSERT_TRUE(snapshot.status.has_value());
    EXPECT_EQ(snapshot.status->nowMs, 10000);
}

TEST(BrokerStatusTest, FollowerTellsOfNewsOnceItCanBeRead)
{
    FakeBroker broker;
    const broker_status::BrokerFollower* reader = nullptr;
    std::atomic<std::uint64_t> eventsWhenTold{0};
    broker_status::BrokerFollower follower{broker.endpoint, [&reader, &eventsWhenTold]
        {
            eventsWhenTold = reader->Latest().lastEvent;
        }};
    reader = &follower;
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 0, 0)));
    broker.Publish({"event", EventJson("joined", "A", "joined from 127.0.0.1:40000")});
    EXPECT_TRUE(WaitUntil([&eventsWhenTold] { return eventsWhenTold == 1; }));
}

TEST(BrokerStatusTest, FollowerDoesNotTellOfMessagesItDoesNotKeep)
{
    FakeBroker broker;
    const broker_status::BrokerFollower* reader = nullptr;
    std::atomic<int> told{0};
    std::atomic<std::uint64_t> eventsWhenTold{0};
    broker_status::BrokerFollower follower{broker.endpoint, [&reader, &told, &eventsWhenTold]
        {
            ++told;
            eventsWhenTold = reader->Latest().lastEvent;
        }};
    reader = &follower;
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 0, 0)));
    // Once the follower has told of this event, it has told of every status Join published before it.
    broker.Publish({"event", EventJson("joined", "A", "joined from 127.0.0.1:40000")});
    ASSERT_TRUE(WaitUntil([&eventsWhenTold] { return eventsWhenTold == 1; }));
    const int before = told;

    broker.Publish({"status", Replaced(StatusJson(11000, 0, 0), R"("totals":)", R"("sums":)")});
    broker.Publish({"status", R"({"version":2,"now":20000})"});
    ASSERT_TRUE(WaitUntil([&follower]
        {
            const broker_status::Snapshot snapshot = follower.Latest();
            return snapshot.malformed == 1 && snapshot.skipped == 1;
        }));
    std::this_thread::sleep_for(publish_step);
    EXPECT_EQ(told, before);
}

TEST(BrokerStatusTest, StartTwiceReturnsAlreadyStarted)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    EXPECT_EQ(follower.Start(), broker_status::StartCode::AlreadyStarted);
    follower.Stop();
    EXPECT_EQ(follower.Start(), broker_status::StartCode::AlreadyStarted);
}

TEST(BrokerStatusTest, BadEndpointIsRefusedAndSaysWhy)
{
    broker_status::BrokerFollower follower{"bogus://nowhere"};
    EXPECT_EQ(follower.Start(), broker_status::StartCode::BadEndpoint);
    const broker_status::Snapshot snapshot = follower.Latest();
    EXPECT_FALSE(snapshot.following);
    EXPECT_TRUE(StartsWith(snapshot.lastError, "Cannot follow bogus://nowhere: ")) << snapshot.lastError;
    follower.Stop();
}

TEST(BrokerStatusTest, StopBeforeStartDoesNothing)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    follower.Stop();
    EXPECT_EQ(follower.Start(), broker_status::StartCode::Ok);
}

TEST(BrokerStatusTest, StopEndsTheFollowingSoonAndKeepsWhatWasRead)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 0, 0)));
    broker.Publish({"event", EventJson("joined", "A", "joined from 127.0.0.1:40000")});
    ASSERT_TRUE(WaitUntil([&follower] { return follower.Latest().lastEvent == 1; }));

    const Clock::time_point before = Clock::now();
    follower.Stop();
    EXPECT_LT(Clock::now() - before, std::chrono::seconds{1});
    const broker_status::Snapshot snapshot = follower.Latest();
    EXPECT_FALSE(snapshot.following);
    EXPECT_TRUE(snapshot.status.has_value());
    EXPECT_EQ(follower.EventsAfter(0).size(), 1u);
}

TEST(BrokerStatusTest, MovedFollowerGoesOnFollowing)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 0, 0)));
    const broker_status::BrokerFollower moved{std::move(follower)};
    broker.Publish({"event", EventJson("joined", "A", "joined from 127.0.0.1:40000")});
    EXPECT_TRUE(WaitUntil([&moved] { return moved.Latest().lastEvent == 1; }));
}

TEST(BrokerStatusTest, SeveralThreadsReadWhileItFollows)
{
    FakeBroker broker;
    broker_status::BrokerFollower follower{broker.endpoint};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    ASSERT_TRUE(broker.Join(follower, StatusJson(10000, 0, 0)));

    std::atomic<bool> reading{true};
    std::atomic<int> problems{0};
    std::vector<std::thread> readers;
    for (std::size_t i = 0; i < reader_threads; ++i)
    {
        readers.emplace_back([&follower, &reading, &problems]
            {
                std::uint64_t seen = 0;
                while (reading)
                {
                    for (const broker_status::NumberedEvent& numbered : follower.EventsAfter(seen))
                    {
                        problems += numbered.sequence == seen + 1 ? 0 : 1;
                        seen = numbered.sequence;
                    }

                    const broker_status::Snapshot snapshot = follower.Latest();
                    problems += snapshot.lastEvent >= seen && snapshot.status.has_value() ? 0 : 1;
                }
            });
    }

    for (std::size_t i = 0; i < read_events; ++i)
    {
        broker.Publish({"event", EventJson("joined", "A", "joined " + std::to_string(i))});
        broker.Publish({"status", StatusJson(10000 + static_cast<std::int64_t>(i), i, i)});
    }
    EXPECT_TRUE(WaitUntil([&follower] { return follower.Latest().lastEvent == read_events; }));

    reading = false;
    for (std::thread& reader : readers)
    {
        reader.join();
    }
    EXPECT_EQ(problems, 0);
}

TEST(BrokerStatusTest, ReadsTheStatusTheRealBrokerPublishes)
{
    const QuietLog quiet;
    RunningBroker broker;
    ASSERT_TRUE(broker.Bound());
    ASSERT_FALSE(broker.StatusEndpoint().empty());
    broker_status::BrokerFollower follower{broker.StatusEndpoint()};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    zmq::context_t context{1};
    zmq::socket_t dealer = ConnectDealer(context, "A", broker.Endpoint());
    zmq::socket_t silent = ConnectDealer(context, "silent", broker.Endpoint());
    ASSERT_TRUE(WaitUntilRoutable(dealer, "A"));

    // Two statuses with A since it was named, so its rate has a figure, and the silent connection among the unnamed.
    ASSERT_TRUE(WaitUntil([&follower]
        {
            const broker_status::Snapshot snapshot = follower.Latest();
            const broker_status::DealerRate* rate = RateOf(snapshot, "A");
            return rate != nullptr && rate->perSecond.has_value() && snapshot.forwardedRate.has_value() &&
                   !snapshot.status->unnamed.empty();
        }));

    const broker_status::Snapshot snapshot = follower.Latest();
    const broker_status::BrokerStatus& status = snapshot.status.value();
    EXPECT_EQ(snapshot.malformed, 0u) << snapshot.lastError;
    EXPECT_EQ(snapshot.skipped, 0u);
    EXPECT_TRUE(StartsWith(status.endpoint, "tcp://127.0.0.1:")) << status.endpoint;
    EXPECT_GT(status.startedMs, 0);
    EXPECT_GE(status.nowMs, status.startedMs);
    EXPECT_GE(status.forwarded, 1u);
    ASSERT_EQ(status.dealers.size(), 1u);
    const broker_status::Dealer& named = status.dealers[0];
    EXPECT_EQ(named.name, "A");
    EXPECT_TRUE(StartsWith(named.address, "127.0.0.1:")) << named.address;
    EXPECT_GT(named.sinceMs, 0);
    EXPECT_GE(named.messages, 1u);
    EXPECT_GE(named.lastMessageMs, named.sinceMs);
    ASSERT_EQ(status.unnamed.size(), 1u);
    EXPECT_TRUE(StartsWith(status.unnamed[0].address, "127.0.0.1:")) << status.unnamed[0].address;
    EXPECT_GT(status.unnamed[0].sinceMs, 0);
    const broker_status::DealerRate* rate = RateOf(snapshot, "A");
    ASSERT_NE(rate, nullptr);
    ASSERT_TRUE(rate->perSecond.has_value());
    EXPECT_GE(rate->perSecond.value(), 0.0);
}

TEST(BrokerStatusTest, ReadsTheEventsTheRealBrokerPublishes)
{
    const QuietLog quiet;
    RunningBroker broker;
    ASSERT_TRUE(broker.Bound());
    broker_status::BrokerFollower follower{broker.StatusEndpoint()};
    ASSERT_EQ(follower.Start(), broker_status::StartCode::Ok);
    // Once a status has come, so do the events.
    ASSERT_TRUE(WaitUntil([&follower] { return follower.Latest().statuses > 0; }));

    zmq::context_t context{1};
    zmq::socket_t dealer = ConnectDealer(context, "ev", broker.Endpoint());
    ASSERT_TRUE(WaitUntilRoutable(dealer, "ev"));
    ASSERT_TRUE(WaitUntil([&follower] { return FindEvent(follower, "joined", "ev").has_value(); }));
    const broker_status::BrokerEvent joined = FindEvent(follower, "joined", "ev").value();
    EXPECT_EQ(joined.level, "info");
    EXPECT_TRUE(StartsWith(joined.text, "joined from 127.0.0.1:")) << joined.text;
    EXPECT_GT(joined.timeMs, 0);

    Send(dealer, {"nobody", "x"});
    ASSERT_TRUE(WaitUntil([&follower] { return FindEvent(follower, "notDelivered", "").has_value(); }));
    EXPECT_EQ(FindEvent(follower, "notDelivered", "").value().level, "warning");

    dealer.close();
    EXPECT_TRUE(WaitUntil([&follower] { return FindEvent(follower, "left", "ev").has_value(); }));
    const broker_status::Snapshot snapshot = follower.Latest();
    EXPECT_EQ(snapshot.malformed, 0u) << snapshot.lastError;
    EXPECT_EQ(snapshot.skipped, 0u);
}
