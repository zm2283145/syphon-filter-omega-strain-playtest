#include "vum_template_cache.hpp"
#include "file_name_equal.hpp"
#include <utility>

namespace omega {

void VumTemplateCache::add(std::size_t model, std::string name, std::optional<std::string> alias) {
    entries_.push_back({model, std::move(name), std::move(alias)});
}

std::optional<std::size_t> VumTemplateCache::find(std::string_view name) const {
    for (const auto& entry : entries_)
        if (file_name_equal(entry.name, name) || (entry.alias && file_name_equal(*entry.alias, name)))
            return entry.model;
    return {};
}

std::optional<std::size_t> VumTemplateCache::find(std::string_view name, std::string_view alias) const {
    for (const auto& entry : entries_)
        if (file_name_equal(entry.name, name) && entry.alias && file_name_equal(*entry.alias, alias))
            return entry.model;
    return {};
}

}
