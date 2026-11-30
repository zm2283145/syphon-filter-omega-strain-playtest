#pragma once
#include <array>
#include <cstdint>

namespace omega {

class NpcStartupDiagnostics {
public:
    enum : unsigned { first_update = 1, first_think = 2, first_move_request = 4, first_planar_motion = 8 };

    bool activate(const std::array<float, 4>& position) {
        if (active_) return false;
        active_ = true;
        position_ = position;
        return true;
    }

    unsigned logic(bool think, const std::array<float, 4>& desired, float speed, bool navigation_request = false) {
        if (!active_) return 0;
        unsigned observed = first_update;
        if (think) observed |= first_think;
        if (navigation_request || (speed != 0.0F && (desired[0] != 0.0F || desired[1] != 0.0F)))
            observed |= first_move_request;
        return take(observed);
    }

    unsigned motion(const std::array<float, 4>& position) {
        if (!active_ || (observed_ & first_planar_motion)) return 0;
        const float x = position[0] - position_[0], y = position[1] - position_[1];
        return x * x + y * y > 0.0001F ? take(first_planar_motion) : 0;
    }

private:
    unsigned take(unsigned observed) {
        const unsigned fresh = observed & ~observed_;
        observed_ |= observed;
        return fresh;
    }
    bool active_{};
    unsigned observed_{};
    std::array<float, 4> position_{};
};

}
