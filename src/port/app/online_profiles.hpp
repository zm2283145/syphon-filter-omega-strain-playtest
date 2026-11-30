#pragma once
// PORT-ONLY: named omega_server destinations stored in port_settings.txt.
#include "port_settings.hpp"

#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace omega {

struct OnlineProfile { std::string name, server; };
inline constexpr std::size_t online_profile_max = 8;

inline std::optional<std::string> online_profile_value(const PortSettings& settings, const std::string& key) {
    std::optional<std::string> out;
    for (const auto& kv : settings.other) if (kv.first == key) out = kv.second;
    return out;
}
inline void online_profile_set(PortSettings& settings, const std::string& key, const std::string& value) {
    for (auto it = settings.other.begin(); it != settings.other.end();) {
        if (it->first == key) it = settings.other.erase(it);
        else ++it;
    }
    settings.other.emplace_back(key, value);
}

inline std::vector<OnlineProfile> online_profiles(const PortSettings& settings) {
    std::vector<OnlineProfile> out;
    for (std::size_t i = 0; i < online_profile_max; ++i) {
        const auto prefix = "online_profile." + std::to_string(i) + ".";
        const auto name = online_profile_value(settings, prefix + "name");
        const auto server = online_profile_value(settings, prefix + "server");
        if (name && server) out.push_back({*name, *server});
    }
    if (out.empty()) {
        const auto legacy = online_profile_value(settings, "online_server");
        out.push_back(legacy ? OnlineProfile{"SERVER", *legacy} :
                               OnlineProfile{"STENA SFOS", "40.117.248.140:10080"});
    }
    return out;
}

inline std::size_t selected_online_profile(const PortSettings& settings, std::size_t count) {
    const auto text = online_profile_value(settings, "online_profile_selected");
    if (!text) return 0;
    if (text->size() != 1 || (*text)[0] < '0' || (*text)[0] > '7') return 0;
    const auto i = static_cast<std::size_t>((*text)[0] - '0');
    return i < count ? i : 0;
}

inline void save_online_profile(PortSettings& settings, std::size_t index,
                                std::string name, std::string server) {
    if (index >= online_profile_max || name.empty() || name.size() > 24 || server.empty() || server.size() > 80)
        throw std::invalid_argument("online profile: invalid size or index");
    for (unsigned char c : name)
        if (c < 0x20 || c > 0x7e || c == '=') throw std::invalid_argument("online profile: name must be printable");
    for (unsigned char c : server)
        if (c < 0x21 || c > 0x7e || c == '=') throw std::invalid_argument("online profile: invalid address");
    PortSettings check;
    check.other.emplace_back("online_server", server);
    (void)online_server_setting(check);
    const auto profiles = online_profiles(settings);
    if (index > profiles.size()) throw std::invalid_argument("online profile: index skips a row");
    if (profiles.size() >= online_profile_max && index == profiles.size()) throw std::invalid_argument("online profile: full");
    // On first edit of the legacy setting, migrate it into row zero.
    if (profiles.size() == 1 && !online_profile_value(settings, "online_profile.0.name")) {
        online_profile_set(settings, "online_profile.0.name", profiles[0].name);
        online_profile_set(settings, "online_profile.0.server", profiles[0].server);
    }
    online_profile_set(settings, "online_profile." + std::to_string(index) + ".name", name);
    online_profile_set(settings, "online_profile." + std::to_string(index) + ".server", server);
    online_profile_set(settings, "online_profile_selected", std::to_string(index));
}

} // namespace omega
