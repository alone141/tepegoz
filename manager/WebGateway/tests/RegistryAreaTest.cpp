#include <gtest/gtest.h>

#include "WebGateway.hpp"
#include "ConfigSection.hpp"
#include "GatewayTestSupport.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <httplib.h>
#include <initializer_list>
#include <iterator>
#include <map>
#include <mutex>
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

using gateway_test::Holds;
using gateway_test::SettingsFor;
using gateway_test::WithUser;
using gateway_test::bad_request;
using gateway_test::decoded_user;
using gateway_test::gateway_timeout;
using gateway_test::loopback;
using gateway_test::no_manager;
using gateway_test::ok;
using gateway_test::service_unavailable;

using Answers = std::map<std::string, std::vector<std::string>>;

constexpr int bad_gateway = 502;
constexpr std::chrono::milliseconds registry_poll{50};
constexpr std::chrono::milliseconds short_registry_timeout{300};
constexpr const char* json_type = "application/json";

constexpr const char* version_json =
    R"({"version":1,"operation":"version","message":"service registry, protocol version 1",)"
    R"("folder":"/etc/tepegoz/services.d","remoteRegistration":false})";
constexpr const char* list_json =
    R"({"version":1,"operation":"list","message":"2 services","folder":"/etc/tepegoz/services.d","services":[)"
    R"({"name":"main","origin":"main","file":"/etc/tepegoz/tepegoz.yaml","enabled":true,"loaded":true,)"
    R"("state":"Running","pid":100,"workMode":"Auto","restartToApply":false},)"
    R"({"name":"camera","origin":"registered","file":"/etc/tepegoz/services.d/camera.yaml","enabled":true,)"
    R"("loaded":true,"state":"Stopped","pid":-1,"workMode":"Manual","restartToApply":true}]})";
constexpr const char* show_json =
    R"({"version":1,"operation":"show","name":"camera","message":"'camera' is registered","origin":"registered",)"
    R"("file":"/etc/tepegoz/services.d/camera.yaml","enabled":true,"definition":{"ProcessName":"camera",)"
    R"("ExecutablePath":"/opt/cam/bin/server","Args":["--port","8080"],"BackoffMultiplier":2.0},)"
    R"("yaml":"ProcessName: camera\nExecutablePath: /opt/cam/bin/server\n","loaded":true,"state":"Stopped",)"
    R"("pid":-1,"workMode":"Manual","restartToApply":false})";
constexpr const char* add_json =
    R"({"version":1,"operation":"add","name":"camera","outcome":"starting",)"
    R"("message":"'camera' is registered and starts","file":"/etc/tepegoz/services.d/camera.yaml",)"
    R"("yaml":"ProcessName: camera\n","reload":{"added":1,"removed":0,"changed":0,"kept":1,"skipped":0,)"
    R"("unchanged":1}})";
constexpr const char* changed_json =
    R"({"version":1,"operation":"replace","name":"camera","outcome":"waiting",)"
    R"("message":"'camera' takes its new definition at its next start",)"
    R"("file":"/etc/tepegoz/services.d/camera.yaml","yaml":"ProcessName: camera\n"})";
constexpr const char* removed_json =
    R"({"version":1,"operation":"remove","name":"camera","outcome":"removed","message":"'camera' is removed",)"
    R"("file":"/etc/tepegoz/services.d/camera.yaml"})";
constexpr const char* refused_json =
    R"({"version":1,"operation":"add","name":"camera",)"
    R"("message":"the change would bring 1 problem; nothing was written",)"
    R"("problems":["service 'camera': ExecutablePath /opt/cam/bin/server does not exist"]})";
constexpr const char* error_json = R"({"version":1,"message":"start must be true or false"})";
constexpr const char* camera_definition = R"({"definition":{"ExecutablePath":"/opt/cam/bin/server"}})";

// How the manager answers each operation; a test changes the ones it is about.
Answers ManagerAnswers()
{
    return Answers{
        {"version", {"ok", version_json}},  {"list", {"ok", list_json}},       {"show", {"ok", show_json}},
        {"add", {"ok", add_json}},          {"replace", {"ok", changed_json}}, {"update", {"ok", changed_json}},
        {"remove", {"ok", removed_json}},
    };
}

// A stand-in service registry: a ROUTER on a free port of 127.0.0.1 that answers each operation with the frames it
// is given for it, or not at all when they are empty, and keeps every request.
class StandInRegistry
{
public:
    explicit StandInRegistry(Answers answers)
        : answers{std::move(answers)}
        , router{context, zmq::socket_type::router}
    {
        router.set(zmq::sockopt::linger, 0);
        router.bind("tcp://127.0.0.1:*");
        endpoint = router.get(zmq::sockopt::last_endpoint);
        thread = std::thread{[this] { Run(); }};
    }

    ~StandInRegistry()
    {
        running = false;
        thread.join();
    }

    StandInRegistry(const StandInRegistry&) = delete;
    StandInRegistry& operator=(const StandInRegistry&) = delete;

    std::vector<std::vector<std::string>> Received() const
    {
        const std::lock_guard<std::mutex> lock{mutex};
        return received;
    }

    std::string endpoint;

private:
    void Run()
    {
        while (running)
        {
            zmq::pollitem_t items[] = {{router.handle(), 0, ZMQ_POLLIN, 0}};
            zmq::poll(items, 1, registry_poll);
            if ((items[0].revents & ZMQ_POLLIN) == 0)
            {
                continue;
            }

            std::vector<zmq::message_t> frames{};
            if (!zmq::recv_multipart(router, std::back_inserter(frames), zmq::recv_flags::dontwait).has_value() ||
                frames.size() < 2)
            {
                continue;
            }

            std::vector<std::string> request{};
            for (std::size_t i = 1; i < frames.size(); ++i)
            {
                request.push_back(frames[i].to_string());
            }

            {
                const std::lock_guard<std::mutex> lock{mutex};
                received.push_back(request);
            }

            const Answers::const_iterator found = answers.find(request.front());
            const std::vector<std::string> answer =
                found != answers.end() ? found->second
                                       : std::vector<std::string>{"error", R"({"version":1,"message":"unknown"})"};
            if (answer.empty())
            {
                continue;
            }

            (void)router.send(frames[0], zmq::send_flags::sndmore);
            for (std::size_t i = 0; i < answer.size(); ++i)
            {
                const zmq::send_flags flags = i + 1 < answer.size() ? zmq::send_flags::sndmore : zmq::send_flags::none;
                (void)router.send(zmq::buffer(answer[i]), flags);
            }
        }
    }

    Answers answers;
    zmq::context_t context{1};
    zmq::socket_t router;
    mutable std::mutex mutex;
    std::vector<std::vector<std::string>> received;
    std::atomic<bool> running{true};
    std::thread thread;
};

web_gateway::Settings RegistrySettings(const std::string& registry,
                                       std::chrono::milliseconds timeout = web_gateway::default_registry_timeout)
{
    web_gateway::Settings settings = SettingsFor(no_manager);
    settings.registry = registry;
    settings.registryTimeout = timeout;
    return settings;
}

// A started gateway that finds the stand-in registry, and a client of it. No manager sends it reports.
class RegistryFixture
{
public:
    explicit RegistryFixture(Answers answers = ManagerAnswers(),
                             std::chrono::milliseconds timeout = web_gateway::default_registry_timeout)
        : registry{std::move(answers)}
        , gateway{RegistrySettings(registry.endpoint, timeout)}
        , started{gateway.Start() == web_gateway::StartCode::Ok}
        , client{loopback, gateway.Port()}
    {
    }

    // The recorded actions as JSON; without an answer, the client's error, so that a failure tells it.
    std::string Actions()
    {
        const httplib::Result result = client.Get("/api/actions");
        return result ? result->body : "no answer to /api/actions: " + httplib::to_string(result.error());
    }

    StandInRegistry registry;
    web_gateway::WebGateway gateway;
    bool started = false;
    httplib::Client client;
};

const config_section::ConfigValue* At(const config_section::ConfigValue& value,
                                      std::initializer_list<std::string_view> path)
{
    const config_section::ConfigValue* current = &value;
    for (const std::string_view key : path)
    {
        current = config_section::FindValue(*current, key);
        if (current == nullptr)
        {
            return nullptr;
        }
    }
    return current;
}

config_section::ConfigValue Parsed(const std::string& json)
{
    config_section::ConfigValue value{};
    std::string error{};
    EXPECT_EQ(config_section::ParseConfigText(json, value, error), config_section::LoadCode::Ok) << error << "\n" << json;
    return value;
}

std::string TextAt(const config_section::ConfigValue& value, std::initializer_list<std::string_view> path)
{
    const config_section::ConfigValue* found = At(value, path);
    return found != nullptr ? found->text : std::string{"<none>"};
}

} // namespace

TEST(RegistryAreaTest, RemoteRegistrationOfReadsTheVersionAnswer)
{
    const std::optional<bool> on = web_gateway::RemoteRegistrationOf(R"({"folder":"/x","remoteRegistration":true})");
    ASSERT_TRUE(on.has_value());
    EXPECT_TRUE(on.value());
    const std::optional<bool> off = web_gateway::RemoteRegistrationOf(R"({"folder":"/x","remoteRegistration":false})");
    ASSERT_TRUE(off.has_value());
    EXPECT_FALSE(off.value());
}

TEST(RegistryAreaTest, RemoteRegistrationOfAnOlderManagerIsNotThere)
{
    EXPECT_FALSE(web_gateway::RemoteRegistrationOf(R"({"version":1,"folder":"/x"})").has_value());
    EXPECT_FALSE(web_gateway::RemoteRegistrationOf(R"({"remoteRegistration":"true"})").has_value());
    EXPECT_FALSE(web_gateway::RemoteRegistrationOf("{not json").has_value());
    EXPECT_FALSE(web_gateway::RemoteRegistrationOf("").has_value());
}

TEST(RegistryAreaTest, ChangeFromThisMachineIsAllowedWhateverTheSetting)
{
    for (const std::string_view address : {"127.0.0.1", "127.0.1.1", "::1", "::ffff:127.0.0.1"})
    {
        EXPECT_TRUE(web_gateway::RegistryChangeAllowed(address, false)) << address;
        EXPECT_TRUE(web_gateway::RegistryChangeAllowed(address, true)) << address;
    }
}

TEST(RegistryAreaTest, ChangeFromAnotherMachineNeedsRemoteRegistration)
{
    for (const std::string_view address : {"10.0.0.7", "192.168.1.20", "::ffff:10.0.0.7", "fe80::1", "2001:db8::1", ""})
    {
        EXPECT_FALSE(web_gateway::RegistryChangeAllowed(address, false)) << address;
        EXPECT_TRUE(web_gateway::RegistryChangeAllowed(address, true)) << address;
    }
}

TEST(RegistryAreaTest, ListCarriesTheRegistrysAnswer)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result = fixture.client.Get("/api/registry");
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, ok) << result->body;
    EXPECT_EQ(result->get_header_value("Content-Type"), json_type);

    const config_section::ConfigValue page = Parsed(result->body);
    EXPECT_EQ(TextAt(page, {"status"}), "ok");
    EXPECT_EQ(TextAt(page, {"message"}), "2 services");
    EXPECT_EQ(TextAt(page, {"reply", "folder"}), "/etc/tepegoz/services.d");
    const config_section::ConfigValue* services = At(page, {"reply", "services"});
    ASSERT_NE(services, nullptr);
    ASSERT_EQ(services->children.size(), 2U);
    EXPECT_EQ(TextAt(services->children[1], {"name"}), "camera");
    EXPECT_EQ(TextAt(services->children[1], {"restartToApply"}), "true");
    // Asked from this machine: changes are allowed, and the manager's setting is not asked for.
    EXPECT_EQ(TextAt(page, {"changes", "allowed"}), "true");
    EXPECT_EQ(fixture.registry.Received(), (std::vector<std::vector<std::string>>{{"list"}}));
}

TEST(RegistryAreaTest, ShowAsksForTheServiceThePathNames)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result = fixture.client.Get("/api/registry/camera");
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, ok) << result->body;
    // A float stays one, so the page can keep it as it was written.
    EXPECT_TRUE(Holds(result->body, "\"BackoffMultiplier\":2.0")) << result->body;

    const config_section::ConfigValue page = Parsed(result->body);
    EXPECT_EQ(TextAt(page, {"reply", "definition", "ExecutablePath"}), "/opt/cam/bin/server");
    EXPECT_EQ(TextAt(page, {"reply", "yaml"}), "ProcessName: camera\nExecutablePath: /opt/cam/bin/server\n");

    const std::vector<std::vector<std::string>> received = fixture.registry.Received();
    ASSERT_EQ(received.size(), 1U);
    ASSERT_EQ(received[0].size(), 2U);
    EXPECT_EQ(received[0][0], "show");
    EXPECT_EQ(TextAt(Parsed(received[0][1]), {"name"}), "camera");
}

TEST(RegistryAreaTest, AddSendsTheBodyAndIsRecordedWithTheName)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result = fixture.client.Post(
        "/api/registry", WithUser(),
        R"({"name":"camera","definition":{"ExecutablePath":"/opt/cam/bin/server","Args":["--port","8080"],)"
        R"("Display":"1"},"start":false})",
        json_type);
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, ok) << result->body;
    const config_section::ConfigValue page = Parsed(result->body);
    EXPECT_EQ(TextAt(page, {"status"}), "ok");
    EXPECT_EQ(TextAt(page, {"message"}), "'camera' is registered and starts");
    EXPECT_EQ(TextAt(page, {"reply", "outcome"}), "starting");

    const std::vector<std::vector<std::string>> received = fixture.registry.Received();
    ASSERT_EQ(received.size(), 1U);
    ASSERT_EQ(received[0].size(), 2U);
    EXPECT_EQ(received[0][0], "add");
    const config_section::ConfigValue parameters = Parsed(received[0][1]);
    EXPECT_EQ(TextAt(parameters, {"name"}), "camera");
    EXPECT_EQ(TextAt(parameters, {"definition", "ExecutablePath"}), "/opt/cam/bin/server");
    const config_section::ConfigValue* args = At(parameters, {"definition", "Args"});
    ASSERT_NE(args, nullptr);
    ASSERT_EQ(args->children.size(), 2U);
    EXPECT_EQ(args->children[1].text, "8080");
    EXPECT_EQ(args->children[1].kind, config_section::ValueKind::String);
    const config_section::ConfigValue* display = At(parameters, {"definition", "Display"});
    ASSERT_NE(display, nullptr);
    EXPECT_EQ(display->kind, config_section::ValueKind::String);
    const config_section::ConfigValue* start = At(parameters, {"start"});
    ASSERT_NE(start, nullptr);
    EXPECT_EQ(start->kind, config_section::ValueKind::Boolean);
    EXPECT_EQ(start->text, "false");
    EXPECT_EQ(At(parameters, {"dryRun"}), nullptr);

    const std::string actions = fixture.Actions();
    EXPECT_TRUE(Holds(actions, std::string{"\"user\":\""} + decoded_user + "\"")) << actions;
    EXPECT_TRUE(Holds(actions, "\"address\":\"127.0.0.1\"")) << actions;
    EXPECT_TRUE(Holds(actions, "\"what\":\"add camera\"")) << actions;
    EXPECT_TRUE(Holds(actions, "\"outcome\":\"done: 'camera' is registered and starts\"")) << actions;
}

TEST(RegistryAreaTest, ChangeFromThisMachineIsMadeWithoutRemoteRegistration)
{
    // The manager has RemoteRegistration: false, and the request comes from 127.0.0.1.
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result = fixture.client.Delete("/api/registry/camera", WithUser());
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, ok) << result->body;
    const std::vector<std::vector<std::string>> received = fixture.registry.Received();
    ASSERT_EQ(received.size(), 1U);
    EXPECT_EQ(received[0][0], "remove");
}

TEST(RegistryAreaTest, ReplaceTakesTheNameFromThePath)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result = fixture.client.Put(
        "/api/registry/camera", WithUser(),
        R"({"definition":{"ExecutablePath":"/opt/cam/bin/server2"},"restart":true})", json_type);
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, ok) << result->body;

    const std::vector<std::vector<std::string>> received = fixture.registry.Received();
    ASSERT_EQ(received.size(), 1U);
    ASSERT_EQ(received[0].size(), 2U);
    EXPECT_EQ(received[0][0], "replace");
    const config_section::ConfigValue parameters = Parsed(received[0][1]);
    EXPECT_EQ(TextAt(parameters, {"name"}), "camera");
    EXPECT_EQ(TextAt(parameters, {"definition", "ExecutablePath"}), "/opt/cam/bin/server2");
    EXPECT_EQ(TextAt(parameters, {"restart"}), "true");
    const std::string actions = fixture.Actions();
    EXPECT_TRUE(Holds(actions, "\"what\":\"replace camera\"")) << actions;
}

TEST(RegistryAreaTest, UpdateSendsSetAndUnset)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result = fixture.client.Patch(
        "/api/registry/camera", WithUser(), R"({"set":{"MaxRestarts":3,"BackoffMultiplier":1.5},"unset":["Cwd"]})",
        json_type);
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, ok) << result->body;

    const std::vector<std::vector<std::string>> received = fixture.registry.Received();
    ASSERT_EQ(received.size(), 1U);
    ASSERT_EQ(received[0].size(), 2U);
    EXPECT_EQ(received[0][0], "update");
    const config_section::ConfigValue parameters = Parsed(received[0][1]);
    EXPECT_EQ(TextAt(parameters, {"name"}), "camera");
    const config_section::ConfigValue* restarts = At(parameters, {"set", "MaxRestarts"});
    ASSERT_NE(restarts, nullptr);
    EXPECT_EQ(restarts->kind, config_section::ValueKind::Integer);
    const config_section::ConfigValue* backoff = At(parameters, {"set", "BackoffMultiplier"});
    ASSERT_NE(backoff, nullptr);
    EXPECT_EQ(backoff->kind, config_section::ValueKind::Float);
    const config_section::ConfigValue* unset = At(parameters, {"unset"});
    ASSERT_NE(unset, nullptr);
    ASSERT_EQ(unset->children.size(), 1U);
    EXPECT_EQ(unset->children[0].text, "Cwd");
    const std::string actions = fixture.Actions();
    EXPECT_TRUE(Holds(actions, "\"what\":\"update camera\"")) << actions;
}

TEST(RegistryAreaTest, RemoveWithForceSaysSoInTheRecord)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result = fixture.client.Delete("/api/registry/camera?force=true", WithUser());
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, ok) << result->body;

    const std::vector<std::vector<std::string>> received = fixture.registry.Received();
    ASSERT_EQ(received.size(), 1U);
    ASSERT_EQ(received[0].size(), 2U);
    EXPECT_EQ(received[0][0], "remove");
    const config_section::ConfigValue parameters = Parsed(received[0][1]);
    EXPECT_EQ(TextAt(parameters, {"name"}), "camera");
    EXPECT_EQ(TextAt(parameters, {"force"}), "true");
    const std::string actions = fixture.Actions();
    EXPECT_TRUE(Holds(actions, "\"what\":\"remove camera with force\"")) << actions;
    EXPECT_TRUE(Holds(actions, "\"outcome\":\"done: 'camera' is removed\"")) << actions;
}

TEST(RegistryAreaTest, DryRunIsSentButNotRecorded)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result =
        fixture.client.Post("/api/registry?dryRun=true", WithUser(), R"({"name":"camera","definition":{}})", json_type);
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, ok) << result->body;

    const std::vector<std::vector<std::string>> received = fixture.registry.Received();
    ASSERT_EQ(received.size(), 1U);
    ASSERT_EQ(received[0].size(), 2U);
    EXPECT_EQ(TextAt(Parsed(received[0][1]), {"dryRun"}), "true");
    EXPECT_EQ(fixture.Actions(), "{\"actions\":[]}");
}

TEST(RegistryAreaTest, RefusalCarriesTheMessageAndProblemsAndIsRecorded)
{
    Answers answers = ManagerAnswers();
    answers["add"] = {"refused", refused_json};
    RegistryFixture fixture{answers};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result =
        fixture.client.Post("/api/registry", WithUser(), std::string{R"({"name":"camera",)"} + (camera_definition + 1),
                            json_type);
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, ok) << result->body;
    const config_section::ConfigValue page = Parsed(result->body);
    EXPECT_EQ(TextAt(page, {"status"}), "refused");
    EXPECT_EQ(TextAt(page, {"message"}), "the change would bring 1 problem; nothing was written");
    const config_section::ConfigValue* problems = At(page, {"problems"});
    ASSERT_NE(problems, nullptr);
    ASSERT_EQ(problems->children.size(), 1U);
    EXPECT_EQ(problems->children[0].text, "service 'camera': ExecutablePath /opt/cam/bin/server does not exist");

    const std::string actions = fixture.Actions();
    EXPECT_TRUE(Holds(actions, "\"outcome\":\"refused by the manager: the change would bring 1 problem; nothing was "
                               "written\""))
        << actions;
}

TEST(RegistryAreaTest, RequestTheRegistryDoesNotUnderstandIsABadRequest)
{
    Answers answers = ManagerAnswers();
    answers["add"] = {"error", error_json};
    RegistryFixture fixture{answers};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result =
        fixture.client.Post("/api/registry", WithUser(), R"({"name":"camera","start":"yes"})", json_type);
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, bad_request) << result->body;
    const config_section::ConfigValue page = Parsed(result->body);
    EXPECT_EQ(TextAt(page, {"status"}), "error");
    EXPECT_EQ(TextAt(page, {"message"}), "start must be true or false");
    const std::string actions = fixture.Actions();
    EXPECT_TRUE(Holds(actions, "\"outcome\":\"not understood by the manager: start must be true or false\""))
        << actions;
}

TEST(RegistryAreaTest, ChangeWithoutANameIsRefusedBeforeTheRegistry)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result = fixture.client.Delete("/api/registry/camera", httplib::Headers{});
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, bad_request);
    EXPECT_TRUE(fixture.registry.Received().empty());
}

TEST(RegistryAreaTest, BodyThatIsNotAnObjectIsRefusedAndRecorded)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result = fixture.client.Post("/api/registry", WithUser(), "[1, 2]", json_type);
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, bad_request) << result->body;
    EXPECT_EQ(TextAt(Parsed(result->body), {"status"}), "badRequest");
    EXPECT_TRUE(fixture.registry.Received().empty());
    const std::string actions = fixture.Actions();
    EXPECT_TRUE(Holds(actions, "\"what\":\"add\"")) << actions;
    EXPECT_TRUE(Holds(actions, "\"outcome\":\"not sent: the request's body must be a JSON object")) << actions;
}

TEST(RegistryAreaTest, BodyWithWhatThePathOrQueryGivesIsRefused)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result named = fixture.client.Put(
        "/api/registry/camera", WithUser(), std::string{R"({"name":"other",)"} + (camera_definition + 1), json_type);
    ASSERT_TRUE(named) << httplib::to_string(named.error());
    EXPECT_EQ(named->status, bad_request) << named->body;
    EXPECT_TRUE(Holds(named->body, "the path names the service")) << named->body;

    const httplib::Result dryRun = fixture.client.Post(
        "/api/registry", WithUser(), R"({"name":"camera","definition":{},"dryRun":true})", json_type);
    ASSERT_TRUE(dryRun) << httplib::to_string(dryRun.error());
    EXPECT_EQ(dryRun->status, bad_request) << dryRun->body;
    EXPECT_TRUE(Holds(dryRun->body, "?dryRun=true")) << dryRun->body;
    EXPECT_TRUE(fixture.registry.Received().empty());
}

TEST(RegistryAreaTest, RegistryThatCannotBeReachedSaysSo)
{
    web_gateway::WebGateway gateway{RegistrySettings(no_manager)};
    ASSERT_EQ(gateway.Start(), web_gateway::StartCode::Ok);
    httplib::Client client{loopback, gateway.Port()};
    const httplib::Result result = client.Get("/api/registry");
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, service_unavailable) << result->body;
    const config_section::ConfigValue page = Parsed(result->body);
    EXPECT_EQ(TextAt(page, {"status"}), "notReachable");
    EXPECT_TRUE(Holds(TextAt(page, {"message"}), "cannot be reached")) << result->body;
    const config_section::ConfigValue* reply = At(page, {"reply"});
    ASSERT_NE(reply, nullptr);
    EXPECT_EQ(reply->kind, config_section::ValueKind::Null);
    EXPECT_EQ(At(page, {"changes"}), nullptr);
}

TEST(RegistryAreaTest, ChangeWithoutAnAnswerSaysSoAndIsRecorded)
{
    Answers answers = ManagerAnswers();
    answers["add"] = {};
    RegistryFixture fixture{answers, short_registry_timeout};
    ASSERT_TRUE(fixture.started);
    const httplib::Result result =
        fixture.client.Post("/api/registry", WithUser(), std::string{R"({"name":"camera",)"} + (camera_definition + 1),
                            json_type);
    ASSERT_TRUE(result) << httplib::to_string(result.error());
    EXPECT_EQ(result->status, gateway_timeout) << result->body;
    EXPECT_EQ(TextAt(Parsed(result->body), {"status"}), "noAnswer");
    EXPECT_EQ(fixture.registry.Received().size(), 1U);
    const std::string actions = fixture.Actions();
    EXPECT_TRUE(Holds(actions, "\"outcome\":\"no answer from the manager's service registry in time")) << actions;
}

TEST(RegistryAreaTest, AnswerThatIsNotTheRegistrysIsABadAnswer)
{
    Answers answers = ManagerAnswers();
    answers["list"] = {"ok", "not an object"};
    answers["show"] = {"perhaps", "{}"};
    RegistryFixture fixture{answers};
    ASSERT_TRUE(fixture.started);
    for (const std::string& path : {"/api/registry", "/api/registry/camera"})
    {
        const httplib::Result result = fixture.client.Get(path);
        ASSERT_TRUE(result) << path << ": " << httplib::to_string(result.error());
        EXPECT_EQ(result->status, bad_gateway) << path << ": " << result->body;
        EXPECT_EQ(TextAt(Parsed(result->body), {"status"}), "badAnswer") << path;
    }
}

TEST(RegistryAreaTest, PageHasTheRegistryView)
{
    RegistryFixture fixture{};
    ASSERT_TRUE(fixture.started);
    const httplib::Result page = fixture.client.Get("/");
    ASSERT_TRUE(page) << httplib::to_string(page.error());
    EXPECT_TRUE(Holds(page->body, "<script src=\"registry.js\"></script>"));
    EXPECT_TRUE(Holds(page->body, "<link rel=\"stylesheet\" href=\"registry.css\">"));

    const httplib::Result script = fixture.client.Get("/registry.js");
    ASSERT_TRUE(script) << httplib::to_string(script.error());
    EXPECT_EQ(script->status, ok);
    EXPECT_EQ(script->get_header_value("Content-Type"), "text/javascript; charset=utf-8");
    EXPECT_TRUE(Holds(script->body, "window.Goz.addView({id: 'registry'"));

    const httplib::Result style = fixture.client.Get("/registry.css");
    ASSERT_TRUE(style) << httplib::to_string(style.error());
    EXPECT_EQ(style->status, ok);
    EXPECT_EQ(style->get_header_value("Content-Type"), "text/css; charset=utf-8");
}
