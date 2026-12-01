#pragma once

#include "ie_screen.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace omega {

struct GuiDrawList;
struct GuiFont;
struct IeDrawState;

// cHudNetLobby (January prototype 002682d0..00269650), using COMMON\IALOBBYN.HOG.
class HudNetLobby {
public:
    struct Game {
        std::uint64_t id = 0;
        std::string text;
        bool joinable = true;
    };
    enum class Action { none, create, join, back, unavailable };

    explicit HudNetLobby(IeScreen screen);
    void refresh(const std::vector<Game>& games);
    Action input(std::uint16_t pressed);
    void update(float seconds) { screen_.update(seconds); }
    void draw(GuiDrawList& out, IeDrawState& state, std::int32_t now_ms, const GuiFont& font);
    std::optional<std::uint64_t> selected() const;
    void connecting(bool value);
    void notice(const std::string& text);
    IeScreen& screen() { return screen_; }

private:
    struct Row {
        Game game;
        int element = -1;
    };
    int element(const char* name);
    void text(int element, const std::string& value, bool enabled = true);
    void activate();
    void place(int element, float y);

    IeScreen screen_;
    int create_ = -1, create_bracket_ = -1, join_ = -1, join_bracket_ = -1, back_ = -1;
    int row_node_ = -1, notice_ = -1;
    std::vector<Row> rows_;
    std::string notice_text_;
    std::size_t selection_ = 0;
    float row_height_ = 32.0F;
    bool games_screen_ = true, connecting_ = false;
};

}  // namespace omega
