#include "sdl_frontend.hpp"
#ifdef OLDBOX_WITH_SDL
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <format>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#include "console.hpp"
#include "hotkey.hpp"
#include "perf.hpp"
#include "sdl_frame_loop.hpp"
#include "ui_text.hpp"
#include "icon_rgba.inc"

namespace oldbox {
namespace {

// State of the in-window command console (HUD -> Console tab).  The command interpreter
// itself lives in CommandConsole; this is only the text-editing UI.
struct ConsoleUi {
    std::string input;
    std::size_t caret = 0;
    std::vector<std::string> history;
    int history_pos = -1;      // -1: editing a new line
    std::string history_edit;  // line being edited while browsing history
    int scroll = 0;            // log lines scrolled up from the tail
};

enum HudTab { HudTabControl = 0, HudTabConsole, HudTabProfiler };

enum class HudAction {
    None,
    TabControl,
    TabConsole,
    TabProfiler,
    Close,
    ToggleCapture,
    ToggleFullscreen,
    Screenshot,
    CtrlAltDel,
    SchedMinus,
    SchedPlus,
    SchedPreset,
};

struct HudHotspot {
    SDL_FRect rect{};
    HudAction action = HudAction::None;
    int arg = 0;
};

// Terminal commands read by a background thread, executed on the main thread
// between frames (the machine is not thread-safe).
struct StdinFeed {
    std::mutex mutex;
    std::deque<std::string> lines;
};

struct SdlState {
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* texture = nullptr;
    SDL_AudioStream* audio = nullptr;
    int tex_w = 0, tex_h = 0;
    int frame_w = 0, frame_h = 0;
    bool running = true;
    bool mouse_captured = false;
    bool stdin_echo = false;  // echo piped commands (a terminal already does)
    bool stdin_prompt = false; // print an "oldbox>" prompt after each command
    std::vector<i16> audio_buffer;
    CommandConsole* console = nullptr;
    ConsoleUi ui;
    // Side-drawer HUD (the layout chosen for issue #124).  The three tabs are
    // control actions, the command console and the performance profiler.
    bool hud_open = false;
    int hud_tab = HudTabControl;
    float hud_mouse_x = -10000.0f;
    float hud_mouse_y = -10000.0f;
    bool hud_mouse_valid = false;
    std::vector<HudHotspot> hud_hotspots;
    std::string hud_message;
    Uint64 hud_message_until = 0;
    // Development hook (OLDBOX_HUD_SHOT): capture the rendered window with
    // the HUD open and exit.  Inert unless the environment variable is set.
    std::string hud_shot_path;
    int hud_shot_frames = 0;
    bool hud_shot_done = false;
    Hotkey hud_hotkey{};
    bool hud_hotkey_valid = false;
    ui::TextRenderer hud_text;
    bool hud_text_ready = false;
    // Keys the guest currently considers pressed (SDL scancode -> down).
    // Opening the HUD releases them before taking the keyboard.
    std::array<unsigned char, 512> guest_keys{};
    // Downsampled copy of the previous guest image, used to detect a visually
    // new game frame independently of the 60 Hz host loop.
    std::vector<u32> guest_samples;
    int guest_sample_w = 0;
    int guest_sample_h = 0;
};

bool stdin_is_terminal() {
#ifdef _WIN32
    return _isatty(_fileno(stdin)) != 0;
#else
    return isatty(STDIN_FILENO) != 0;
#endif
}

// Blocking byte read from the process's standard input.  Deliberately uses the
// OS handle/descriptor instead of std::cin: the reader thread is detached and
// may still be blocked here when the window closes, and it must not touch a
// C++ stream that static destruction is tearing down at process exit.
int read_stdin_byte() {
#ifdef _WIN32
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    if (input == nullptr || input == INVALID_HANDLE_VALUE) return -1;
    char c = 0;
    DWORD got = 0;
    if (!ReadFile(input, &c, 1, &got, nullptr) || got == 0) return -1;
    return static_cast<unsigned char>(c);
#else
    char c = 0;
    const ssize_t got = ::read(STDIN_FILENO, &c, 1);
    if (got <= 0) return -1;
    return static_cast<unsigned char>(c);
#endif
}

void rebuild_texture(SdlState& st, int w, int h) {
    if (st.texture) SDL_DestroyTexture(st.texture);
    st.texture = SDL_CreateTexture(st.renderer, SDL_PIXELFORMAT_XRGB8888,
                                   SDL_TEXTUREACCESS_STREAMING, w, h);
    st.tex_w = w; st.tex_h = h;
    if (st.texture)
        SDL_SetTextureScaleMode(st.texture, SDL_SCALEMODE_NEAREST);
}

void insert_ascii(std::string& text, std::size_t& caret, const char* input) {
    for (const char* p = input; p && *p; ++p) {
        const unsigned char c = static_cast<unsigned char>(*p);
        if (c < 32 || c > 126) continue;
        text.insert(text.begin() + std::ptrdiff_t(caret), char(c));
        ++caret;
    }
}

void apply_mouse_capture(SdlState& st) {
    // While the HUD is open the pointer must stay free to click its buttons;
    // the logical capture state is kept and restored when the HUD closes.
    SDL_SetWindowRelativeMouseMode(st.window, st.mouse_captured && !st.hud_open);
}

void set_hud_tab(SdlState& st, int tab) {
    tab = std::clamp(tab, int(HudTabControl), int(HudTabProfiler));
    if (st.hud_tab == tab) return;
    st.hud_tab = tab;
    st.hud_hotspots.clear();
    st.hud_mouse_valid = false;
    st.hud_message.clear();
    if (!st.hud_open) return;
    if (tab == HudTabConsole) {
        SDL_StartTextInput(st.window);
        if (st.console) st.console->note("-- console open: 'help' lists commands, Tab completes --");
    } else {
        SDL_StopTextInput(st.window);
    }
}

void set_hud_open(SdlState& st, bool open) {
    if (st.hud_open == open) return;
    st.hud_open = open;
    st.hud_hotspots.clear();
    st.hud_mouse_valid = false;
    st.hud_message.clear();
    if (open) {
        if (st.hud_tab == HudTabConsole) {
            SDL_StartTextInput(st.window);
            if (st.console) st.console->note("-- console open: 'help' lists commands, Tab completes --");
        }
    } else {
        SDL_StopTextInput(st.window);
    }
    apply_mouse_capture(st);
}

void hud_cycle_tab(SdlState& st, int delta) {
    set_hud_tab(st, (st.hud_tab + delta + int(HudTabProfiler) + 1) % (int(HudTabProfiler) + 1));
}

void history_prev(ConsoleUi& ui) {
    if (ui.history.empty()) return;
    if (ui.history_pos < 0) {
        ui.history_edit = ui.input;
        ui.history_pos = int(ui.history.size()) - 1;
    } else if (ui.history_pos > 0) {
        --ui.history_pos;
    }
    ui.input = ui.history[std::size_t(ui.history_pos)];
    ui.caret = ui.input.size();
}

void history_next(ConsoleUi& ui) {
    if (ui.history_pos < 0) return;
    if (ui.history_pos + 1 < int(ui.history.size())) {
        ++ui.history_pos;
        ui.input = ui.history[std::size_t(ui.history_pos)];
    } else {
        ui.history_pos = -1;
        ui.input = ui.history_edit;
        ui.history_edit.clear();
    }
    ui.caret = ui.input.size();
}

void console_submit(SdlState& st) {
    std::string line = st.ui.input;
    st.ui.input.clear();
    st.ui.caret = 0;
    st.ui.scroll = 0;
    st.ui.history_pos = -1;
    st.ui.history_edit.clear();
    if (line.empty()) return;
    if (st.ui.history.empty() || st.ui.history.back() != line) {
        st.ui.history.push_back(line);
        if (st.ui.history.size() > 100) st.ui.history.erase(st.ui.history.begin());
    }
    if (st.console && !st.console->execute(line)) st.running = false;
}

void console_key(SdlState& st, const SDL_KeyboardEvent& key) {
    const bool ctrl = (key.mod & SDL_KMOD_CTRL) != 0;
    switch (key.scancode) {
    case SDL_SCANCODE_RETURN:
    case SDL_SCANCODE_KP_ENTER:
        console_submit(st);
        break;
    case SDL_SCANCODE_BACKSPACE:
        if (st.ui.caret > 0) {
            st.ui.input.erase(st.ui.caret - 1, 1);
            --st.ui.caret;
        }
        break;
    case SDL_SCANCODE_DELETE:
        if (st.ui.caret < st.ui.input.size()) st.ui.input.erase(st.ui.caret, 1);
        break;
    case SDL_SCANCODE_LEFT:
        if (st.ui.caret > 0) --st.ui.caret;
        break;
    case SDL_SCANCODE_RIGHT:
        if (st.ui.caret < st.ui.input.size()) ++st.ui.caret;
        break;
    case SDL_SCANCODE_HOME:
        st.ui.caret = 0;
        break;
    case SDL_SCANCODE_END:
        st.ui.caret = st.ui.input.size();
        break;
    case SDL_SCANCODE_UP:
        history_prev(st.ui);
        break;
    case SDL_SCANCODE_DOWN:
        history_next(st.ui);
        break;
    case SDL_SCANCODE_PAGEUP:
        st.ui.scroll += 8;
        break;
    case SDL_SCANCODE_PAGEDOWN:
        st.ui.scroll = std::max(0, st.ui.scroll - 8);
        break;
    case SDL_SCANCODE_L:
        if (ctrl && st.console) {
            st.console->clear_log();
            st.ui.scroll = 0;
            st.console->note("-- console cleared --");
        }
        break;
    case SDL_SCANCODE_V:
        if (ctrl) {
            if (char* text = SDL_GetClipboardText()) {
                insert_ascii(st.ui.input, st.ui.caret, text);
                SDL_free(text);
            }
        }
        break;
    default:
        break;
    }
}

void hud_set_message(SdlState& st, std::string text) {
    st.hud_message = std::move(text);
    st.hud_message_until = SDL_GetTicks() + 2500;
}

bool hud_save_screenshot(SdlState& st, Machine& machine) {
    // The old F12 read the window back buffer, which included the overlays.
    // The HUD button asks for the guest frame itself: take it straight from
    // the display source so it has the native resolution and no HUD pixels.
    const VideoFrame f = machine.display_frame();
    if (!f.valid()) {
        hud_set_message(st, "скриншот: кадр ещё не готов");
        return false;
    }
    SDL_Surface* surface = SDL_CreateSurfaceFrom(
        f.width, f.height, SDL_PIXELFORMAT_XRGB8888, const_cast<u32*>(f.pixels), f.stride * 4);
    if (!surface) {
        hud_set_message(st, "не удалось создать поверхность скриншота");
        return false;
    }
    const bool ok = SDL_SaveBMP(surface, "oldbox-screenshot.bmp");
    SDL_DestroySurface(surface);
    hud_set_message(st, ok ? "скриншот сохранён: oldbox-screenshot.bmp"
                           : "не удалось сохранить oldbox-screenshot.bmp");
    return ok;
}

void handle_hud_click(SdlState& st, Machine& machine, float x, float y) {
    for (auto it = st.hud_hotspots.rbegin(); it != st.hud_hotspots.rend(); ++it) {
        const SDL_FRect& r = it->rect;
        if (x < r.x || y < r.y || x > r.x + r.w || y > r.y + r.h) continue;
        switch (it->action) {
        case HudAction::TabControl: set_hud_tab(st, HudTabControl); break;
        case HudAction::TabConsole: set_hud_tab(st, HudTabConsole); break;
        case HudAction::TabProfiler: set_hud_tab(st, HudTabProfiler); break;
        case HudAction::Close: set_hud_open(st, false); break;
        case HudAction::ToggleCapture:
            st.mouse_captured = !st.mouse_captured;
            apply_mouse_capture(st);
            break;
        case HudAction::ToggleFullscreen:
            SDL_SetWindowFullscreen(st.window,
                                    !(SDL_GetWindowFlags(st.window) & SDL_WINDOW_FULLSCREEN));
            break;
        case HudAction::Screenshot: (void)hud_save_screenshot(st, machine); break;
        case HudAction::CtrlAltDel:
            press_key_combo(machine, "ctrl+alt+del");
            hud_set_message(st, "Ctrl+Alt+Del отправлен гостю");
            break;
        case HudAction::SchedMinus:
        case HudAction::SchedPlus: {
            const int delta = it->action == HudAction::SchedPlus ? 8 : -8;
            const int next = std::clamp(int(machine.sched_mhz()) + delta, 4, 1024);
            machine.set_sched_mhz(u32(next));
            hud_set_message(st, std::format("шедулер: {} МГц", machine.sched_mhz()));
            break;
        }
        case HudAction::SchedPreset: {
            const int next = std::clamp(it->arg, 4, 1024);
            machine.set_sched_mhz(u32(next));
            hud_set_message(st, std::format("шедулер: {} МГц", machine.sched_mhz()));
            break;
        }
        case HudAction::None:
        default:
            break;
        }
        return;
    }
}

void handle_event(SdlState& st, Machine& machine, const SDL_Event& e) {
    switch (e.type) {
    case SDL_EVENT_QUIT:
        st.running = false;
        machine.stop();
        break;
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = e.key.down;
        const bool ctrl = (e.key.mod & SDL_KMOD_CTRL) != 0;
        // The configured HUD shortcut is emulator-owned: both its make and
        // break code are swallowed so the guest never sees half a chord.
        if (st.hud_hotkey_valid && hotkey_matches(st.hud_hotkey, int(e.key.scancode), ctrl,
                (e.key.mod & SDL_KMOD_ALT) != 0, (e.key.mod & SDL_KMOD_SHIFT) != 0,
                (e.key.mod & SDL_KMOD_GUI) != 0)) {
            if (down && !e.key.repeat) {
                if (!st.hud_open) {
                    // The modifier of the chord was already forwarded to the
                    // guest before the main key arrived.  Release every key
                    // the guest currently holds so no modifier sticks when
                    // the HUD takes the keyboard.
                    for (std::size_t code = 0; code < st.guest_keys.size(); ++code) {
                        if (!st.guest_keys[code]) continue;
                        st.guest_keys[code] = 0;
                        machine.key_event(int(code), false);
                    }
                }
                set_hud_open(st, !st.hud_open);
            }
            break;
        }
        if (st.hud_open) {
            // While the HUD has the keyboard, no key belongs to the guest.
            if (!down) break;
            if (e.key.scancode == SDL_SCANCODE_ESCAPE) {
                set_hud_open(st, false);
                break;
            }
            if (e.key.scancode == SDL_SCANCODE_TAB) {
                if (ctrl) {
                    hud_cycle_tab(st, (e.key.mod & SDL_KMOD_SHIFT) ? -1 : 1);
                } else if (st.hud_tab == HudTabConsole) {
                    if (st.console) st.console->complete(st.ui.input);
                    st.ui.caret = st.ui.input.size();
                } else {
                    hud_cycle_tab(st, (e.key.mod & SDL_KMOD_SHIFT) ? -1 : 1);
                }
                break;
            }
            if (st.hud_tab == HudTabConsole) console_key(st, e.key);
            break;
        }
        // Every key, including F1/F2/F3/F11/F12, belongs to the guest now.
        // The emulator is closed with the window close button.
        if (e.key.scancode >= 0 && std::size_t(e.key.scancode) < st.guest_keys.size())
            st.guest_keys[std::size_t(e.key.scancode)] = down ? 1 : 0;
        machine.key_event(int(e.key.scancode), down);
        break;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (st.hud_open && st.hud_tab == HudTabConsole) insert_ascii(st.ui.input, st.ui.caret, e.text.text);
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (st.hud_open) {
            SDL_Event converted = e;
            SDL_ConvertEventToRenderCoordinates(st.renderer, &converted);
            st.hud_mouse_x = converted.motion.x;
            st.hud_mouse_y = converted.motion.y;
            st.hud_mouse_valid = true;
        } else if (st.mouse_captured) {
            machine.mouse_motion(int(e.motion.xrel), int(e.motion.yrel));
        }
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (st.hud_open) {
            if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT) {
                SDL_Event converted = e;
                SDL_ConvertEventToRenderCoordinates(st.renderer, &converted);
                st.hud_mouse_x = converted.button.x;
                st.hud_mouse_y = converted.button.y;
                st.hud_mouse_valid = true;
                handle_hud_click(st, machine, st.hud_mouse_x, st.hud_mouse_y);
            }
            break;
        }
        if (!st.mouse_captured && e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && e.button.button == SDL_BUTTON_LEFT) {
            st.mouse_captured = true;
            apply_mouse_capture(st);
        } else {
            const int b = e.button.button == SDL_BUTTON_LEFT ? 0 : (e.button.button == SDL_BUTTON_RIGHT ? 1 : 2);
            machine.mouse_button(b, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (st.hud_open && st.hud_tab == HudTabConsole) {
            const int delta = e.wheel.y > 0 ? 3 : (e.wheel.y < 0 ? -3 : 0);
            st.ui.scroll = std::max(0, st.ui.scroll + delta);
        }
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Side-drawer HUD (issue #124)
// ---------------------------------------------------------------------------
//
// The HUD is drawn in a fixed 1280x720 logical space (the launcher uses the
// same convention), independently of the guest video mode.  PT Sans glyphs
// come from ui::TextRenderer.  Layout follows the chosen right-hand drawer:
// a 560 px panel with three tabs over a dimmed guest picture.  The guest
// keeps running while the HUD is open.

constexpr float kHudWidth = 1280.0f;
constexpr float kHudHeight = 720.0f;

constexpr SDL_Color hud_color(u32 rgb, Uint8 alpha = 255) {
    return SDL_Color{Uint8(rgb >> 16), Uint8(rgb >> 8), Uint8(rgb), alpha};
}

constexpr SDL_Color hud_color(int r, int g, int b, Uint8 alpha = 255) {
    return SDL_Color{Uint8(r), Uint8(g), Uint8(b), alpha};
}

constexpr SDL_Color kHudText = hud_color(0xe7eef7);
constexpr SDL_Color kHudMuted = hud_color(0x8c9eb6);
constexpr SDL_Color kHudFaint = hud_color(0x607086);
constexpr SDL_Color kHudAccent = hud_color(0x7ac8ff);
constexpr SDL_Color kHudAccentDark = hud_color(0x3a70a8);
constexpr SDL_Color kHudBorder = hud_color(0x263954);
constexpr SDL_Color kHudGreen = hud_color(0x66d69e);
constexpr SDL_Color kHudDarkText = hud_color(0x08101c);

SDL_FColor hud_fcolor(SDL_Color c) {
    return {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
}

void hud_fill_rect(SDL_Renderer* renderer, const SDL_FRect& r, SDL_Color color) {
    if (r.w <= 0.0f || r.h <= 0.0f) return;
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    SDL_RenderFillRect(renderer, &r);
}

void hud_fill_rounded(SDL_Renderer* renderer, SDL_FRect r, float radius, SDL_Color top, SDL_Color bottom) {
    if (r.w <= 0.0f || r.h <= 0.0f) return;
    radius = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    auto make_vertex = [](float x, float y, SDL_Color c) {
        SDL_Vertex v{};
        v.position.x = x;
        v.position.y = y;
        v.color = hud_fcolor(c);
        return v;
    };
    if (radius < 0.5f) {
        SDL_Vertex verts[4] = {make_vertex(r.x, r.y, top), make_vertex(r.x + r.w, r.y, top),
                               make_vertex(r.x + r.w, r.y + r.h, bottom), make_vertex(r.x, r.y + r.h, bottom)};
        int indices[6] = {0, 1, 2, 0, 2, 3};
        SDL_RenderGeometry(renderer, nullptr, verts, 4, indices, 6);
        return;
    }
    std::vector<SDL_Vertex> verts;
    const int segments = 5;
    auto add_arc = [&](float cx, float cy, float start_deg, float end_deg) {
        for (int i = 0; i <= segments; ++i) {
            const float a =
                (start_deg + (end_deg - start_deg) * float(i) / float(segments)) * 3.14159265358979f / 180.0f;
            const float x = cx + std::cos(a) * radius;
            const float y = cy + std::sin(a) * radius;
            const float t = (y - r.y) / r.h;
            SDL_Color mixed{};
            mixed.r = Uint8(top.r + (bottom.r - int(top.r)) * t);
            mixed.g = Uint8(top.g + (bottom.g - int(top.g)) * t);
            mixed.b = Uint8(top.b + (bottom.b - int(top.b)) * t);
            mixed.a = Uint8(top.a + (bottom.a - int(top.a)) * t);
            verts.push_back(make_vertex(x, y, mixed));
        }
    };
    add_arc(r.x + radius, r.y + radius, 180.0f, 270.0f);
    add_arc(r.x + r.w - radius, r.y + radius, 270.0f, 360.0f);
    add_arc(r.x + r.w - radius, r.y + r.h - radius, 0.0f, 90.0f);
    add_arc(r.x + radius, r.y + r.h - radius, 90.0f, 180.0f);
    const int perimeter = int(verts.size());
    SDL_Color middle{};
    middle.r = Uint8((top.r + bottom.r) / 2);
    middle.g = Uint8((top.g + bottom.g) / 2);
    middle.b = Uint8((top.b + bottom.b) / 2);
    middle.a = Uint8((top.a + bottom.a) / 2);
    SDL_Vertex centre = make_vertex(r.x + r.w * 0.5f, r.y + r.h * 0.5f, middle);
    std::vector<SDL_Vertex> all;
    all.reserve(verts.size() + 1);
    all.push_back(centre);
    all.insert(all.end(), verts.begin(), verts.end());
    std::vector<int> indices;
    indices.reserve(std::size_t(perimeter) * 3);
    for (int i = 0; i < perimeter; ++i) {
        indices.push_back(0);
        indices.push_back(1 + i);
        indices.push_back(1 + ((i + 1) % perimeter));
    }
    SDL_RenderGeometry(renderer, nullptr, all.data(), int(all.size()), indices.data(), int(indices.size()));
}

void hud_fill_panel(SDL_Renderer* renderer, SDL_FRect r, float radius, SDL_Color fill, SDL_Color border) {
    hud_fill_rounded(renderer, r, radius, border, border);
    const SDL_FRect inner{r.x + 1.25f, r.y + 1.25f, r.w - 2.5f, r.h - 2.5f};
    hud_fill_rounded(renderer, inner, std::max(0.0f, radius - 1.25f), fill, fill);
}

bool hud_hovered(const SdlState& st, const SDL_FRect& r) {
    return st.hud_mouse_valid && st.hud_mouse_x >= r.x && st.hud_mouse_y >= r.y &&
           st.hud_mouse_x <= r.x + r.w && st.hud_mouse_y <= r.y + r.h;
}

void hud_text_draw(SdlState& st, int size, float x, float y, const std::string& text, SDL_Color color,
                   bool bold = false) {
    st.hud_text.draw(size, x, y, text, color, bold);
}

float hud_text_width(SdlState& st, int size, const std::string& text, bool bold = false) {
    return st.hud_text.measure(size, text, bold);
}

void hud_text_right(SdlState& st, int size, float right_x, float y, const std::string& text, SDL_Color color,
                    bool bold = false) {
    st.hud_text.draw_right(size, right_x, y, text, color, bold);
}

void hud_text_center(SdlState& st, int size, float cx, float y, const std::string& text, SDL_Color color,
                     bool bold = false) {
    st.hud_text.draw_centered(size, cx, y, text, color, bold);
}

void hud_add_hotspot(SdlState& st, SDL_FRect rect, HudAction action, int arg = 0) {
    st.hud_hotspots.push_back(HudHotspot{rect, action, arg});
}

std::string hud_group_digits(u64 value) {
    const std::string digits = std::to_string(value);
    std::string out;
    for (std::size_t i = 0; i < digits.size(); ++i) {
        if (i != 0 && (digits.size() - i) % 3 == 0) out.push_back(' ');
        out.push_back(digits[i]);
    }
    return out;
}

std::string hud_hotkey_label(const SdlState& st) {
    return st.hud_hotkey_valid ? hotkey_name(st.hud_hotkey) : std::string("Ctrl+F1");
}

void update_hud_text_scale(SdlState& st) {
    int out_w = 0, out_h = 0;
    if (SDL_GetRenderOutputSize(st.renderer, &out_w, &out_h) && out_w > 0 && out_h > 0)
        st.hud_text.set_scale(std::min(float(out_w) / kHudWidth, float(out_h) / kHudHeight));
}

void hud_draw_small_button(SdlState& st, SDL_FRect r, const std::string& label, bool hovered,
                           int font_size = 15) {
    const SDL_Color top = hovered ? hud_color(36, 58, 86) : hud_color(28, 47, 72);
    const SDL_Color bottom = hovered ? hud_color(32, 53, 80) : hud_color(23, 40, 62);
    const SDL_Color edge = hovered ? hud_color(110, 170, 225) : hud_color(64, 98, 138);
    hud_fill_rounded(st.renderer, r, 9.0f, edge, edge);
    const SDL_FRect inner{r.x + 1.3f, r.y + 1.3f, r.w - 2.6f, r.h - 2.6f};
    hud_fill_rounded(st.renderer, inner, 7.7f, top, bottom);
    hud_text_center(st, font_size, r.x + r.w * 0.5f,
                    r.y + (r.h - st.hud_text.line_height(font_size, true)) * 0.5f - 1.0f, label, kHudText,
                    true);
}

void hud_draw_chip(SdlState& st, SDL_FRect r, const std::string& label, bool selected, bool hovered,
                   int font_size = 10) {
    const float radius = r.h * 0.5f;
    if (selected) {
        hud_fill_rounded(st.renderer, r, radius, hud_color(170, 225, 255), hud_color(170, 225, 255));
        const SDL_FRect inner{r.x + 1.0f, r.y + 1.0f, r.w - 2.0f, r.h - 2.0f};
        hud_fill_rounded(st.renderer, inner, radius - 1.0f, hud_color(140, 210, 255), hud_color(72, 146, 204));
    } else {
        const SDL_Color edge = hovered ? kHudAccentDark : hud_color(46, 68, 100);
        hud_fill_rounded(st.renderer, r, radius, edge, edge);
        const SDL_FRect inner{r.x + 1.0f, r.y + 1.0f, r.w - 2.0f, r.h - 2.0f};
        const SDL_Color fill = hovered ? hud_color(26, 45, 68) : hud_color(18, 30, 48);
        hud_fill_rounded(st.renderer, inner, radius - 1.0f, fill, fill);
    }
    hud_text_center(st, font_size, r.x + r.w * 0.5f,
                    r.y + (r.h - st.hud_text.line_height(font_size, true)) * 0.5f - 0.5f, label,
                    selected ? kHudDarkText : kHudMuted, true);
}

void render_hud_header(SdlState& st, Machine& machine) {
    SDL_Renderer* r = st.renderer;
    hud_text_draw(st, 22, 744.0f, 14.0f, "OldBox HUD", kHudText, true);
    hud_text_draw(st, 10, 744.0f, 48.0f,
                  std::format("Pentium II {} МГц · {} МБ SDRAM · шедулер {} МГц", machine.cpu_mhz(),
                              machine.config().memory.size_mb, machine.sched_mhz()),
                  kHudMuted);
    hud_text_right(st, 10, 1212.0f, 30.0f, hud_hotkey_label(st) + " — закрыть", kHudMuted);
    const SDL_FRect close{1222.0f, 20.0f, 34.0f, 34.0f};
    const bool hover = hud_hovered(st, close);
    hud_fill_panel(r, close, 8.0f, hover ? hud_color(30, 52, 78) : hud_color(23, 37, 58),
                   hover ? kHudAccent : hud_color(52, 78, 112));
    hud_text_center(st, 16, close.x + close.w * 0.5f, close.y + 5.0f, "×", kHudText, true);
    hud_add_hotspot(st, close, HudAction::Close);
    hud_fill_rect(r, SDL_FRect{744.0f, 82.0f, 512.0f, 1.0f}, hud_color(0x2c4260));
    const char* labels[3] = {"Управление", "Консоль", "Профайлер"};
    const HudAction actions[3] = {HudAction::TabControl, HudAction::TabConsole, HudAction::TabProfiler};
    for (int i = 0; i < 3; ++i) {
        const SDL_FRect tab{744.0f + float(i) * 173.0f, 94.0f, 165.0f, 38.0f};
        if (st.hud_tab == i) {
            hud_fill_rounded(r, tab, 8.0f, kHudAccent, kHudAccentDark);
            hud_text_center(st, 12, tab.x + tab.w * 0.5f, tab.y + 8.0f, labels[i], kHudDarkText, true);
        } else {
            const bool hov = hud_hovered(st, tab);
            hud_fill_panel(r, tab, 8.0f, hov ? hud_color(0x1b2b42) : hud_color(0x111c2d),
                           hov ? kHudAccentDark : kHudBorder);
            hud_text_center(st, 12, tab.x + tab.w * 0.5f, tab.y + 8.0f, labels[i], kHudText);
        }
        hud_add_hotspot(st, tab, actions[i]);
    }
}

void render_hud_footer(SdlState& st, const std::string& fallback) {
    hud_fill_rect(st.renderer, SDL_FRect{744.0f, 674.0f, 512.0f, 1.0f}, hud_color(0x22344e));
    if (!st.hud_message.empty() && SDL_GetTicks() < st.hud_message_until)
        hud_text_draw(st, 10, 744.0f, 683.0f, st.hud_message, kHudAccent);
    else
        hud_text_draw(st, 10, 744.0f, 683.0f, fallback, kHudFaint);
}

void render_hud_control(SdlState& st, Machine& machine) {
    SDL_Renderer* r = st.renderer;
    const float cx = 744.0f, cw = 512.0f;
    hud_text_draw(st, 10, cx, 148.0f, "УПРАВЛЕНИЕ", kHudAccent, true);
    hud_text_right(st, 10, cx + cw, 149.0f, "клик — действие", kHudFaint);
    struct Row {
        std::string title;
        std::string chip;
        std::string sub;
        HudAction action;
    };
    const bool fullscreen = (SDL_GetWindowFlags(st.window) & SDL_WINDOW_FULLSCREEN) != 0;
    const std::vector<Row> rows = {
        {st.mouse_captured ? "Отпустить мышь" : "Захват мыши", st.mouse_captured ? "захвачена" : "свободна",
         st.mouse_captured ? "нажмите, чтобы отпустить указатель" : "нажмите, чтобы захватить указатель",
         HudAction::ToggleCapture},
        {"Полный экран", fullscreen ? "экран" : "окно",
         fullscreen ? "нажмите, чтобы вернуть окно" : "нажмите, чтобы развернуть на весь экран",
         HudAction::ToggleFullscreen},
        {"Скриншот", "BMP", "oldbox-screenshot.bmp · кадр гостя без HUD", HudAction::Screenshot},
        {"Ctrl+Alt+Del", "гостю", "отправить сочетание клавиш гостю", HudAction::CtrlAltDel},
    };
    const float row_h = 60.0f, gap = 8.0f;
    for (int i = 0; i < 4; ++i) {
        const SDL_FRect row{cx, 170.0f + float(i) * (row_h + gap), cw, row_h};
        const bool hov = hud_hovered(st, row);
        hud_fill_panel(r, row, 11.0f, hov ? hud_color(0x16283e) : hud_color(0x121f32),
                       hov ? kHudAccent : hud_color(0x2a4264));
        hud_text_draw(st, 15, row.x + 16.0f, row.y + 6.0f, rows[std::size_t(i)].title, kHudText, true);
        hud_text_draw(st, 10, row.x + 16.0f, row.y + 33.0f, rows[std::size_t(i)].sub, kHudMuted);
        const std::string& chip = rows[std::size_t(i)].chip;
        const float chip_w = hud_text_width(st, 9, chip, true) + 18.0f;
        const SDL_FRect chip_rect{row.x + row.w - 14.0f - chip_w, row.y + 15.0f, chip_w, 20.0f};
        hud_fill_panel(r, chip_rect, 10.0f, hud_color(0x1e344e), hud_color(0x3a587c));
        hud_text_center(st, 9, chip_rect.x + chip_w * 0.5f, chip_rect.y + 4.0f, chip, kHudAccent, true);
        hud_add_hotspot(st, row, rows[std::size_t(i)].action);
    }
    const SDL_FRect sched{cx, 448.0f, cw, 176.0f};
    hud_fill_panel(r, sched, 12.0f, hud_color(0x111d2f), hud_color(0x304a6e));
    hud_text_draw(st, 10, sched.x + 20.0f, sched.y + 13.0f, "ЧАСТОТА ШЕДУЛЕРА", kHudAccent, true);
    const std::string mhz = std::to_string(machine.sched_mhz());
    hud_text_draw(st, 36, sched.x + 20.0f, sched.y + 28.0f, mhz, kHudText, true);
    const float mw = hud_text_width(st, 36, mhz, true);
    hud_text_draw(st, 13, sched.x + 20.0f + mw + 8.0f, sched.y + 53.0f, "МГц", kHudMuted);
    hud_text_draw(st, 11, sched.x + 20.0f, sched.y + 90.0f,
                  "действует сразу · циклов в секунду: " + hud_group_digits(u64(machine.sched_mhz()) * 1'000'000ull),
                  kHudFaint);
    const SDL_FRect minus{sched.x + sched.w - 20.0f - 148.0f, sched.y + 16.0f, 66.0f, 38.0f};
    const SDL_FRect plus{minus.x + 74.0f, minus.y, 66.0f, 38.0f};
    hud_draw_small_button(st, minus, "− 8", hud_hovered(st, minus), 15);
    hud_draw_small_button(st, plus, "+ 8", hud_hovered(st, plus), 15);
    hud_add_hotspot(st, minus, HudAction::SchedMinus);
    hud_add_hotspot(st, plus, HudAction::SchedPlus);
    const int presets[] = {32, 48, 64, 96, 128, 233};
    for (int i = 0; i < 6; ++i) {
        const SDL_FRect preset_rect{sched.x + 20.0f + float(i) * 76.0f, sched.y + 116.0f, 68.0f, 30.0f};
        const bool selected = int(machine.sched_mhz()) == presets[i];
        hud_draw_chip(st, preset_rect, std::to_string(presets[i]), selected, hud_hovered(st, preset_rect), 10);
        hud_add_hotspot(st, preset_rect, HudAction::SchedPreset, presets[i]);
    }
    hud_text_draw(st, 9, sched.x + 20.0f, sched.y + 152.0f,
                  "32/48 — запас для медленного хоста · 233 — паспортная", kHudFaint);
}

void render_hud_console(SdlState& st, CommandConsole& console) {
    const float cx = 744.0f, cw = 512.0f;
    hud_text_draw(st, 10, cx, 148.0f, "КОНСОЛЬ", kHudAccent, true);
    hud_text_right(st, 10, cx + cw, 149.0f, "на ходу, не на паузе", kHudFaint);
    const int fs = 12;
    const float line_h = std::ceil(st.hud_text.line_height(fs)) + 3.0f;
    std::vector<std::string> lines;
    for (const std::string& raw : console.log()) {
        std::vector<std::string> wrapped = st.hud_text.wrap(fs, raw, cw - 8.0f);
        lines.insert(lines.end(), wrapped.begin(), wrapped.end());
    }
    const float log_top = 170.0f, log_bottom = 598.0f;
    const int visible = std::max(1, int((log_bottom - log_top) / line_h));
    const int max_scroll = std::max(0, int(lines.size()) - visible);
    st.ui.scroll = std::clamp(st.ui.scroll, 0, max_scroll);
    const int end = int(lines.size()) - st.ui.scroll;
    const int begin = std::max(0, end - visible);
    float y = log_top;
    for (int i = begin; i < end; ++i) {
        const std::string& line = lines[std::size_t(i)];
        const bool prompt = line.rfind("oldbox>", 0) == 0;
        hud_text_draw(st, fs, cx, y, line, prompt ? kHudAccent : kHudText);
        y += line_h;
    }
    const SDL_FRect input_box{cx - 8.0f, 608.0f, cw + 16.0f, 40.0f};
    hud_fill_panel(st.renderer, input_box, 8.0f, hud_color(0x08101a), hud_color(0x2c4668));
    const std::string prompt = "oldbox> ";
    const float prompt_w = hud_text_width(st, fs, prompt);
    std::string shown = st.ui.input;
    std::size_t off = 0;
    while (off < shown.size() && prompt_w + hud_text_width(st, fs, shown.substr(off)) > cw - 4.0f) ++off;
    hud_text_draw(st, fs, cx, 621.0f, prompt, kHudGreen);
    hud_text_draw(st, fs, cx + prompt_w, 621.0f, shown.substr(off), kHudText);
    const std::size_t caret = std::min(st.ui.caret, st.ui.input.size());
    if ((SDL_GetTicks() / 500) % 2 == 0) {
        const std::size_t visible_caret = caret > off ? caret - off : 0;
        const float caret_x = cx + prompt_w + hud_text_width(st, fs, shown.substr(off, visible_caret));
        hud_fill_rect(st.renderer, SDL_FRect{caret_x + 1.0f, 624.0f, 2.0f, 16.0f}, kHudAccent);
    }
    hud_text_draw(st, 9, cx, 654.0f,
                  "Tab — дополнение · Up/Down — история · PgUp/PgDn — прокрутка · Esc — закрыть", kHudFaint);
}

void render_hud_profiler_graph(SdlState& st, float x, float y, float w, float h) {
    Perf& profiler = perf();
    SDL_Renderer* r = st.renderer;
    hud_fill_panel(r, SDL_FRect{x, y, w, h}, 8.0f, hud_color(0x05080d), hud_color(0x384c68));
    const int columns = std::min<int>(int(profiler.history_count()), int((w - 4.0f) / 2.0f));
    float scale = 20.0f;
    for (int i = 0; i < columns; ++i) {
        const int index = int(profiler.history_count()) - columns + i;
        scale = std::max(scale, float(profiler.history(std::size_t(index)).host_ms) * 1.05f);
    }
    const float bottom = y + h - 4.0f;
    const float gh = h - 14.0f;
    for (int i = 0; i < columns; ++i) {
        const PerfFrame& frame = profiler.history(std::size_t(int(profiler.history_count()) - columns + i));
        const float gx = x + 3.0f + float(i) * 2.0f;
        float gy = bottom;
        double measured = 0.0;
        for (std::size_t n = 0; n < perf_node_count; ++n) {
            const double ms = frame.node_ms[n];
            if (ms < 0.02) continue;
            measured += ms;
            const float seg = std::clamp(float(ms / double(scale)) * gh, 0.4f, gh);
            gy -= seg;
            hud_fill_rect(r, SDL_FRect{gx, gy, 2.0f, seg}, hud_color(perf_node_desc(PerfNode(n)).color, 235));
        }
        const double other = std::max(0.0, frame.host_ms - measured);
        if (other >= 0.02) {
            const float seg = std::clamp(float(other / double(scale)) * gh, 0.4f, gh);
            gy -= seg;
            hud_fill_rect(r, SDL_FRect{gx, gy, 2.0f, seg}, hud_color(0x6b7280, 220));
        }
    }
    if (16.6667f < scale) {
        const float budget_y = bottom - (16.6667f / scale) * gh;
        SDL_SetRenderDrawColor(r, 205, 214, 230, 150);
        SDL_RenderLine(r, x + 2.0f, budget_y, x + w - 2.0f, budget_y);
    }
    hud_text_draw(st, 8, x + 8.0f, y + 4.0f, std::format("{:.0f} ms", scale), kHudMuted);
    hud_text_right(st, 8, x + w - 6.0f, y + 4.0f, "16.7 ms", kHudMuted);
}

void render_hud_profiler(SdlState& st) {
    Perf& profiler = perf();
    const float cx = 744.0f, cw = 512.0f;
    hud_text_draw(st, 10, cx, 148.0f, "ПРОФАЙЛЕР", kHudAccent, true);
    hud_text_right(st, 10, cx + cw, 149.0f, "кто съедает кадр хоста", kHudFaint);
    const PerfStats window = profiler.stats(60);
    const double row_frames = double(std::max<std::size_t>(1, window.frames));
    hud_text_draw(st, 15, cx, 170.0f, "OldBox performance", kHudAccent, true);
    const float title_w = hud_text_width(st, 15, "OldBox performance", true);
    hud_text_draw(st, 10, cx + title_w + 12.0f, 176.0f,
                  std::format("profiler {} · {:.2f} GHz host", profiler.enabled() ? "on" : "OFF",
                              profiler.ticks_per_second() / 1.0e9),
                  kHudMuted);
    hud_text_right(st, 10, cx + cw, 176.0f,
                   std::format("{} frames · {:.2f} s", window.frames, window.host_ms / 1000.0), kHudFaint);
    std::string header2;
    if (window.frames == 0) {
        header2 = profiler.enabled() ? "собираем счётчики..." : "сбор счётчиков выключен";
    } else {
        const double host_fps = window.host_ms > 0.0 ? double(window.frames) * 1000.0 / window.host_ms : 0.0;
        header2 = std::format(
            "host {:.1f} fps · {:.1f}% реального времени · кадр {:.1f} мс host / {:.1f} мс guest · guest {:.1f} fps",
            host_fps, window.realtime * 100.0, window.host_ms / double(window.frames),
            window.guest_ms / double(window.frames), window.guest_fps());
    }
    hud_text_draw(st, 10, cx, 194.0f, header2, kHudText);

    const float col_gap = 14.0f;
    const float col_w = (cw - col_gap) * 0.5f;
    const float table_y = 242.0f;
    const int row_h = 19;
    const int rows_per_col = 9;
    for (int c = 0; c < 2; ++c) {
        const float colx = cx + float(c) * (col_w + col_gap);
        hud_text_draw(st, 9, colx, table_y, "узел", kHudFaint, true);
        hud_text_right(st, 9, colx + 114.0f, table_y, "мс", kHudFaint, true);
        hud_text_right(st, 9, colx + 156.0f, table_y, "%", kHudFaint, true);
    }
    const float first_row_y = table_y + 17.0f;
    for (std::size_t i = 0; i < perf_node_count; ++i) {
        const int c = int(i) / rows_per_col;
        const int row = int(i) % rows_per_col;
        if (c >= 2) break;
        const PerfNode node = PerfNode(i);
        const PerfNodeDesc& desc = perf_node_desc(node);
        const float colx = cx + float(c) * (col_w + col_gap);
        const float ry = first_row_y + float(row) * float(row_h);
        const double ms = window.node_ms[i] / row_frames;
        const double pct = window.node_percent(node);
        const bool active = ms >= 0.005;
        const SDL_Color color = hud_color(desc.color);
        hud_text_draw(st, 10, colx, ry, desc.label, active ? color : kHudFaint, active);
        hud_text_right(st, 10, colx + 114.0f, ry, std::format("{:.2f}", ms), active ? kHudText : kHudFaint);
        hud_text_right(st, 10, colx + 156.0f, ry, std::format("{:.1f}%", pct), active ? kHudMuted : kHudFaint);
        const float bar_x = colx + 162.0f;
        const float bar_w = col_w - 162.0f;
        if (bar_w > 8.0f) {
            const SDL_FRect track{bar_x, ry + 5.0f, bar_w, 8.0f};
            hud_fill_rounded(st.renderer, track, 4.0f, hud_color(0x141f30), hud_color(0x141f30));
            if (active) {
                const float filled = std::max(2.0f, bar_w * float(std::min(1.0, pct / 45.0)));
                const SDL_FRect bar{bar_x, ry + 5.0f, std::min(bar_w, filled), 8.0f};
                hud_fill_rounded(st.renderer, bar, 4.0f, color, color);
            }
        }
    }
    const float rows_bottom = first_row_y + float(rows_per_col * row_h);
    const float graph_y = rows_bottom + 8.0f;
    const float graph_h = std::max(80.0f, 648.0f - graph_y);
    render_hud_profiler_graph(st, cx, graph_y, cw, graph_h);
}

void render_hud(SdlState& st, Machine& machine, CommandConsole& console) {
    SDL_Renderer* r = st.renderer;
    st.hud_hotspots.clear();
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    hud_fill_rect(r, SDL_FRect{0.0f, 0.0f, kHudWidth, kHudHeight}, SDL_Color{2, 5, 10, 80});
    hud_fill_rounded(r, SDL_FRect{720.0f, 0.0f, 560.0f, 720.0f}, 0.0f, SDL_Color{16, 29, 48, 252},
                     SDL_Color{5, 10, 20, 252});
    hud_fill_rect(r, SDL_FRect{720.0f, 0.0f, 2.0f, 720.0f}, kHudAccentDark);
    render_hud_header(st, machine);
    std::string hint;
    if (st.hud_tab == HudTabControl) {
        render_hud_control(st, machine);
        hint = hud_hotkey_label(st) + " или Esc — закрыть HUD · эмуляция продолжается";
    } else if (st.hud_tab == HudTabConsole) {
        render_hud_console(st, console);
        hint = "Эмуляция продолжается · pause останавливает гостя";
    } else {
        render_hud_profiler(st);
        hint = "Столбцы — разбивка кадра по узлам · линия 16.7 мс — бюджет 60 Гц";
    }
    render_hud_footer(st, hint);
}

bool guest_frame_changed(SdlState& st, const VideoFrame& f) {
    constexpr int kX = 32;
    constexpr int kY = 24;
    if (!f.valid() || !f.pixels || f.width < kX || f.height < kY) return false;
    constexpr std::size_t n = std::size_t(kX) * std::size_t(kY);
    if (st.guest_samples.size() != n || st.guest_sample_w != f.width || st.guest_sample_h != f.height) {
        st.guest_samples.resize(n);
        st.guest_sample_w = f.width;
        st.guest_sample_h = f.height;
        for (int y = 0; y < kY; ++y) {
            const u32* row = f.pixels + std::size_t(y * f.height / kY) * f.stride;
            for (int x = 0; x < kX; ++x)
                st.guest_samples[std::size_t(y) * kX + x] = row[std::size_t(x) * f.width / kX];
        }
        return true;
    }
    int changed = 0;
    for (int y = 0; y < kY; ++y) {
        const u32* row = f.pixels + std::size_t(y * f.height / kY) * f.stride;
        for (int x = 0; x < kX; ++x) {
            u32& slot = st.guest_samples[std::size_t(y) * kX + x];
            const u32 pixel = row[std::size_t(x) * f.width / kX];
            if (pixel != slot) {
                slot = pixel;
                ++changed;
            }
        }
    }
    return changed >= 8;
}

bool render_frame(SdlState& st, Machine& machine, CommandConsole& console, const VideoFrame& f) {
    {
        PerfScope scope(PerfNode::VideoOut);
        if (f.valid()) {
            st.frame_w = f.width;
            st.frame_h = f.height;
            if (!st.texture || f.width != st.tex_w || f.height != st.tex_h)
                rebuild_texture(st, f.width, f.height);
            if (!st.texture || !SDL_UpdateTexture(st.texture, nullptr, f.pixels, f.stride * 4)) return false;
            if (st.hud_open) {
                // HUD layout lives in the launcher's 1280x720 logical space;
                // the guest picture is letterboxed behind the drawer.
                if (!SDL_SetRenderLogicalPresentation(st.renderer, int(kHudWidth), int(kHudHeight),
                                                      SDL_LOGICAL_PRESENTATION_LETTERBOX) ||
                    !SDL_SetRenderDrawColor(st.renderer, 0, 0, 0, 255) || !SDL_RenderClear(st.renderer))
                    return false;
                const float scale = std::min(kHudWidth / float(f.width), kHudHeight / float(f.height));
                const SDL_FRect dst{(kHudWidth - float(f.width) * scale) * 0.5f,
                                    (kHudHeight - float(f.height) * scale) * 0.5f,
                                    float(f.width) * scale, float(f.height) * scale};
                if (!SDL_RenderTexture(st.renderer, st.texture, nullptr, &dst)) return false;
            } else if (!SDL_SetRenderLogicalPresentation(st.renderer, f.width, f.height,
                                                         SDL_LOGICAL_PRESENTATION_INTEGER_SCALE) ||
                       !SDL_SetRenderDrawColor(st.renderer, 0, 0, 0, 255) ||
                       !SDL_RenderClear(st.renderer) ||
                       !SDL_RenderTexture(st.renderer, st.texture, nullptr, nullptr)) {
                return false;
            }
            perf().add_event(PerfNode::VideoOut, u64(u32(f.width)) * u64(u32(f.height)));
        } else if (st.hud_open) {
            if (!SDL_SetRenderLogicalPresentation(st.renderer, int(kHudWidth), int(kHudHeight),
                                                  SDL_LOGICAL_PRESENTATION_LETTERBOX) ||
                !SDL_SetRenderDrawColor(st.renderer, 0, 0, 0, 255) || !SDL_RenderClear(st.renderer))
                return false;
        } else if (!SDL_RenderClear(st.renderer)) {
            return false;
        }
        if (st.hud_open) {
            update_hud_text_scale(st);
            render_hud(st, machine, console);
        }
        if (!st.hud_shot_done && !st.hud_shot_path.empty() && st.hud_shot_frames > 0 &&
            --st.hud_shot_frames == 0) {
            if (SDL_Surface* shot = SDL_RenderReadPixels(st.renderer, nullptr)) {
                SDL_SaveBMP(shot, st.hud_shot_path.c_str());
                SDL_DestroySurface(shot);
            }
            st.hud_shot_done = true;
            st.running = false;
            machine.stop();
        }
    }
    {
        PerfScope scope(PerfNode::Present);
        if (!SDL_RenderPresent(st.renderer)) return false;
    }
    // Count changes only in images actually submitted successfully to SDL.
    {
        PerfScope scope(PerfNode::VideoOut);
        if (guest_frame_changed(st, f)) perf().add_guest_frame();
    }
    return true;
}

void push_audio(SdlState& st, Machine& machine) {
    if (!st.audio || !machine.audio()) return;
    constexpr int frame_samples = 735; // 44100 / 60
    // Each guest frame produces only 735 FM frames.  Asking for more when
    // the SDL queue is low inserts silence into the emulated-time FM stream.
    // Catch-up runs call this once per guest frame, naturally filling the queue.
    st.audio_buffer.resize(std::size_t(frame_samples) * 2);
    // render_audio() carries the AudioMix scope (card resampling + speaker).
    machine.render_audio(std::span<i16>(st.audio_buffer), 44100);
    {
        // Optional raw stereo PCM capture for audio debugging/regression
        // comparisons: OLDBOX_WAV=/path/to/capture.pcm (44100 Hz, S16_LE).
        static FILE* capture = nullptr;
        static bool capture_checked = false;
        if (!capture_checked) {
            capture_checked = true;
            if (const char* path = std::getenv("OLDBOX_WAV")) {
                capture = std::fopen(path, "wb");
            }
        }
        if (capture) {
            std::fwrite(st.audio_buffer.data(), sizeof(i16),
                        st.audio_buffer.size(), capture);
            std::fflush(capture);
        }
    }
    PerfScope scope(PerfNode::AudioOut);
    SDL_PutAudioStreamData(st.audio, st.audio_buffer.data(), int(st.audio_buffer.size() * sizeof(i16)));
}

void drain_stdin(SdlState& st, StdinFeed& feed) {
    std::deque<std::string> lines;
    {
        std::lock_guard<std::mutex> lock(feed.mutex);
        lines.swap(feed.lines);
    }
    for (const std::string& line : lines) {
        if (!st.running) break;
        if (st.stdin_echo) std::printf("%s\n", line.c_str());
        if (st.console && !st.console->execute(line)) st.running = false;
        if (st.stdin_prompt && st.running) {
            std::printf("oldbox> ");
            std::fflush(stdout);
        }
    }
}

std::string find_frontend_asset(const std::string& relative) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::vector<fs::path> starts;
    if (const char* base = SDL_GetBasePath()) {
        const fs::path b(base);
        starts.push_back(b);
        // A macOS app bundle keeps its resources next to Contents/MacOS.
        starts.push_back(b.parent_path() / "Resources");
    }
    starts.push_back(fs::current_path(ec));
    for (const fs::path& start : starts) {
        fs::path p = start;
        for (int depth = 0; depth < 10; ++depth) {
            if (fs::is_regular_file(p / "assets" / relative, ec)) return (p / "assets" / relative).string();
            if (fs::is_regular_file(p / relative, ec)) return (p / relative).string();
            if (!p.has_parent_path() || p.parent_path() == p) break;
            p = p.parent_path();
        }
    }
    return {};
}
} // namespace

int run_sdl_frontend(Machine& machine) {
    // Initialise video first so the window appears even when the audio
    // subsystem is unavailable (e.g. WASAPI misbehaving on some systems).
    std::fprintf(stderr, "oldbox: initialising SDL video/events\n");
    std::fflush(stderr);
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        std::fprintf(stderr, "oldbox: SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    std::fprintf(stderr, "oldbox: SDL video ready, creating window\n");
    std::fflush(stderr);
    SDL_SetAppMetadata("OldBox", OLDBOX_VERSION, "https://example.invalid/oldbox");
    CommandConsole console(machine);
    console.note("OldBox command console ready.  'help' lists commands; the HUD has console and profiler tabs.");
    SdlState st;
    st.console = &console;
    const auto f = machine.display_frame();
    const int w = f.valid() ? f.width * 2 : 800;
    const int h = f.valid() ? f.height * 2 : 600;
    if (!SDL_CreateWindowAndRenderer("OldBox - Pentium II Reference Machine", w, h,
                                     SDL_WINDOW_RESIZABLE, &st.window, &st.renderer)) {
        std::fprintf(stderr, "oldbox: cannot create window: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    std::fprintf(stderr, "oldbox: window created (%dx%d), renderer: %s\n", w, h,
                 SDL_GetRendererName(st.renderer));
    std::fflush(stderr);
    SDL_SetRenderVSync(st.renderer, 1);
    // Window/taskbar icon (the .exe icon comes from src/oldbox.rc).
    if (SDL_Surface* icon = SDL_CreateSurfaceFrom(kIconWidth, kIconHeight, SDL_PIXELFORMAT_ARGB8888,
                                                  const_cast<std::uint8_t*>(kIconPixels), kIconWidth * 4)) {
        SDL_SetWindowIcon(st.window, icon);
        SDL_DestroySurface(icon);
    }
    const VideoFrame initial = machine.display_frame();
    if (initial.valid()) rebuild_texture(st, initial.width, initial.height);

    // HUD fonts: the same PT Sans faces as the launcher.  The HUD is optional:
    // if the fonts are missing, log a warning and keep the guest frontend
    // working (the hotkey simply does nothing).
    {
        const std::string regular = find_frontend_asset("fonts/PTSans-Regular.ttf");
        const std::string bold = find_frontend_asset("fonts/PTSans-Bold.ttf");
        const std::string fallback = find_frontend_asset("fonts/SawarabiGothic-Regular.ttf");
        std::string font_error;
        if (!regular.empty() && st.hud_text.init(st.renderer, regular, bold, font_error, fallback)) {
            st.hud_text_ready = true;
        } else {
            std::fprintf(stderr, "oldbox: HUD fonts not found (assets/fonts/PTSans-Regular.ttf): %s\n",
                         font_error.empty() ? "file missing" : font_error.c_str());
        }
    }
    const auto parsed_hotkey = parse_hotkey(machine.config().hud_key);
    if (st.hud_text_ready && parsed_hotkey) {
        st.hud_hotkey = *parsed_hotkey;
        st.hud_hotkey_valid = true;
    } else if (!parsed_hotkey) {
        std::fprintf(stderr, "oldbox: invalid --hud-key value '%s'; HUD shortcut disabled\n",
                     machine.config().hud_key.c_str());
    }
    const std::string hud_hint = st.hud_hotkey_valid ? hotkey_name(st.hud_hotkey) : std::string("Ctrl+F1");
    st.hud_tab = machine.config().perf ? HudTabProfiler : HudTabControl;
    st.hud_open = machine.config().perf && st.hud_text_ready;
    if (const char* shot = std::getenv("OLDBOX_HUD_SHOT")) {
        st.hud_shot_path = shot;
        st.hud_shot_frames = 6;
        if (const char* frames = std::getenv("OLDBOX_HUD_SHOT_FRAMES"))
            st.hud_shot_frames = std::max(1, std::atoi(frames));
        if (const char* tab = std::getenv("OLDBOX_HUD_TAB"); tab && st.hud_text_ready) {
            if (std::strcmp(tab, "console") == 0) st.hud_tab = HudTabConsole;
            else if (std::strcmp(tab, "profiler") == 0) st.hud_tab = HudTabProfiler;
            else st.hud_tab = HudTabControl;
            st.hud_open = true;
        }
    } else if (const char* tab = std::getenv("OLDBOX_HUD_TAB"); tab && st.hud_text_ready) {
        if (std::strcmp(tab, "console") == 0) st.hud_tab = HudTabConsole;
        else if (std::strcmp(tab, "profiler") == 0) st.hud_tab = HudTabProfiler;
        else st.hud_tab = HudTabControl;
        st.hud_open = true;
    }

    SDL_AudioSpec spec{SDL_AUDIO_S16, 2, 44100};
    if (!machine.config().no_sdl_audio && machine.audio() &&
        SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        st.audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, &st);
        if (st.audio) {
            SDL_ResumeAudioStreamDevice(st.audio);
            std::fprintf(stderr, "oldbox: audio device opened (44100 Hz stereo S16)\n");
        } else {
            std::fprintf(stderr, "oldbox: audio unavailable: %s\n", SDL_GetError());
        }
    }

    // Optional terminal CLI.  It is enabled by default only when stdin is a
    // terminal; --console forces it for pipes and --no-console disables it.
    // The reader is detached and owns the queue through a shared_ptr: it can
    // stay blocked in read() when the window closes and the process exits.
    auto feed = std::make_shared<StdinFeed>();
    const bool use_stdin_console =
        !machine.config().no_console &&
        (machine.config().console || stdin_is_terminal());
    if (use_stdin_console) {
        st.stdin_echo = !stdin_is_terminal();
        st.stdin_prompt = !st.stdin_echo;
        if (st.stdin_prompt) {
            std::printf("OldBox command console: 'help' lists commands, %s opens the HUD console.\n",
                        hud_hint.c_str());
            std::printf("oldbox> ");
            std::fflush(stdout);
        }
        std::fprintf(stderr, "oldbox: command console active on stdin (HUD opens with %s)\n", hud_hint.c_str());
        std::fflush(stderr);
        std::thread([feed] {
            auto push = [&feed](const std::string& line) {
                if (line.empty()) return;
                std::lock_guard<std::mutex> lock(feed->mutex);
                feed->lines.push_back(line);
                while (feed->lines.size() > 32) feed->lines.pop_front();
            };
            std::string pending;
            for (;;) {
                const int c = read_stdin_byte();
                if (c < 0) {
                    push(pending);
                    break;
                }
                if (c == '\n') {
                    push(pending);
                    pending.clear();
                } else if (c != '\r') {
                    pending.push_back(char(c));
                }
            }
        }).detach();
    }

    const auto running = [&] { return st.running && machine.running(); };
    const auto service_events = [&] {
        SDL_Event e;
        while (running() && SDL_PollEvent(&e)) handle_event(st, machine, e);
        if (use_stdin_console && running()) drain_stdin(st, *feed);
    };
    SdlFramePacing pacing{SDL_GetTicksNS(), 0, st.audio && machine.audio()};
    u64 previous_s3_render_ns = 0;
    u64 title_timer = 0;
    SdlVoodooPresentation presentation;
    while (running()) {
        presentation.begin_iteration();
        // One profiler frame = one iteration of the frontend loop, so the
        // panel sees emulation, audio, texture upload, present and sleep
        // exactly as they are interleaved in the host.
        const u64 cycles_before = machine.cpu().state().cycles;
        const u64 instr_before = machine.cpu().instruction_count();
        perf().begin_frame();
        const auto batch = run_sdl_guest_frames(pacing, previous_s3_render_ns,
            service_events, running,
            [&] { return console.paused(); },
            [&] {
                auto* voodoo = machine.voodoo();
                const u64 swap_before = voodoo ? voodoo->display_swap_generation() : 0;
                u64 run_ns = 0;
                {
                    Voodoo::ScopedDisplayConsumer consumer(voodoo, [&](const VideoFrame& f, u64 revision) {
                        presentation.swap(revision, [&] { return render_frame(st, machine, console, f); });
                    });
                    const u64 begin = SDL_GetTicksNS();
                    machine.run_frame();
                    const u64 end = SDL_GetTicksNS();
                    run_ns = end >= begin ? end - begin : 0;
                }
                push_audio(st, machine);
                if (voodoo && machine.active_video() == voodoo) {
                    const auto display = voodoo->display_swap_generation() != swap_before
                        ? SdlGuestStep::VoodooSwap : SdlGuestStep::Voodoo;
                    return SdlStepResult{display, run_ns};
                }
                return SdlStepResult{SdlGuestStep::S3, run_ns};
            }, SDL_GetTicksNS);
        auto* voodoo = machine.voodoo();
        const std::optional<u64> revision = voodoo && machine.active_video() == voodoo
            ? std::optional{voodoo->scanout_revision()} : std::nullopt;
        u64 render_ns = 0;
        presentation.finish(revision, running(), [&] {
            // S3 may compose its image on demand. Keep its own profiler scope
            // outside the host video-out scope.
            const u64 render_begin = SDL_GetTicksNS();
            const bool rendered = render_frame(st, machine, console, machine.display_frame());
            render_ns = SDL_GetTicksNS() - render_begin;
            return rendered;
        });
        if (running()) {
            title_timer += sdl_frame_ns;
            if (title_timer >= 500'000'000ull) {
                title_timer = 0;
                const auto t = machine.status_text();
                // The first line of the status text is the machine name; the
                // second one (up to its newline, not the rest of the report) goes
                // into the window title.
                const auto first_nl = t.find('\n');
                std::string line;
                if (first_nl == std::string::npos) {
                    line = t;
                } else {
                    const auto second_nl = t.find('\n', first_nl + 1);
                    line = t.substr(first_nl + 1,
                                    second_nl == std::string::npos ? std::string::npos
                                                                  : second_nl - first_nl - 1);
                }
                if (line == "OldBox" || line.rfind("OldBox", 0) == 0) line = line.substr(6);
                std::string title = "OldBox  " + line;
                if (console.paused()) title += "   [paused]";
                SDL_SetWindowTitle(st.window, title.c_str());
            }
            const u64 now = SDL_GetTicksNS();
            PerfScope scope(PerfNode::Idle);
            if (const u64 delay = pace_sdl_frame(pacing, now, batch, render_ns,
                                                previous_s3_render_ns))
                SDL_DelayNS(delay);
        }
        if (batch.frames_run > 0) {
            const u64 cycles_after = machine.cpu().state().cycles;
            const u64 instr_after = machine.cpu().instruction_count();
            // A guest-requested reset restarts the cycle/instruction counters;
            // do not let the subtraction wrap around.
            perf().end_frame(cycles_after >= cycles_before ? cycles_after - cycles_before : 0,
                             instr_after >= instr_before ? instr_after - instr_before : 0);
        } else {
            perf().cancel_frame();
        }
    }
    const auto& swaps = presentation.stats();
    if (swaps.swaps != 0)
        std::fprintf(stderr, "oldbox: Voodoo swaps %llu, presented %llu, dropped %llu, failed render attempts %llu\n",
                     static_cast<unsigned long long>(swaps.swaps), static_cast<unsigned long long>(swaps.presented),
                     static_cast<unsigned long long>(swaps.dropped), static_cast<unsigned long long>(swaps.failed_attempts));
    if (machine.config().perf) std::printf("%s", perf().report().c_str());
    // A diagnostic stop (--break, the --instr-log limit) ends the run here;
    // the in-memory logs are written exactly as the headless path writes them.
    if (!machine.config().trace_file.empty() && !machine.trace_history().empty()) {
        std::ofstream out(machine.config().trace_file, std::ios::binary);
        for (const auto& line : machine.trace_history()) out << line << "\n";
        std::fprintf(stderr, "oldbox: wrote %s (%zu trace lines)\n",
                     machine.config().trace_file.c_str(), machine.trace_history().size());
    }
    if (!machine.config().instr_log_path.empty() && !machine.instr_history().empty()) {
        std::ofstream out(machine.config().instr_log_path, std::ios::binary);
        for (const auto& line : machine.instr_history()) out << line << "\n";
        std::fprintf(stderr, "oldbox: wrote %s (%zu instructions)\n",
                     machine.config().instr_log_path.c_str(), machine.instr_history().size());
    }
    if (st.audio) SDL_DestroyAudioStream(st.audio);
    st.hud_text.shutdown();
    if (st.texture) SDL_DestroyTexture(st.texture);
    if (st.renderer) SDL_DestroyRenderer(st.renderer);
    if (st.window) SDL_DestroyWindow(st.window);
    SDL_Quit();
    return 0;
}
}
#else
namespace oldbox { int run_sdl_frontend(Machine&) { return 1; } }
#endif
