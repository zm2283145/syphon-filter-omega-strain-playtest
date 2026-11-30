#include "lan_play_level_teardown.hpp"

#include "dme_game.hpp"
#include "lan_net_core.hpp"
#include "level_load.hpp"

#include <stdexcept>

namespace omega {

PlayTeardownReport run_lan_play_level_teardown(lan::LanNetCore& core, const GameEndState& game,
                                               const PlayTeardownActions& actions, LanTeardownSession session) {
    auto& live = core.memory();
    if (!core.level_loaded() || live.read(dme::kNetworkGame, 1) != 1)
        throw std::runtime_error("LAN level teardown requires a loaded multiplayer game");
    // G+1c7 skips 0044e340 / 0042b1f0. The live frontend opts in only when it
    // will carry this same core and connected transport through the next GUI pass.
    const bool retain = session == LanTeardownSession::Retain;
    if (game.b1c7 && !retain)
        throw std::runtime_error("LAN level teardown: G+1c7 keep-game continuation is not hosted");
    if (retain && !game.b1c7)
        throw std::runtime_error("LAN level teardown: retained session requires G+1c7");
    if (!retain && core.call(live, 0x4294c0, {}) && !core.has_lobby_exit())
        throw std::runtime_error("LAN level teardown requires a lobby-exit service");

    PlayTeardownNetwork network;
    network.multiplayer_5721c8 = static_cast<std::uint8_t>(live.read(dme::kNetworkGame, 1));
    network.quit_latch_5721d8 = static_cast<std::uint8_t>(live.read(dme::kQuitRequest, 1));
    network.popup_kind_5723b0 = static_cast<std::uint8_t>(live.read(0x5723b0, 1));
    network.network_5721b8 = static_cast<std::uint8_t>(live.read(0x5721b8, 1));
    const auto copy_mode_globals = [](LevelLoadMemory& to, const LevelLoadMemory& from) {
        for (const auto global : {dme::kNetworkGame, dme::kQuitRequest, 0x5721b8U})
            to.write(global, 1, from.read(global, 1));
    };
    network.call = [&core, &copy_mode_globals](LevelLoadMemory& mirror, std::uint32_t address,
                           std::initializer_list<std::uint32_t> args) -> std::uint32_t {
        // PlayTeardownNetwork's memory is the G/world mirror. The DME natives
        // must read and write the core's live network memory instead.
        const bool message_cleanup = address == 0x3e9c20 || address == 0x3c8c70;
        if (message_cleanup) copy_mode_globals(core.memory(), mirror);
        const auto result = core.call(core.memory(), address, args);
        if (message_cleanup) copy_mode_globals(mirror, core.memory());
        if (address == 0x42b2d0 && result != 0)
            throw std::runtime_error("LAN level teardown: cDME_Restart did not free all network objects");
        return result;
    };

    auto report = run_play_level_teardown(game, actions, &network);
    // 00134640 clears these globals after its last network call. They live in
    // a separate EE mirror during run_play_level_teardown, so copy them back.
    live.write(dme::kNetworkGame, 1, report.multiplayer_after);
    live.write(dme::kQuitRequest, 1, report.quit_latch_after);
    live.write(0x5721b8, 1, report.network_after);
    core.finish_level_teardown(retain);
    return report;
}

}  // namespace omega
