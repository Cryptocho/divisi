#pragma once

#include <cstddef>

namespace divisi::detail {

[[nodiscard]] double synth_modulation_destination_min(std::size_t destination) noexcept;
[[nodiscard]] double synth_modulation_destination_max(std::size_t destination) noexcept;

} // namespace divisi::detail
