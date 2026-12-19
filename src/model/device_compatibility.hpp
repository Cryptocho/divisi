#pragma once

#include <string_view>

namespace divisi::detail {

[[nodiscard]] constexpr bool supports_direct_device_sidechain(std::string_view kind) noexcept {
    return kind != "modular" && kind != "mastering";
}

} // namespace divisi::detail
