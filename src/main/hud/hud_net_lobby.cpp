#include "hud_net_lobby.hpp"

#include "gui_draw.hpp"
#include "hud_screen_draw.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace omega {

int HudNetLobby::element(const char* name) {
    const int e = screen_.find_element(screen_.root(), name);
    if (e < 0) throw std::runtime_error(std::string("IALOBBYN: missing element ") + name);
    return e;
}

HudNetLobby::HudNetLobby(IeScreen screen) : screen_(std::move(screen)) {
    const int root = screen_.root();
    screen_.set_visible(root, 1, true);
    create_ = element("creategame");
    create_bracket_ = element("bracketsb");
    join_ = element("joingame");
    join_bracket_ = element("bracketsa");
    back_ = element("triangle");
    text(back_, "Back");
    row_node_ = screen_.find_child(root, "bracketsc");
    if (row_node_ < 0) throw std::runtime_error("IALOBBYN: missing game row bracketsc");
    screen_.set_visible(row_node_, 0, true);
    for (const char* name : {"smalltext", "filmstrip", "dotsbottom", "bar", "background_text"}) {
        const int node = screen_.find_node(root, name);
        if (node < 0) throw std::runtime_error(std::string("IALOBBYN: missing animated node ") + name);
        const int e = screen_.create_element(node);
        ie_anim_range(screen_.element_at(e).anim, 0.0F, std::string_view(name) == "filmstrip" ? 300.0F : 60.0F, 0);
    }
    notice_ = screen_.create_element(row_node_);
    place(notice_, -150.0F);
    notice("Searching for LAN games...");
    activate();
}

void HudNetLobby::text(int e, const std::string& value, bool enabled) {
    auto& el = screen_.element_at(e);
    if (el.text < 0) throw std::runtime_error("IALOBBYN: a text element has no TEXT frame");
    screen_.set_text(el.text, value);
    el.flag_19 = 0;
    ie_text_colour(screen_.text_object(el.text),
                   enabled ? std::array{1.0F, 1.0F, 1.0F, 1.0F} : std::array{0.5F, 0.5F, 0.5F, 1.0F});
}

void HudNetLobby::place(int e, float y) {
    const auto& m = screen_.node(screen_.element_at(e).node).matrix;
    screen_.element_at(e).words_20 = {160.0F - m[12], -m[13], y - m[14], 1.0F};
}

std::optional<std::uint64_t> HudNetLobby::selected() const {
    if (!games_screen_ || rows_.empty()) return std::nullopt;
    return rows_[selection_].game.id;
}

void HudNetLobby::refresh(const std::vector<Game>& games) {
    const auto previous = selected();
    std::vector<Row> next;
    next.reserve(games.size());
    for (const auto& game : games) {
        auto old = std::find_if(rows_.begin(), rows_.end(), [&](const Row& row) { return row.game.id == game.id; });
        const int e = old == rows_.end() ? screen_.create_element(row_node_) : std::exchange(old->element, -1);
        if (old == rows_.end() || old->game.text != game.text || old->game.joinable != game.joinable)
            text(e, game.text, game.joinable);
        next.push_back({game, e});
    }
    for (const auto& row : rows_)
        if (row.element >= 0) screen_.remove_element(row.element);
    rows_ = std::move(next);
    if (games_screen_) {
        selection_ = 0;
        if (previous)
            for (std::size_t i = 0; i < rows_.size(); ++i)
                if (rows_[i].game.id == *previous) selection_ = i;
    }
    if (rows_.empty() && notice_text_.empty()) notice("Searching for LAN games...");
    else if (!rows_.empty() && notice_text_ == "Searching for LAN games...") notice("");
    activate();
}

void HudNetLobby::activate() {
    for (const int e : {create_, create_bracket_, join_, join_bracket_})
        screen_.show_element(e, games_screen_ ? 0 : 1);
    screen_.show_element(back_, 1);
    if (!games_screen_) {
        ie_anim_range(screen_.element_at(selection_ == 0 ? create_bracket_ : join_bracket_).anim, 0.0F, 8.0F, 1);
        screen_.fade_element(selection_ == 0 ? join_bracket_ : create_bracket_, 0.0F);
    }
    const auto visible_rows = std::max<std::size_t>(1, static_cast<std::size_t>(256.0F / row_height_));
    const std::size_t first = selection_ < visible_rows ? 0 : selection_ - visible_rows + 1;
    for (std::size_t i = 0; i < rows_.size(); ++i) {
        const int e = rows_[i].element;
        const bool shown = games_screen_ && i >= first && i - first < visible_rows;
        screen_.show_element(e, shown ? 1 : 0);
        if (!shown) continue;
        place(e, 210.0F - row_height_ * static_cast<float>(i - first));
        if (i == selection_) ie_anim_range(screen_.element_at(e).anim, 0.0F, 8.0F, 1);
        else screen_.fade_element(e, 0.0F);
    }
}

HudNetLobby::Action HudNetLobby::input(std::uint16_t pressed) {
    if (pressed & 0x10) {
        if (connecting_) return Action::back;
        if (!games_screen_) return Action::back;
        games_screen_ = false;
        selection_ = 0;
        activate();
        return Action::none;
    }
    if (connecting_) return Action::none;
    const std::size_t count = games_screen_ ? rows_.size() : 2;
    if (count && (pressed & (0x1000 | 0x4000))) {
        selection_ = (selection_ + ((pressed & 0x1000) ? count - 1 : 1)) % count;
        activate();
    }
    if (!(pressed & 0x40)) return Action::none;
    if (!games_screen_) {
        if (selection_ == 0) return Action::create;
        games_screen_ = true;
        selection_ = 0;
        activate();
        return Action::none;
    }
    if (rows_.empty()) return Action::none;
    return rows_[selection_].game.joinable ? Action::join : Action::unavailable;
}

void HudNetLobby::connecting(bool value) {
    connecting_ = value;
    text(back_, value ? "Cancel" : "Back");
}

void HudNetLobby::notice(const std::string& value) {
    notice_text_ = value;
    text(notice_, value);
    screen_.show_element(notice_, value.empty() ? 0 : 1);
}

void HudNetLobby::draw(GuiDrawList& out, IeDrawState& state, std::int32_t now_ms, const GuiFont& font) {
    float height = 32.0F;
    for (const auto& row : rows_) {
        const auto& obj = screen_.text_object(screen_.element_at(row.element).text);
        const auto lines = gui_text_line_count(gui_text_from_ie(obj, &font));
        height = std::max(height, static_cast<float>(lines * font.height()) + 8.0F);
    }
    if (height != row_height_) {
        row_height_ = height;
        activate();
    }
    hud_screen_draw_003e7670(out, state, screen_, HudScreenDrawGlobals{});
    for (const int index : screen_.drawn_texts()) {
        auto& obj = screen_.text_object(index);
        if (obj.freed || obj.word_20 == 0) continue;
        ie_text_draw_state(obj, now_ms);
        gui_text_draw(out, gui_text_from_ie(obj, &font));
    }
}

}  // namespace omega
