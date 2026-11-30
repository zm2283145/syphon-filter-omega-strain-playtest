#pragma once

#include <string>
#include <string_view>

namespace omega::online {

// PORT-ONLY: self-contained, nonce-scoped HTML for the player portal.
std::string player_portal_page(std::string_view nonce);

} // namespace omega::online
