#pragma once
#include "npc_generator.hpp"
#include "dme_game.hpp"
#include "solo_actor_simulation.hpp"

namespace omega::play {
inline ActorTeleportMatrix received_generator_matrix(const GeneratorSpawnMessage& message){
    auto rows=network_character_creation_matrix(message.angles,
        {message.position[0],message.position[1],message.position[2]});
    rows[3]=message.position; // 0021e198..0021e1a8 copies all four lanes.
    return rows;
}
inline SoloActorTeleportResult place_received_generator(SoloActorSimulation& actor,
    const GeneratorSpawnMessage& message){
    // 0021e498..0021e510: immediate mode2 to the human, after owner/activation
    // setup and before attachment. Construction alone omits the handler tail.
    return actor.teleport(ActorTeleportMode::place,received_generator_matrix(message));
}
}
