#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

namespace divisi::runtime {

struct Locations {
    std::filesystem::path python;
    std::filesystem::path sdkRoot;
};

[[nodiscard]] inline std::optional<std::filesystem::path> executablePath() {
    std::error_code error;
    const auto path = std::filesystem::read_symlink("/proc/self/exe", error);
    if (error || path.empty()) return std::nullopt;
    if (path.string().ends_with(" (deleted)") || path.parent_path().empty())
        return std::nullopt;
    return path;
}

[[nodiscard]] inline std::optional<Locations> locate() noexcept {
    try {
        const auto executable = executablePath();
        if (!executable) return std::nullopt;
        const auto directory = executable->parent_path();
        const auto hasSdk = [](const std::filesystem::path& root) {
            std::error_code error;
            const auto status = std::filesystem::symlink_status(
                root / "divisi" / "__init__.py", error);
            return !error && std::filesystem::is_regular_file(status);
        };
        const auto hasPython = [](const std::filesystem::path& python) {
            std::error_code error;
            const auto config = std::filesystem::symlink_status(
                python.parent_path().parent_path() / "pyvenv.cfg", error);
            return std::filesystem::is_regular_file(python) &&
                   !error && std::filesystem::is_regular_file(config);
        };

        const auto python = directory / "../libexec/divisi/python/bin/python";
        const auto sdk = directory / "../share/divisi/python";
        if (hasPython(python) && hasSdk(sdk))
            return Locations{python.lexically_normal(), sdk.lexically_normal()};

#if defined(DIVISI_BUILD_RUNTIME_PARENT)
        const auto buildRoot = directory.parent_path();
#else
        const auto& buildRoot = directory;
#endif
        const auto buildPython = buildRoot / "python-runtime/bin/python";
        const auto buildSdk = buildRoot / "python";
        if (hasPython(buildPython) && hasSdk(buildSdk))
            return Locations{buildPython, buildSdk};
    } catch (...) {
    }
    return std::nullopt;
}

} // namespace divisi::runtime
