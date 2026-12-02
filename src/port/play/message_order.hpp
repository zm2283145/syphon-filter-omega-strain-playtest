#pragma once
#include <cstdint>
#include <mutex>

namespace omega {
// Original pending-list insertion order across receiver families. The port's
// loading executor may also enqueue, so assigning an ordinal is synchronized.
// This lock protects only the sequence; queue ownership still belongs to the
// gameplay executor or the explicitly paused background loading executor.
inline std::uint64_t next_world_message_order(){
    static std::mutex mutex;
    static std::uint64_t order{};
    const std::lock_guard lock(mutex);
    return ++order;
}
}
