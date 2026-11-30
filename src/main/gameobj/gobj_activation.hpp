#pragma once
#include "vum_lifecycle.hpp"
#include <cstdint>
#include <string>
#include <string_view>

namespace omega {

struct GobjActivationState {
    std::uint32_t magic_4{0xbebaafde};
    std::uint8_t present_2d{}, removed_2e{}, class_49{};
    std::uint32_t subclass_4c{};
    std::string group_name_64;
};

// Views and callback objects must outlive queued stream requests. The model
// and resource returned here are the same storage used by VUM lifecycle.
class GobjActivationHost {
public:
    virtual ~GobjActivationHost() = default;
    virtual void add_active(GobjActivationState& object) = 0; // 00131440, duplicates allowed
    virtual void remove_active(GobjActivationState& object) = 0; // 00138ab0, all pointer matches
    virtual VumLifecycleState* model_for(GobjActivationState& object) = 0; // 002244d0
    virtual bool find_model(std::string_view name) = 0; // 00130f40, primary name or alias
    virtual bool group_models_active(GobjActivationState& object, std::int32_t arg) = 0; // 0023dd70
    // Acquire GetFileStreamMan, then request with StreamCB, mode 0, copy 0.
    // A cached request may invoke StreamCB inside these calls.
    virtual void stream_load(GameSoundResource& resource, GobjActivationState& object, bool allow_queued) = 0;
    virtual void stream_release(GameSoundResource& resource, GobjActivationState& object) = 0; // now = 0
    virtual std::uint32_t generator_type() const = 0; // *004f56b0
    virtual void force_generator_deactivate(GobjActivationState& object) = 0; // 00220bb0
    virtual void activate(GobjActivationState& object, std::int32_t arg) = 0; // virtual +5c
    virtual void deactivate(GobjActivationState& object, std::int32_t arg) = 0; // virtual +60
};

void gobj_activation_activate_00224330(GobjActivationState& object, GobjActivationHost& host);
void gobj_activation_deactivate_00224180(GobjActivationState& object, std::uint8_t mode, GobjActivationHost& host);
void gobj_activation_stream_cb_002240e0(GobjActivationState& object, std::int32_t enable, GobjActivationHost& host);

}
