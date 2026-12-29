#include "hotkey.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <vector>

namespace oldbox {
namespace {

struct KeyName {
    const char* name;
    int scancode;
    const char* display;
};

// SDL3 scancode values (SDL_scancode.h).  Keeping the table here means the
// emulator core can parse --hud-key on machines where SDL is not built.
constexpr KeyName kNamedKeys[] = {
    {"esc", 41, "Esc"},           {"escape", 41, "Esc"},
    {"enter", 40, "Enter"},       {"return", 40, "Enter"},
    {"backspace", 42, "Backspace"}, {"tab", 43, "Tab"},
    {"space", 44, "Space"},       {"capslock", 57, "CapsLock"},
    {"minus", 45, "Minus"},       {"equals", 46, "Equals"},
    {"equal", 46, "Equals"},      {"comma", 54, "Comma"},
    {"period", 55, "Period"},     {"slash", 56, "Slash"},
    {"backslash", 49, "Backslash"},
    {"semicolon", 51, "Semicolon"}, {"apostrophe", 52, "Apostrophe"},
    {"grave", 53, "Grave"},
    {"leftbracket", 47, "LeftBracket"}, {"rightbracket", 48, "RightBracket"},
    {"printscreen", 70, "PrintScreen"}, {"scrolllock", 71, "ScrollLock"},
    {"pause", 72, "Pause"},       {"insert", 73, "Insert"},
    {"ins", 73, "Insert"},        {"home", 74, "Home"},
    {"pageup", 75, "PageUp"},     {"pgup", 75, "PageUp"},
    {"delete", 76, "Delete"},     {"del", 76, "Delete"},
    {"end", 77, "End"},           {"pagedown", 78, "PageDown"},
    {"pgdn", 78, "PageDown"},     {"right", 79, "Right"},
    {"left", 80, "Left"},         {"down", 81, "Down"},
    {"up", 82, "Up"},             {"numlock", 83, "NumLock"},
    {"kp_enter", 88, "KP Enter"}, {"kpenter", 88, "KP Enter"},
    {"kp_divide", 84, "KP Divide"}, {"kp_multiply", 85, "KP Multiply"},
    {"kp_minus", 86, "KP Minus"}, {"kp_plus", 87, "KP Plus"},
};

std::string lower_ascii(std::string_view text) {
    std::string out(text);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return out;
}

std::string_view trim_view(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
    return text;
}

struct KeyInfo {
    int scancode = 0;
    std::string display;
};

// Resolves a key name (one token after lower-casing) to its scancode and
// canonical display name.  Returns empty info for unknown names.
KeyInfo resolve_key(const std::string& name) {
    for (const KeyName& key : kNamedKeys) {
        if (name == key.name) return {key.scancode, key.display};
    }
    if (name.size() == 1) {
        const char c = name[0];
        if (c >= 'a' && c <= 'z') {
            return {4 + (c - 'a'), std::string(1, char(c - 'a' + 'A'))};
        }
        if (c >= '1' && c <= '9') return {30 + (c - '1'), std::string(1, c)};
        if (c == '0') return {39, "0"};
    }
    if (name.size() >= 2 && name[0] == 'f') {
        int number = 0;
        const char* first = name.data() + 1;
        const char* last = name.data() + name.size();
        auto [ptr, ec] = std::from_chars(first, last, number);
        if (ec == std::errc{} && ptr == last && number >= 1 && number <= 24) {
            const int scancode = number <= 12 ? 58 + (number - 1) : 104 + (number - 13);
            return {scancode, "F" + std::to_string(number)};
        }
    }
    return {};
}

bool is_modifier_token(const std::string& token, Hotkey& hotkey) {
    if (token == "ctrl" || token == "control") { hotkey.ctrl = true; return true; }
    if (token == "alt") { hotkey.alt = true; return true; }
    if (token == "shift") { hotkey.shift = true; return true; }
    if (token == "gui" || token == "win" || token == "super" || token == "meta" || token == "cmd") {
        hotkey.gui = true;
        return true;
    }
    return false;
}

} // namespace

std::optional<Hotkey> parse_hotkey(std::string_view text) {
    std::string_view remaining = trim_view(text);
    if (remaining.empty()) return std::nullopt;
    Hotkey hotkey;
    int main_key = 0;
    std::size_t start = 0;
    for (;;) {
        const std::size_t plus = remaining.find('+', start);
        const std::string_view raw = trim_view(remaining.substr(
            start, plus == std::string_view::npos ? std::string_view::npos : plus - start));
        if (raw.empty()) return std::nullopt;
        const std::string token = lower_ascii(raw);
        if (!is_modifier_token(token, hotkey)) {
            const KeyInfo info = resolve_key(token);
            if (!info.scancode || main_key != 0) return std::nullopt;
            main_key = info.scancode;
        }
        if (plus == std::string_view::npos) break;
        start = plus + 1;
    }
    // Require a modifier: a plain F1/F2 registered by the emulator is exactly
    // the conflict this hotkey is meant to remove.
    if (!main_key || !(hotkey.ctrl || hotkey.alt || hotkey.shift || hotkey.gui)) return std::nullopt;
    hotkey.scancode = main_key;
    return hotkey;
}

std::string hotkey_key_name(int scancode) {
    if (scancode >= 4 && scancode <= 29)
        return std::string(1, char('A' + (scancode - 4)));
    if (scancode >= 30 && scancode <= 39) {
        if (scancode == 39) return "0";
        return std::string(1, char('1' + (scancode - 30)));
    }
    if (scancode >= 58 && scancode <= 69) return "F" + std::to_string(scancode - 58 + 1);
    if (scancode >= 104 && scancode <= 115) return "F" + std::to_string(scancode - 104 + 13);
    for (const KeyName& key : kNamedKeys) {
        if (key.scancode == scancode) return key.display;
    }
    return {};
}

std::string hotkey_name(const Hotkey& hotkey) {
    if (!hotkey.valid()) return {};
    std::string name;
    if (hotkey.ctrl) name += "Ctrl+";
    if (hotkey.alt) name += "Alt+";
    if (hotkey.shift) name += "Shift+";
    if (hotkey.gui) name += "Gui+";
    name += hotkey_key_name(hotkey.scancode);
    return name;
}

std::optional<Hotkey> make_hotkey(int scancode, bool ctrl, bool alt, bool shift, bool gui) {
    if (hotkey_key_name(scancode).empty()) return std::nullopt;
    if (!(ctrl || alt || shift || gui)) return std::nullopt;
    Hotkey hotkey;
    hotkey.ctrl = ctrl;
    hotkey.alt = alt;
    hotkey.shift = shift;
    hotkey.gui = gui;
    hotkey.scancode = scancode;
    return hotkey;
}

bool hotkey_matches(const Hotkey& hotkey, int scancode, bool ctrl, bool alt, bool shift, bool gui) {
    return hotkey.valid() && hotkey.scancode == scancode && hotkey.ctrl == ctrl && hotkey.alt == alt &&
           hotkey.shift == shift && hotkey.gui == gui;
}

} // namespace oldbox
