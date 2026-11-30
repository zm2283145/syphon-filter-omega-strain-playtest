#include "vum_lifecycle.hpp"
#include <stdexcept>
#include <string>

namespace omega {
namespace {
template<class T> T& required(T* pointer, const char* address, const char* field) {
    if (!pointer) throw std::runtime_error(std::string(address) + ": missing VUM " + field);
    return *pointer;
}

void open_resource(VumLifecycleState& state, VumLifecycleHost& host, const char* address) {
    auto& resource = required(state.resource_1e0, address, "resource +1e0");
    const auto data = host.resource_data(resource);
    host.open_hog(resource.name_4, data);
}
}

void vum_activate_00395050(VumLifecycleState& state, std::int32_t arg, VumLifecycleHost& host) {
    auto& resource = required(state.resource_1e0, "00395050", "resource +1e0");
    if ((resource.flags_0 & 4U) && !required(state.model_68, "00395050", "model +68").loaded_0) {
        (void)host.stream_request_done(resource);
        // The original ignores the status and re-reads +1e0, keeping that resource
        // across Read before passing its +4 name to Open.
        open_resource(state, host, "00395050");
        if (host.same_hog_names(required(state.texture_1e4, "00395050", "texture +1e4"),
                                required(state.model_file_1e8, "00395050", "model file +1e8")))
            host.encode_file(required(state.texture_1e4, "00395050", "texture +1e4"));
        host.encode_file(required(state.model_file_1e8, "00395050", "model file +1e8"));
        host.encode_file(required(state.collision_file_1ec, "00395050", "collision file +1ec"));
        host.load_model(required(state.model_68, "00395050", "model +68"),
                        required(state.model_file_1e8, "00395050", "model file +1e8"),
                        required(state.texture_1e4, "00395050", "texture +1e4"));
        if (state.collision_70)
            host.load_collision(state.collision_70, required(state.collision_file_1ec, "00395050", "collision file +1ec"));
        if (required(state.model_68, "00395050", "model +68").info_flags & 0x10U) {
            state.byte_1f0 = 0;
            state.byte_1f1 = 0;
        }
    }
    state.removed_2e = 0;
    state.enabled_2c = 1;
    host.base_activate(state, arg);
}

void vum_deactivate_00394ee0(VumLifecycleState& state, std::int32_t arg, VumLifecycleHost& host) {
    auto& resource = required(state.resource_1e0, "00394ee0", "resource +1e0");
    if (resource.flags_0 & 4U) {
        if (resource.loaded_94 && required(state.model_68, "00394ee0", "model +68").loaded_0 &&
            required(state.model_68, "00394ee0", "model +68").word_28 == 0) {
            host.unload_model(required(state.model_68, "00394ee0", "model +68"));
            if (!state.named_1f2 &&
                host.same_hog_names(required(state.texture_1e4, "00394ee0", "texture +1e4"),
                                    required(state.model_file_1e8, "00394ee0", "model file +1e8")))
                host.remove_texture_hog(required(state.texture_1e4, "00394ee0", "texture +1e4"));
            if (state.collision_70) host.unload_collision(state.collision_70);
            state.removed_2e = 1;
            if (state.named_1f2 && state.word_64 == 0) {
                open_resource(state, host, "00394ee0");
                host.encode_file(required(state.texture_1e4, "00394ee0", "texture +1e4"));
                host.remove_texture_hog(required(state.texture_1e4, "00394ee0", "texture +1e4"));
            }
        }
        if (state.template_60 && !required(state.model_68, "00394ee0", "model +68").loaded_0)
            state.removed_2e = 1;
    } else {
        state.removed_2e = 0;
    }
    state.enabled_2c = 0;
    host.base_deactivate(state, arg);
}

}
