#include "tests/test.hpp"

#include "config.hpp"
#include "hotkey.hpp"

#include <string>

using namespace oldbox;

TEST(hotkey_parse_and_canonical_name) {
    const auto default_key = parse_hotkey(kDefaultHudHotkey);
    CHECK(default_key.has_value());
    CHECK(default_key->ctrl);
    CHECK(!default_key->alt);
    CHECK(!default_key->shift);
    CHECK(!default_key->gui);
    CHECK_EQ(default_key->scancode, 58); // SDL_SCANCODE_F1
    CHECK_EQ(hotkey_name(*default_key), std::string("Ctrl+F1"));

    // Case and whitespace are free; modifiers may be listed in any order.
    const auto alt_del = parse_hotkey("  del + ALT + ctrl ");
    CHECK(alt_del.has_value());
    CHECK(alt_del->ctrl);
    CHECK(alt_del->alt);
    CHECK_EQ(alt_del->scancode, 76); // SDL_SCANCODE_DELETE
    CHECK_EQ(hotkey_name(*alt_del), std::string("Ctrl+Alt+Delete"));

    const auto shifted = parse_hotkey("shift+ctrl+a");
    CHECK(shifted.has_value());
    CHECK_EQ(shifted->scancode, 4); // SDL_SCANCODE_A
    CHECK_EQ(hotkey_name(*shifted), std::string("Ctrl+Shift+A"));

    const auto fn = parse_hotkey("alt+f24");
    CHECK(fn.has_value());
    CHECK_EQ(fn->scancode, 115);
    CHECK_EQ(hotkey_name(*fn), std::string("Alt+F24"));

    const auto digits = parse_hotkey("gui+0");
    CHECK(digits.has_value());
    CHECK(digits->gui);
    CHECK_EQ(digits->scancode, 39);
    CHECK_EQ(hotkey_name(*digits), std::string("Gui+0"));

    // The canonical spelling parses back to the same shortcut.
    const auto roundtrip = parse_hotkey(hotkey_name(*alt_del));
    CHECK(roundtrip.has_value());
    CHECK(*roundtrip == *alt_del);
}

TEST(hotkey_rejects_invalid_or_unmodified_shortcuts) {
    // A bare key would steal guest input again; that is what the HUD hotkey
    // is supposed to prevent.
    CHECK(!parse_hotkey("f1").has_value());
    CHECK(!parse_hotkey("a").has_value());
    CHECK(!parse_hotkey("").has_value());
    CHECK(!parse_hotkey("ctrl+").has_value());
    CHECK(!parse_hotkey("ctrl").has_value());
    CHECK(!parse_hotkey("ctrl+ctrl").has_value());
    CHECK(!parse_hotkey("ctrl+f1+f2").has_value());
    CHECK(!parse_hotkey("hyper+f1").has_value());
    CHECK(!parse_hotkey("ctrl+f25").has_value());
    CHECK(!parse_hotkey("ctrl+bogus").has_value());
    // Modifiers do not count as the main key.
    CHECK(!parse_hotkey("ctrl+alt+shift").has_value());
    CHECK(!hotkey_name(Hotkey{}).size());
    CHECK(!hotkey_name(Hotkey{true, false, false, false, 0}).size());
}

TEST(hotkey_matches_exact_modifiers) {
    const auto hotkey = parse_hotkey("ctrl+f1");
    CHECK(hotkey.has_value());
    CHECK(hotkey_matches(*hotkey, 58, true, false, false, false));
    // Extra or missing modifiers must not trigger the shortcut.
    CHECK(!hotkey_matches(*hotkey, 58, true, true, false, false));
    CHECK(!hotkey_matches(*hotkey, 58, true, false, true, false));
    CHECK(!hotkey_matches(*hotkey, 58, false, false, false, false));
    CHECK(!hotkey_matches(*hotkey, 59, true, false, false, false));
    CHECK(!hotkey_matches(Hotkey{}, 58, true, false, false, false));
}

TEST(hotkey_from_settings_capture) {
    // A modifier-only press cannot become a hotkey.
    CHECK(!make_hotkey(224, true, false, false, false).has_value()); // left Ctrl
    CHECK(!make_hotkey(58, false, false, false, false).has_value()); // bare F1
    CHECK(!make_hotkey(999, true, false, false, false).has_value());
    const auto made = make_hotkey(58, true, true, false, false);
    CHECK(made.has_value());
    CHECK_EQ(hotkey_name(*made), std::string("Ctrl+Alt+F1"));
    CHECK_EQ(hotkey_key_name(58), std::string("F1"));
    CHECK_EQ(hotkey_key_name(76), std::string("Delete"));
    CHECK(hotkey_key_name(999).empty());
}

TEST(command_line_hud_key_option) {
    SystemConfig defaults;
    CHECK_EQ(defaults.hud_key, std::string("ctrl+f1"));
    char a0[] = "oldbox";
    char a1[] = "--hud-key";
    char a2[] = "Alt+Ctrl+Del";
    char* argv[] = {a0, a1, a2};
    const CommandLine cli = parse_command_line(3, argv, defaults);
    CHECK_EQ(cli.config.hud_key, std::string("Ctrl+Alt+Delete"));

    char b2[] = "f2"; // no modifier: rejected
    char* bad[] = {a0, a1, b2};
    bool threw = false;
    try {
        (void)parse_command_line(3, bad, defaults);
    } catch (const Error&) {
        threw = true;
    }
    CHECK(threw);
}
