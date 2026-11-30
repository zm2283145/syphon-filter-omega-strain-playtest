#pragma once
#include "game_sound.hpp"
#include <cstdint>
#include <string_view>

namespace omega {

struct VumLifecycleModel {
    std::uint32_t loaded_0{};
    std::uint32_t info_flags{}; // *(*(model + 4) + 4)
    std::uint32_t word_28{}; // shared activation references, 00224330 / 00224180
};

struct VumLifecycleState {
    std::uint8_t enabled_2c{}, present_2d{}, removed_2e{};
    std::uint32_t template_60{}, word_64{};
    VumLifecycleModel* model_68{};
    std::uint64_t collision_70{};
    GameSoundResource* resource_1e0{};
    GameSoundResource* texture_1e4{};
    GameSoundResource* model_file_1e8{};
    GameSoundResource* collision_file_1ec{};
    std::uint8_t byte_1f0{}, byte_1f1{}, named_1f2{};
};

// Model/resource storage may be shared by template instances. Services may
// change the object's current pointers; callers must preserve their lifetimes.
class VumLifecycleHost {
public:
    virtual ~VumLifecycleHost() = default;
    virtual bool stream_request_done(const GameSoundResource& resource) = 0; // 003eaa40: non-blocking status query
    virtual std::uint32_t resource_data(GameSoundResource& resource) = 0; // 0036dc60
    virtual void open_hog(std::string_view name, std::uint32_t data) = 0; // 0036d540, object +74, arg3 = 0
    // 00128e80 compares the HOG names at the resources' +98 pointers,
    // not the member paths at +4 (e.g. the different .TDX / .VUM names).
    virtual bool same_hog_names(const GameSoundResource& a, const GameSoundResource& b) = 0;
    virtual void encode_file(GameSoundResource& file) = 0; // 0036e1b0(file, file +4, object +74, 0)
    virtual void load_model(VumLifecycleModel& model, GameSoundResource& file, GameSoundResource& texture) = 0;
    virtual void unload_model(VumLifecycleModel& model) = 0; // 00377780
    virtual void load_collision(std::uint64_t collision, GameSoundResource& file) = 0;
    virtual void unload_collision(std::uint64_t collision) = 0;
    virtual void remove_texture_hog(GameSoundResource& texture) = 0; // 003814d0
    virtual void base_activate(VumLifecycleState& state, std::int32_t arg) = 0; // 003ce980
    virtual void base_deactivate(VumLifecycleState& state, std::int32_t arg) = 0; // 003ce790
};

void vum_activate_00395050(VumLifecycleState& state, std::int32_t arg, VumLifecycleHost& host);
void vum_deactivate_00394ee0(VumLifecycleState& state, std::int32_t arg, VumLifecycleHost& host);

}
