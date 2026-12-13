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

TEST_CASE("CLI packs exactly one committed project selection and restores only into .divisi") {
    const auto pack = parse({"pack", "--project", "工程.divisi/", "--revision", "abc", "--with-history",
                             "--out", "副本.divisipack"});
    REQUIRE(pack);
    CHECK(pack->command == Command::pack);
    CHECK(pack->project == "工程.divisi/");
    CHECK(pack->revision == "abc");
    CHECK(pack->withHistory);
    CHECK(pack->output == "副本.divisipack");
    CHECK_FALSE(pack->allowNonportable);
    CHECK(pack->excludedAssetHashes.empty());
    const auto unpack = parse({"unpack", "--pack", "副本.divisipack", "-o", "恢复.divisi"});
    REQUIRE(unpack);
    CHECK(unpack->command == Command::unpack);
    CHECK(unpack->packFile == "副本.divisipack");
    CHECK_FALSE(unpack->allowNonportable);
    CHECK_FALSE(parse({"pack", "--project", "工程.json", "--out", "副本.divisipack"}));
    CHECK_FALSE(parse({"pack", "--project", "工程.divisi", "--out", "副本.zip"}));
    CHECK_FALSE(parse({"pack", "--project", "工程.divisi", "--out", ".divisipack"}));
    CHECK_FALSE(parse({"pack", "--project", "工程.divisi", "--out", "副本.divisipack",
                       "--branch", "main", "--revision", "abc"}));
    CHECK_FALSE(parse({"unpack", "--pack", "副本.divisipack", "--out", "恢复.json"}));
    CHECK_FALSE(parse({"unpack", "--pack", "副本.divisipack", "--out", "恢复.divisi", "--branch", "main"}));
    CHECK_FALSE(parse({"unpack", "--out", "恢复.divisi"}));
}

TEST_CASE("CLI pack selects ordered branches only for explicit history") {
    const auto single = parse({"pack", "--project", "song.divisi", "--out", "single.divisipack",
                               "--branch", "candidate"});
    REQUIRE(single);
    CHECK(single->branch == "candidate");
    CHECK((single->packBranches == std::vector<std::string_view>{"candidate"}));
    CHECK_FALSE(single->withHistory);

    const auto ordered = parse({"pack", "--project", "song.divisi", "--out", "multi.divisipack",
                                "--with-history", "--branch", "candidate", "--branch", "main"});
    REQUIRE(ordered);
    CHECK(ordered->branch == "candidate");
    CHECK((ordered->packBranches == std::vector<std::string_view>{"candidate", "main"}));
    CHECK(ordered->withHistory);

    CHECK_FALSE(parse({"pack", "--project", "song.divisi", "--out", "multi.divisipack",
                       "--branch", "candidate", "--branch", "main"}));
    CHECK_FALSE(parse({"pack", "--project", "song.divisi", "--out", "multi.divisipack",
                       "--with-history", "--branch", "candidate", "--branch", "candidate"}));
    CHECK_FALSE(parse({"pack", "--project", "song.divisi", "--out", "multi.divisipack",
                       "--with-history", "--branch", ""}));
    CHECK_FALSE(parse({"pack", "--project", "song.divisi", "--out", "multi.divisipack",
                       "--with-history", "--branch", "not/a/branch"}));
    CHECK_FALSE(parse({"pack", "--project", "song.divisi", "--out", "multi.divisipack",
                       "--with-history", "--branch", "candidate", "--revision", "abc"}));
    CHECK_FALSE(parse({"pack", "--project", "song.divisi", "--out", "multi.divisipack",
                       "--revision", "abc", "--revision", "def"}));
    CHECK_FALSE(parse({"export", "--project", "song.divisi", "--out", "stems", "--frames", "1",
                       "--branch", "main", "--branch", "candidate"}));

    std::ostringstream help;
    print_help(help, Command::pack);
    CHECK(help.str().find("Repeat --branch with --with-history") != std::string::npos);
    CHECK(help.str().find("If main is selected, its head remains the package default") != std::string::npos);
    CHECK(help.str().find("selected branch is aliased as main") != std::string::npos);
}

TEST_CASE("CLI asset hash exclusions and incomplete restores require explicit nonportable consent") {
    constexpr std::string_view first = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    constexpr std::string_view second = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const auto packed = parse({"pack", "--project", "工程.divisi", "--out", "分发.divisipack",
                               "--revision", "reviewed", "--with-history", "--exclude-asset", first,
                               "--allow-nonportable", "--exclude-asset", second});
    REQUIRE(packed);
    CHECK(packed->allowNonportable);
    CHECK(packed->withHistory);
    CHECK(packed->revision == "reviewed");
    CHECK((packed->excludedAssetHashes == std::vector<std::string_view>{first, second}));

    const auto noConsent = parse({"pack", "--project", "工程.divisi", "--out", "分发.divisipack",
                                  "--exclude-asset", first});
    REQUIRE_FALSE(noConsent);
    CHECK(noConsent.error().find("--allow-nonportable") != std::string::npos);
    CHECK_FALSE(parse({"pack", "--project", "工程.divisi", "--out", "分发.divisipack",
                       "--allow-nonportable", "--exclude-asset", first, "--exclude-asset", first}));
    CHECK_FALSE(parse({"pack", "--project", "工程.divisi", "--out", "分发.divisipack",
                       "--allow-nonportable", "--exclude-asset", "/original/素材.wav"}));
    CHECK_FALSE(parse({"pack", "--project", "工程.divisi", "--out", "分发.divisipack",
                       "--allow-nonportable", "--exclude-asset", "a123"}));
    CHECK_FALSE(parse({"pack", "--project", "工程.divisi", "--out", "分发.divisipack",
                       "--allow-nonportable", "--exclude-asset"}));

    const auto unpack = parse({"unpack", "--pack", "分发.divisipack", "-o", "恢复.divisi", "--allow-nonportable"});
    REQUIRE(unpack);
    CHECK(unpack->allowNonportable);
    CHECK(unpack->excludedAssetHashes.empty());
    CHECK_FALSE(parse({"unpack", "--pack", "分发.divisipack", "-o", "恢复.divisi", "--allow-nonportable",
                       "--exclude-asset", first}));
    CHECK_FALSE(parse({"unpack", "--pack", "分发.divisipack", "-o", "恢复.divisi", "--allow-nonportable",
                       "--allow-nonportable"}));
    CHECK_FALSE(parse({"snapshot", "--project", "工程.divisi", "--allow-nonportable"}));

    std::ostringstream help;
    print_help(help, Command::pack);
    CHECK(help.str().find("--exclude-asset") != std::string::npos);
    CHECK(help.str().find("--allow-nonportable") != std::string::npos);
    std::ostringstream restoreHelp;
    print_help(restoreHelp, Command::unpack);
    CHECK(restoreHelp.str().find("--allow-nonportable") != std::string::npos);
}

TEST_CASE("CLI production export selects an exact frame interval, artifacts and a bounded tail") {
    const auto opts = parse({"export", "--project", "歌曲.divisi", "--out", "分轨", "--branch", "candidate",
                             "--start-frame", "1536000", "--frames", "768000", "--stems", "both",
                             "--track", "lead", "--track", "sub", "--buses", "--returns", "--midi", "--no-mix",
                             "--tail-frames", "1024", "--tail-threshold-dbfs", "-80.25",
                             "--tail-max-frames", "96000", "--tail-quiet-frames", "48000"});
    REQUIRE(opts);
    CHECK(opts->command == Command::exportGroup);
    CHECK(opts->startFrame == 1536000);
    CHECK(opts->frameCount == 768000);
    CHECK(opts->delivery.stems == StemSelection::both);
    CHECK(opts->delivery.buses);
    CHECK(opts->delivery.returns);
    CHECK(opts->delivery.midi);
    CHECK(opts->delivery.noMix);
    REQUIRE(opts->delivery.tracks.size() == 2);
    CHECK(opts->delivery.tracks.front() == "lead");
    CHECK(opts->delivery.tracks.back() == "sub");
    CHECK(opts->delivery.tailFrames == 1024);
    CHECK(opts->delivery.tailThresholdDb == -80.25);
    CHECK(opts->delivery.tailMaxFrames == 96000);
    CHECK(opts->delivery.tailQuietFrames == 48000);
}

TEST_CASE("CLI production export rejects ambiguous artifacts and invalid numeric bounds") {
    CHECK_FALSE(parse({"export", "--project", "p.json", "--out", "o", "--frames", "1"}));
    CHECK_FALSE(parse({"export", "--project", "p.divisi", "--out", "o"}));
    CHECK_FALSE(parse({"export", "--project", "p.divisi", "--out", "o", "--frames", "1", "--no-mix"}));
    CHECK_FALSE(parse({"export", "--project", "p.divisi", "--out", "o", "--frames", "1", "--track", "x"}));
    CHECK_FALSE(parse({"export", "--project", "p.divisi", "--out", "o", "--frames", "1", "--midi",
                       "--track", "x", "--track", "x"}));
    CHECK_FALSE(parse({"export", "--project", "p.divisi", "--out", "o", "--frames", "1",
                       "--tail-threshold-dbfs", "NaN", "--tail-max-frames", "100"}));
    CHECK_FALSE(parse({"export", "--project", "p.divisi", "--out", "o", "--frames", "1",
                       "--tail-threshold-dbfs", "-80"}));
    CHECK_FALSE(parse({"export", "--project", "p.divisi", "--out", "o", "--frames", "1",
                       "--tail-max-frames", "10"}));
    CHECK_FALSE(parse({"export", "--project", "p.divisi", "--out", "o", "--frames", "1",
                       "--tail-threshold-dbfs", "-80", "--tail-max-frames", "10", "--tail-quiet-frames", "11"}));
    CHECK_FALSE(parse({"export", "--project", "p.divisi", "--out", "o", "--frames", "9223372036854775807",
                       "--tail-frames", "1"}));
}
