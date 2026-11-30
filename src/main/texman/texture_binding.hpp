#pragma once

#include <cstdint>
#include <cstddef>
#include <deque>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace omega {

// Model of the texture manager (texman, global 00539248) as reached from the
// vu1model texture bind 00377570:
//  - each model texture name becomes the path "<name>.tdx" in the model's own
//    texture container (0036dfb0 with the model's texture context);
//  - 00380a40 keys the texture by the path's basename (after the last '\',
//    up to the first '.'), compared case-insensitively (00128e80); a key
//    already registered is reused (refcount +0x64) whatever container it came
//    from;
//  - otherwise 0037fea0 loads it: the member lookup 0036d2a0 is a
//    case-insensitive first match, a missing member or a size >= 0x100041
//    gives -1 and nothing is registered;
//  - on -1, 00377570 binds GAMEDATA\COMMON\ERROR.TDX instead (004bc190),
//    through the same lookup (key "ERROR").
// GOB models (003951b0) use the object's own <NAME>.HOG inside OBJECTS.HOG as
// their texture context; terrain (001c2cb0) and the sky (001c1b80) use the
// mission TEX.HOG.
class TextureBinder {
public:
    static constexpr std::int32_t absent = -1;
    static constexpr std::uint64_t size_limit = 0x100041;

    struct Entry {
        std::string key;        // basename, as first registered
        std::string container;  // label of the container it was loaded from
        std::vector<std::uint8_t> bytes;
        std::uint32_t references{};
        bool present{true};     // a retired texman slot is null, not an empty named texture
    };
    struct Stats {
        std::size_t reused{}, loaded{}, error_fallbacks{}, unresolved{}, empty_models{}, revived{}, destroyed{};
    };

    // A texture container: its member names in index order and a reader for
    // an exact member name. hog_container wraps a HOG image in memory.
    struct Container {
        std::string label;
        std::vector<std::string> names;
        std::function<std::vector<std::uint8_t>(const std::string&)> read;
    };
    static Container hog_container(std::string label, std::span<const std::uint8_t> hog);

    // 00380a40 on "<name>.tdx" in the container; the registered index or -1.
    std::int32_t lookup_or_load(const std::string& name, const Container& container);
    // The ERROR.TDX fallback (plain file GAMEDATA\COMMON\ERROR.TDX).
    void set_error_texture(std::vector<std::uint8_t> bytes) { error_bytes_ = std::move(bytes); error_set_ = true; }
    // 00377570: one index per model texture name, ERROR.TDX for misses.
    std::vector<std::int32_t> bind_model(const std::vector<std::string>& names, const Container& container);
    // 00377920 skips 00377570 entirely if either header count is zero.
    // No texture-ID array, lookup/refcount, fallback or member read in that case.
    std::vector<std::int32_t> bind_model(const std::vector<std::string>& names, const Container& container,
                                       std::size_t mesh_count, std::size_t material_count);

    // 003813a0: decrement, enqueue exactly at zero; keep=false also destroys
    // nonpositive entries now. Zero-ref names remain findable until retired.
    void remove_texture(std::int32_t index, bool keep = true);
    void flush_deleted();       // 003812d0: retire pending textures, FIFO reusable IDs
    void flush_textures();      // 00381080: destroy all slots and reset the next ID

    const std::vector<Entry>& entries() const { return entries_; }
    const std::deque<std::int32_t>& deleted_ids() const { return deleted_; }  // manager +428
    const std::deque<std::int32_t>& free_ids() const { return free_; }        // manager +434
    const Stats& stats() const { return stats_; }
    const std::vector<std::string>& misses() const { return misses_; }

    static std::string key_of(const std::string& path);
    static bool same_name(const std::string& a, const std::string& b);

private:
    std::int32_t find(const std::string& key);
    std::int32_t insert(std::string key, std::string container, std::vector<std::uint8_t> bytes);
    void erase_deleted(std::int32_t index);   // 003801a0: erase first occurrence only
    void destroy(std::int32_t index);
    std::vector<Entry> entries_;
    std::deque<std::int32_t> deleted_, free_;
    std::vector<std::uint8_t> error_bytes_;
    bool error_set_{};
    Stats stats_;
    std::vector<std::string> misses_;
};

}
