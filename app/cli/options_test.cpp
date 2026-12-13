#include "options.hpp"

#include <doctest/doctest.h>

#include <initializer_list>
#include <sstream>

namespace {

using namespace divisi::cli;

// All arguments in the tests are string literals, so returned views stay valid.
auto parse(std::initializer_list<std::string_view> args) {
    return parse_options({args.begin(), args.size()});
}

} // namespace

TEST_CASE("CLI advertises commands and demo variants without opening any audio backend") {
    const auto top = parse({});
    REQUIRE(top);
    CHECK(top->help);
    const auto render = parse({"render", "--help"});
    REQUIRE(render);
    CHECK(render->help);
    std::ostringstream out;
    print_help(out, render->command);
    CHECK(out.str().find("dry|volume|filter") != std::string::npos);
    CHECK(out.str().find("--out") != std::string::npos);
    CHECK_FALSE(parse({"export"}));
    CHECK_FALSE(parse({"devices", "--loop"}));
}

TEST_CASE("CLI selects mutually exclusive sources and preserves UTF-8 paths") {
    const auto fixture = parse({"fixture", "-o", "工程.json", "--variant", "dry"});
    REQUIRE(fixture);
    CHECK(fixture->output == "工程.json");
    CHECK(fixture->variant == DemoVariant::dry);
    const auto play = parse({"play", "--project", "工程.json", "--frames", "1000", "--device", "test.sink",
                             "--quantum", "256", "--loop"});
    REQUIRE(play);
    CHECK(play->project == "工程.json");
    CHECK(play->frameCount == 1000);
    CHECK(play->device == "test.sink");
    CHECK(play->quantum == 256);
    CHECK(play->loop);
    CHECK_FALSE(parse({"play", "--project", "editable.json"}));
    CHECK_FALSE(parse({"play", "--project", "editable.json", "--frames", "1", "--variant", "filter"}));
}

TEST_CASE("CLI rejects partial, duplicate, out-of-range and overflowing options") {
    CHECK_FALSE(parse({"fixture"}));
    CHECK_FALSE(parse({"render", "--out", "-"}));
    CHECK_FALSE(parse({"fixture", "--out", "--variant", "dry"}));
    CHECK_FALSE(parse({"fixture", "--out", "a.json", "-o", "b.json"}));
    CHECK_FALSE(parse({"render", "-o", "out.wav", "--variant", "silent"}));
    CHECK_FALSE(parse({"play", "--frames", "0"}));
    CHECK_FALSE(parse({"play", "--frames", "9223372036854775808"}));
    CHECK_FALSE(parse({"play", "--start-frame", "-1"}));
    CHECK_FALSE(parse({"play", "--start-frame", "9223372036854775807", "--frames", "1"}));
    CHECK_FALSE(parse({"play", "--quantum", "128.5"}));
    CHECK_FALSE(parse({"play", "--quantum", "8193"}));
    CHECK_FALSE(parse({"play", "--loop", "--loop"}));
    CHECK_FALSE(parse({"render", "-o", "out.wav", "--loop"}));
}

TEST_CASE("CLI resolves durable projects by a single branch or immutable revision") {
    const auto snapshot = parse({"snapshot", "--project", "测试/词曲.divisi/", "--branch", "candidate"});
    REQUIRE(snapshot);
    CHECK(snapshot->command == Command::snapshot);
    CHECK(snapshot->project == "测试/词曲.divisi/");
    CHECK(snapshot->branch == "candidate");
    CHECK_FALSE(snapshot->frameCount);
    const auto render = parse({"render", "--project", "song.divisi", "--revision", "abc",
                               "--frames", "2048", "--out", "片段.wav"});
    REQUIRE(render);
    CHECK(render->revision == "abc");
    CHECK_FALSE(parse({"snapshot"}));
    CHECK_FALSE(parse({"snapshot", "--project", "song.json", "--branch", "main"}));
    CHECK_FALSE(parse({"snapshot", "--project", "song.divisi", "--branch", "x", "--revision", "abc"}));
    CHECK_FALSE(parse({"snapshot", "--project", "song.divisi", "--frames", "1"}));
    CHECK_FALSE(parse({"play", "--variant", "dry", "--branch", "main"}));
    CHECK_FALSE(parse({"play", "--project", "song.divisi/"}));
    CHECK_FALSE(is_repository_path(".divisi"));
    CHECK_FALSE(is_repository_path("/"));
}

TEST_CASE("CLI Agent and MCP flags are left for the shared SDK parser") {
    const auto agent = parse({"agent", "--socket", "/tmp/path.sock", "request",
                              "inspect", "--params", R"({"中文":"工程"})"});
    REQUIRE(agent);
    CHECK(agent->command == Command::agent);
    const auto mcp = parse({"mcp", "--socket", "/tmp/path.sock"});
    REQUIRE(mcp);
    CHECK(mcp->command == Command::mcp);
}
