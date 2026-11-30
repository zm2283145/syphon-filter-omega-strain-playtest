#pragma once
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace omega {

// 00130d10 / 00130f40 / 00131010: ordered VUM identities, not resource
// ownership. GOBs look up a HOG name; NI models require (model, HOG).
class VumTemplateCache {
public:
    void add(std::size_t model, std::string name, std::optional<std::string> alias = {});
    std::optional<std::size_t> find(std::string_view name) const;
    std::optional<std::size_t> find(std::string_view name, std::string_view alias) const;

private:
    struct Entry {
        std::size_t model;
        std::string name;
        std::optional<std::string> alias;
    };
    std::vector<Entry> entries_;
};

}
