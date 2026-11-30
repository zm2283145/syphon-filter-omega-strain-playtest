#include "texture_binding.hpp"

#include "disc.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <limits>
#include <stdexcept>

namespace omega {

std::string TextureBinder::key_of(const std::string& path) {
    const auto slash = path.find_last_of('\\');
    auto key = slash == std::string::npos ? path : path.substr(slash + 1);
    const auto dot = key.find('.');
    if (dot != std::string::npos) key.resize(dot);
    return key;
}

bool TextureBinder::same_name(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    return true;
}

TextureBinder::Container TextureBinder::hog_container(std::string label, std::span<const std::uint8_t> hog) {
    Container container{std::move(label), hog_member_names(hog, hog.size()), {}};
    container.read = [hog](const std::string& member) {
        const auto extent = hog_member(hog, hog.size(), member);
        const auto bytes = hog.subspan(static_cast<std::size_t>(extent.offset), static_cast<std::size_t>(extent.size));
        return std::vector<std::uint8_t>(bytes.begin(), bytes.end());
    };
    return container;
}

std::int32_t TextureBinder::find(const std::string& key) {
    for (std::size_t i = 0; i < entries_.size(); ++i)
        if (entries_[i].present && same_name(entries_[i].key, key)) {
            if (entries_[i].references == 0) {
                erase_deleted(static_cast<std::int32_t>(i));
                ++stats_.revived;
            }
            ++entries_[i].references;
            return static_cast<std::int32_t>(i);
        }
    return absent;
}

void TextureBinder::erase_deleted(std::int32_t index) {
    const auto found = std::find(deleted_.begin(), deleted_.end(), index);
    if (found != deleted_.end()) deleted_.erase(found);
}

void TextureBinder::destroy(std::int32_t index) {
    entries_.at(static_cast<std::size_t>(index)) = {{}, {}, {}, 0, false};
    erase_deleted(index);
    ++stats_.destroyed;
}

std::int32_t TextureBinder::insert(std::string key, std::string container, std::vector<std::uint8_t> bytes) {
    std::int32_t index;
    if (!free_.empty()) {
        index = free_.front();
        free_.pop_front();
    } else if (!deleted_.empty()) {
        index = deleted_.front();
        deleted_.pop_front();
    } else {
        if (entries_.size() >= static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
            throw std::length_error("TextureBinder 0037fea0: texture ID table exhausted");
        index = static_cast<std::int32_t>(entries_.size());
        entries_.push_back({{}, {}, {}, 0, false});
    }
    auto& entry = entries_.at(static_cast<std::size_t>(index));
    if (entry.present) {
        if (std::bit_cast<std::int32_t>(entry.references) > 0)
            throw std::runtime_error("TextureBinder 0037fea0: reusable texture still has live references");
        destroy(index);
    }
    entry = {std::move(key), std::move(container), std::move(bytes), 1};
    return index;
}

void TextureBinder::remove_texture(std::int32_t index, bool keep) {
    if (index < 0 || static_cast<std::size_t>(index) >= entries_.size())
        throw std::out_of_range("TextureBinder 003813a0: texture ID outside the table");
    auto& entry = entries_[static_cast<std::size_t>(index)];
    if (!entry.present) return;
    --entry.references;
    if (entry.references == 0) deleted_.push_back(index);
    if (!keep && std::bit_cast<std::int32_t>(entry.references) <= 0) {
        destroy(index);
        free_.push_back(index);
    }
}

void TextureBinder::flush_deleted() {
    while (!deleted_.empty()) {
        const auto index = deleted_.front();
        const auto& entry = entries_.at(static_cast<std::size_t>(index));
        if (!entry.present || std::bit_cast<std::int32_t>(entry.references) > 0)
            throw std::runtime_error("TextureBinder 003812d0: pending texture is absent or still referenced");
        destroy(index);
        free_.push_back(index);
    }
}

void TextureBinder::flush_textures() {
    for (const auto& entry : entries_) stats_.destroyed += entry.present;
    entries_.clear();
    deleted_.clear();
    free_.clear();
}

std::int32_t TextureBinder::lookup_or_load(const std::string& name, const Container& container) {
    const auto path = name + ".tdx";
    const auto key = key_of(path);
    if (const auto index = find(key); index != absent) {
        ++stats_.reused;
        return index;
    }
    // 0037fea0: the member (0036d2a0, case-insensitive first match) must
    // exist (0036def0) and be smaller than 0x100041 (0036de50).
    for (const auto& member : container.names) {
        if (!same_name(member, path)) continue;
        auto bytes = container.read(member);
        if (bytes.size() >= size_limit) return absent;
        const auto index = insert(key, container.label, std::move(bytes));
        ++stats_.loaded;
        return index;
    }
    return absent;
}

std::vector<std::int32_t> TextureBinder::bind_model(const std::vector<std::string>& names, const Container& container) {
    std::vector<std::int32_t> result;
    result.reserve(names.size());
    for (const auto& name : names) {
        auto index = lookup_or_load(name, container);
        if (index == absent) {
            misses_.push_back(container.label + ":" + name);
            if (!error_set_) throw std::runtime_error("TextureBinder: ERROR.TDX fallback (00377570) not provided");
            index = find("ERROR");
            if (index == absent && !error_bytes_.empty() && error_bytes_.size() < size_limit) {
                index = insert("ERROR", "GAMEDATA\\COMMON", error_bytes_);
            }
            if (index == absent) ++stats_.unresolved;
            else ++stats_.error_fallbacks;
        }
        result.push_back(index);
    }
    return result;
}

std::vector<std::int32_t> TextureBinder::bind_model(const std::vector<std::string>& names, const Container& container,
                                                  std::size_t mesh_count, std::size_t material_count) {
    if (mesh_count == 0 || material_count == 0) {
        ++stats_.empty_models;
        return {};
    }
    return bind_model(names, container);
}

}
