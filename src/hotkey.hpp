#pragma once
#include <optional>
#include <string>
#include <string_view>

namespace oldbox {

// A keyboard shortcut understood by the SDL frontend: one main key plus any
// combination of Ctrl/Alt/Shift/GUI.  Scancodes use SDL3's stable numbering,
// so the parser itself does not depend on SDL and stays unit-testable.
struct Hotkey {
    bool ctrl = false;
    bool alt = false;
    bool shift = false;
    bool gui = false;
    int scancode = 0; // SDL_Scancode value; zero means "not a valid key"

    [[nodiscard]] bool valid() const { return scancode != 0; }
    bool operator==(const Hotkey&) const = default;
};

// Default hotkey of the in-window HUD.  Ctrl+F1 was chosen in issue #124 so
// the emulator-owned hotkeys no longer clash with the guest's F1/F2/F3.
inline constexpr const char* kDefaultHudHotkey = "ctrl+f1";

// Parses a "+"-joined combination (for example "ctrl+f1" or
// "Ctrl+Alt+Del", case-insensitive).  A combination without at least one
// modifier is rejected on purpose: a bare key would steal guest input again.
std::optional<Hotkey> parse_hotkey(std::string_view text);

// Canonical human-readable form, e.g. "Ctrl+F1" (modifiers in Ctrl, Alt,
// Shift, GUI order).  Empty for an invalid hotkey.
std::string hotkey_name(const Hotkey& hotkey);

// Converts a key pressed in the settings UI (SDL scancode + modifier state)
// into a hotkey.  Returns nullopt for unsupported keys or modifier-only or
// unmodified combinations.
std::optional<Hotkey> make_hotkey(int scancode, bool ctrl, bool alt, bool shift, bool gui);

// Returns the canonical key name of an SDL scancode, or an empty string when
// the key is not supported.
std::string hotkey_key_name(int scancode);

// True when the key event is exactly the configured shortcut (no extra
// modifiers): Ctrl+Shift+F1 does not trigger Ctrl+F1.
bool hotkey_matches(const Hotkey& hotkey, int scancode, bool ctrl, bool alt, bool shift, bool gui);

} // namespace oldbox
