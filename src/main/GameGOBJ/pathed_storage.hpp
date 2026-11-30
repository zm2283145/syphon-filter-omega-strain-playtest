#pragma once
#include <cstdint>
#include <functional>
#include <optional>

namespace omega {
// The three shared words at cPathedGOBJ +d0. Local body fields (+cc, +dc,
// +e0, etc.) are deliberately not part of this attachment. A missing storage
// is distinct from a present local allocation with no network handle.
struct PathedStorage {
    std::function<std::uint32_t(std::uint32_t offset)> read_word;
    std::function<void(std::uint32_t offset,std::uint32_t value)> write_word;
    std::optional<std::uint32_t> network_handle;
};
}
