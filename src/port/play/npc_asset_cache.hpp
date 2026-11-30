#pragma once
#include "skeleton.hpp"
#include "skinned_mesh.hpp"
#include "texture.hpp"

#include <iostream>
#include <map>
#include <new>
#include <string>
#include <type_traits>

namespace omega {

// Admission-only: a mesh hit may suppress its source read before intervening texture loads.
// Never evict that mesh underneath the later decode/copy. The cache dies with the level.
class NpcAssetCache {
public:
    static constexpr std::size_t default_budget = 16 * 1024 * 1024;
    static constexpr std::size_t entry_limit = 512;
    template<class T> struct Asset {
        T value;
        std::uint64_t source_hash;
    };
    struct Stats {
        std::size_t bytes = 0, entries = 0, hits = 0, misses = 0, declined = 0;
        bool allocation_failed = false;
    };

    explicit NpcAssetCache(std::size_t budget = default_budget) : budget_(budget) {}
    NpcAssetCache(const NpcAssetCache&) = delete;
    NpcAssetCache& operator=(const NpcAssetCache&) = delete;
    const Stats& stats() const { return stats_; }

    template<class T> const Asset<T>* find(const std::string& key) {
        const auto& table = entries<T>();
        const auto found = table.find(key);
        if (found == table.end()) { ++stats_.misses; return nullptr; }
        ++stats_.hits;
        return &found->second;
    }

    template<class T> bool store(const std::string& key, const T& value, std::uint64_t source_hash = 0) {
        auto& table = entries<T>();
        if (table.contains(key)) return false;
        if (stats_.allocation_failed || stats_.entries == entry_limit || !cacheable(value) ||
            charge(key, value) > budget_ - stats_.bytes) {
            ++stats_.declined;
            return false;
        }
        try {
            const auto found = table.emplace(key, Asset<T>{value, source_hash}).first;
            const auto bytes = charge(found->first, found->second.value);
            if (bytes > budget_ - stats_.bytes) {
                table.erase(found);
                ++stats_.declined;
                return false;
            }
            stats_.bytes += bytes;
            ++stats_.entries;
            return true;
        } catch (const std::bad_alloc&) {
            // Existing hits must remain valid, even if an intervening image admission fails.
            stats_.allocation_failed = true;
            ++stats_.declined;
            std::cerr << "NPC asset cache: allocation failed; keeping existing entries without further admissions\n";
            return false;
        }
    }

private:
    template<class T> using Table = std::map<std::string, Asset<T>>;
    Table<SkinnedMesh> meshes_;
    Table<Texture> images_;
    Table<SkeletonDefinition> skeletons_;
    Table<std::vector<SkinMatrix>> scales_;
    std::size_t budget_;
    Stats stats_;

    template<class T> Table<T>& entries() {
        if constexpr (std::is_same_v<T, SkinnedMesh>) return meshes_;
        else if constexpr (std::is_same_v<T, Texture>) return images_;
        else if constexpr (std::is_same_v<T, SkeletonDefinition>) return skeletons_;
        else {
            static_assert(std::is_same_v<T, std::vector<SkinMatrix>>);
            return scales_;
        }
    }
    template<class T> static std::size_t storage(const std::vector<T>& values) {
        return values.capacity() * sizeof(T);
    }
    static std::size_t payload(const SkinnedMesh& mesh) {
        std::size_t bytes = storage(mesh.chunks);
        for (const auto& chunk : mesh.chunks) {
            bytes += storage(chunk.microprogram_entries) + storage(chunk.vertices) + storage(chunk.groups) +
                     storage(chunk.primitives) + storage(chunk.unpack_tail);
            for (const auto& group : chunk.groups) bytes += storage(group.weights);
        }
        return bytes;
    }
    static std::size_t payload(const Texture& image) {
        std::size_t bytes = storage(image.rgba) + storage(image.mips) + storage(image.animation) +
                            storage(image.raw_alpha) + storage(image.blocks);
        for (const auto& level : image.mips) bytes += storage(level);
        for (const auto& level : image.raw_alpha) bytes += storage(level);
        for (const auto& level : image.blocks) bytes += storage(level);
        for (const auto& frame : image.animation) bytes += payload(frame);
        return bytes;
    }
    static std::size_t payload(const SkeletonDefinition& skeleton) { return storage(skeleton.bones); }
    static std::size_t payload(const std::vector<SkinMatrix>& scales) { return storage(scales); }
    template<class T> static bool cacheable(const T&) { return true; }
    static bool cacheable(const Texture& image) {
        if (image.replacement) return false;
        for (const auto& frame : image.animation) if (!cacheable(frame)) return false;
        return true;
    }
    template<class T> static std::size_t charge(const std::string& key, const T& value) {
        // Includes key capacity, map links and inline objects; nested vectors include reserved storage.
        return sizeof(typename Table<T>::value_type) + 4 * sizeof(void*) + key.capacity() + 1 + payload(value);
    }
};

}
