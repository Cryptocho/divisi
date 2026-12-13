#pragma once

#include "options.hpp"

#include <divisi/demo.hpp>

#include <filesystem>

namespace divisi::cli {

struct ProjectSource {
    Project project;
    std::filesystem::path root; // base directory for relative media asset paths
};

struct FrameRange {
    std::uint64_t start;
    std::uint64_t count;
};

[[nodiscard]] std::filesystem::path repository_path(std::string_view path);
[[nodiscard]] ProjectSource open_project_source(const Options& options);
[[nodiscard]] FrameRange select_frames(const Options& options);
void save_demo_project(const Options& options);

} // namespace divisi::cli
