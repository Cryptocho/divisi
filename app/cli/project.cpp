#include "project.hpp"

#include <cerrno>
#include <cstdio>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace divisi::cli {
namespace {

constexpr auto framesPerQuarter = static_cast<std::int64_t>(60.0 * kDemoSampleRate / kDemoTempoBpm);
constexpr auto demoStart = kDemoSelectionStartQuarter * framesPerQuarter;
constexpr auto demoLength = (kDemoSelectionEndQuarter - kDemoSelectionStartQuarter) * framesPerQuarter;
constexpr std::streamoff maxProjectBytes = 64 * 1024 * 1024;

// Keep the command parser independent of audio headers and the fixture implementation.
divisi::DemoVariant demo_variant(const Options& options) {
    switch (options.variant.value_or(cli::DemoVariant::filter)) {
    case cli::DemoVariant::dry: return divisi::DemoVariant::dry;
    case cli::DemoVariant::volume: return divisi::DemoVariant::volume;
    case cli::DemoVariant::filter: return divisi::DemoVariant::filter;
    }
    throw std::logic_error("invalid demo variant");
}

std::runtime_error path_error(const std::filesystem::path& path, std::string_view message) {
    return std::runtime_error(path.string() + ": " + std::string(message));
}

Project read_project(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw path_error(path, "could not open project for reading");
    const auto size = input.tellg();
    if (size <= 0 || size > maxProjectBytes) throw path_error(path, "project JSON must be non-empty and at most 64 MiB");
    std::string text(static_cast<std::size_t>(size), '\0');
    input.seekg(0);
    if (!input.read(text.data(), static_cast<std::streamsize>(text.size()))) {
        throw path_error(path, "could not read the complete project");
    }
    if (input.peek() != std::char_traits<char>::eof() || input.bad()) {
        throw path_error(path, "project changed while reading");
    }
    try {
        return decodeProject(text);
    } catch (const ModelError& error) {
        throw path_error(path, error.what());
    }
}

} // namespace

ProjectSource open_project_source(const Options& options) {
    if (!options.project) return {make_demo_project(demo_variant(options)), "."};
    const auto path = std::filesystem::path(*options.project);
    const auto parent = path.parent_path();
    return {read_project(path), parent.empty() ? std::filesystem::path(".") : parent};
}

FrameRange select_frames(const Options& options) {
    const auto start = options.startFrame.value_or(options.project ? 0 : demoStart);
    const auto count = options.frameCount.value_or(demoLength);
    if (start > std::numeric_limits<std::int64_t>::max() - count) {
        throw std::invalid_argument("start frame plus frame count exceeds the project frame range");
    }
    return {static_cast<std::uint64_t>(start), static_cast<std::uint64_t>(count)};
}

void save_demo_project(const Options& options) {
    const auto path = std::filesystem::path(options.output.value());
    auto text = encodeProject(make_demo_project(demo_variant(options)), 2);
    text += '\n';
    // Exclusive creation avoids replacing an existing edit, including through a symlink.
    std::FILE* file = std::fopen(path.c_str(), "wbx");
    if (file == nullptr) throw std::system_error(errno, std::generic_category(), "cannot create " + path.string());
    const auto written = std::fwrite(text.data(), 1, text.size(), file);
    const auto closeResult = std::fclose(file);
    if (written != text.size() || closeResult != 0) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        throw path_error(path, "could not write the complete project");
    }
}

} // namespace divisi::cli
