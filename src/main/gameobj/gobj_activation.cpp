#include "gobj_activation.hpp"
#include <bit>
#include <stdexcept>

namespace omega {
namespace {
GameSoundResource& resource_of(VumLifecycleState& vum) {
    if (!vum.resource_1e0) throw std::runtime_error("GOBJ activation: missing VUM resource +1e0");
    return *vum.resource_1e0;
}

VumLifecycleModel& model_of(VumLifecycleState& vum) {
    if (!vum.model_68) throw std::runtime_error("GOBJ activation: missing VU1 model +68");
    return *vum.model_68;
}

bool find_model(const GobjActivationState& object, const GameSoundResource& file, GobjActivationHost& host) {
    return host.find_model(object.class_49 == 0x10 ? std::string_view(object.group_name_64) : std::string_view(file.name_4));
}
}

void gobj_activation_activate_00224330(GobjActivationState& object, GobjActivationHost& host) {
    bool activate = true;
    bool group = false;
    object.removed_2e = 0;
    host.add_active(object);
    auto* vum = host.model_for(object);
    if (vum && (resource_of(*vum).flags_0 & 4)) {
        auto& file = resource_of(*vum);
        const bool found = find_model(object, file, host);
        activate = false;
        if (found) {
            if (model_of(*vum).word_28 == 0) {
                if (object.class_49 == 0x10) {
                    activate = host.group_models_active(object, 0);
                    group = true;
                    if (activate && !file.loaded_94) activate = false;
                }
            } else if (file.loaded_94) {
                activate = true;
            }
            ++model_of(*vum).word_28;
        }
        if (!activate) {
            object.removed_2e = 1;
            host.stream_load(file, object, !group);
        }
    }
    if (activate) host.activate(object, 0);
    object.present_2d = 1;
}

void gobj_activation_deactivate_00224180(GobjActivationState& object, std::uint8_t mode, GobjActivationHost& host) {
    bool deactivate = true;
    host.remove_active(object);
    auto* vum = host.model_for(object);
    if (vum && (resource_of(*vum).flags_0 & 4)) {
        auto& file = resource_of(*vum);
        const bool found = find_model(object, file, host);
        deactivate = false;
        if (found && std::bit_cast<std::int32_t>(model_of(*vum).word_28) > 0) --model_of(*vum).word_28;
        if (model_of(*vum).word_28 == 0) {
            if (vum->word_64 == 0) host.stream_release(file, object);
        } else {
            deactivate = true;
        }
    }
    if (mode == 1 && object.subclass_4c == host.generator_type()) host.force_generator_deactivate(object);
    if (object.magic_4 == 0xbebaafde && deactivate) host.deactivate(object, 0);
    object.present_2d = 0;
}

void gobj_activation_stream_cb_002240e0(GobjActivationState& object, std::int32_t enable, GobjActivationHost& host) {
    if (enable) {
        host.activate(object, 0);
        object.removed_2e = 0;
    } else {
        host.deactivate(object, 0);
    }
}
}
