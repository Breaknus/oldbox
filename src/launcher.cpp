// OldBox library / launcher.  The launcher runs when oldbox is started
// without command-line arguments and builds the emulator command line from
// the game database, scans and dump folder.
#include "launcher.hpp"

#include "disk_inspect.hpp"
#include "game_library.hpp"
#include "hdd_format.hpp"
#include "hotkey.hpp"
#include "icon_rgba.inc"
#include "launch_plan.hpp"
#include "scan_process.hpp"
#include "ui_scroll.hpp"
#include "ui_text.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace oldbox {
namespace {

namespace fs = std::filesystem;

constexpr float kWidth = 1280.0f;
constexpr float kHeight = 720.0f;
constexpr float kLibraryZoomMin = 0.65f;
constexpr float kLibraryZoomMax = 1.75f;

struct ThemeColors {
    SDL_Color text{}, muted{}, faint{};
    SDL_Color accent{}, accent_dark{}, dark_text{};
    SDL_Color panel{}, panel_light{}, border{};
    SDL_Color success{}, warning{}, error{}, info{};
    SDL_Color background_top{}, background_bottom{};
    SDL_Color header_bar{};
    SDL_Color image_well_top{}, image_well_bottom{};
    SDL_Color field_top{}, field_bottom{}, field_hover_border{};
    SDL_Color command_fill{};
    SDL_Color primary_top{}, primary_bottom{};
    SDL_Color primary_hover_top{}, primary_hover_bottom{};
    SDL_Color primary_border{}, primary_hover_border{};
    SDL_Color primary_disabled_top{}, primary_disabled_bottom{}, primary_disabled_border{};
    SDL_Color secondary_fill{}, secondary_hover_fill{}, secondary_disabled_fill{};
    SDL_Color secondary_border_disabled{};
    SDL_Color quiet_fill{}, quiet_hover_fill{};
    SDL_Color chip_on_fill{};
    SDL_Color row_selected{}, row_normal{}, row_marked{};
    SDL_Color logo_top{}, logo_bottom{};
    SDL_Color logo_button_top{}, logo_button_bottom{};
    SDL_Color logo_base_top{}, logo_base_bottom{};
    SDL_Color toast_fill{}, toast_fill_bottom{};
    bool neon = false;
};

ThemeColors gTheme;

const SDL_Color& kText = gTheme.text;
const SDL_Color& kMuted = gTheme.muted;
const SDL_Color& kFaint = gTheme.faint;
const SDL_Color& kAccent = gTheme.accent;
const SDL_Color& kAccentDark = gTheme.accent_dark;
const SDL_Color& kPanel = gTheme.panel;
const SDL_Color& kPanelLight = gTheme.panel_light;
const SDL_Color& kBorder = gTheme.border;
const SDL_Color& kGreen = gTheme.success;
const SDL_Color& kAmber = gTheme.warning;
const SDL_Color& kRed = gTheme.error;
const SDL_Color& kBlue = gTheme.info;
const SDL_Color& kDarkText = gTheme.dark_text;

struct Rect {
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
    [[nodiscard]] bool contains(float px, float py) const {
        return px >= x && py >= y && px <= x + w && py <= y + h;
    }
    [[nodiscard]] Rect inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
};

enum class Screen { Library, Game, Import };
enum FieldId {
    FIELD_TITLE = 0,
    FIELD_YEAR,
    FIELD_PLATFORM,
    FIELD_PUBLISHER,
    FIELD_DEVELOPER,
    FIELD_GENRE,
    FIELD_INSTALL,
    FIELD_SBIRQ,
    FIELD_DESCRIPTION,
    FIELD_SEARCH,
    FIELD_FB_PATH,
    FIELD_HDD_NAME,
};

enum class BrowseMode { Image, Dumps, Folder };

struct ActiveText {
    std::string* text = nullptr;
    std::size_t caret = 0;
    bool multiline = false;
    bool numeric = false;
    bool path_mode = false;
};

struct Hotspot {
    Rect rect;
    std::string action;
    int index = -1;
};

struct TextureEntry {
    SDL_Texture* texture = nullptr;
    int width = 0;
    int height = 0;
    bool failed = false;
};

struct ImportScanSlot {
    std::string label;
    std::string existing_rel;
    bool existing_cleared = false;
    std::string source_path;
    std::optional<Image> processed;
    SDL_Texture* preview = nullptr;
    bool preview_owned = false;
    float angle = 0.0f;
    bool clipped = false;
    bool restored = false;
    bool has_info = false;
};

// Image-picker field codes.  0..2 are cover/back/primary disc; 100 appends a
// new disc scan, 200+i replaces extra disc scan i.
constexpr int kPickAddDisc = 100;
constexpr int kPickExtraDiscBase = 200;
constexpr int kMaxExtraDiscs = 9;

struct ImportForm {
    std::string title, year, publisher, developer, genre, platform, install_mb, sb_irq, description;
    std::string description_source = "manual";
    bool req_dos = false;
    bool req_win95 = false;
    bool requires_hdd = false;
    ImportScanSlot scans[3];
    std::vector<ImportScanSlot> extra_discs;
    std::vector<DumpFileSet> new_dumps;
    std::vector<std::string> search_dirs;
};

struct FbEntry {
    std::string name;
    bool directory = false;
    std::string path;
};

struct FileBrowser {
    bool open = false;
    BrowseMode mode = BrowseMode::Folder;
    int image_field = 0;
    std::string dir;
    std::string path_edit;
    std::vector<FbEntry> entries;
    int selected = -1;
    int scroll = 0;
    std::set<std::string> multi;
    std::string error;
    std::string title;
    Rect list_rect;
    // Scrollbar track while the browser is drawn; a press on it jumps there
    // and holding the button drags the thumb.
    Rect scroll_track;
    bool scroll_drag = false;
};

struct App {
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    ui::TextRenderer text;
    std::string assets_dir;
    std::string exe_path;
    std::string library_path;
    std::string settings_path;
    std::string bios_path;
    std::string vga_bios_path;
    std::string cmos_path;
    Library library;
    LauncherSettings settings;
    std::vector<DiskAsset> hdds;
    std::vector<DiskAsset> floppies;
    std::map<std::string, FoundDump> found;
    std::unordered_map<std::string, TextureEntry> textures;
    Screen screen = Screen::Library;
    bool running = true;
    bool launch_requested = false;
    std::vector<Hotspot> hotspots;
    float mouse_x = 0.0f, mouse_y = 0.0f;

    std::string search;
    std::vector<int> visible_games;
    int selected_game = -1;
    int grid_cols = 5;
    float grid_zoom = 1.0f;
    float grid_offset = 0.0f;
    float grid_scroll = 0.0f, grid_max_scroll = 0.0f;
    Rect grid_rect;
    bool cd_only = false;

    int primary_dump = -1;
    int secondary_dump = -1;
    int disc_scan_index = 0;
    bool gallery_overlay = false;
    int gallery_index = 0;
    // The scan viewer is generic: the opener provides the image list
    // (assets-relative paths), per-image captions and the window title.
    // Extra scans use game.gallery; the cover/disc/back trio builds its own.
    std::vector<std::string> gallery_list;
    std::vector<std::string> gallery_captions;
    std::string gallery_title;
    // The cover/disc/back list of the current game card, rebuilt each frame;
    // the "scan_open" hotspots carry indices into it.
    std::vector<std::string> scan_trio;
    std::vector<std::string> scan_trio_captions;
    bool theme_overlay = false;
    // The Settings overlay is the single place for theme, emulator defaults
    // and the HUD hotkey.  hud_key_capture waits for the next key combination.
    bool settings_overlay = false;
    bool hud_key_capture = false;
    // "Create empty HDD" dialog state: chosen size in MB, file-name field and
    // the slider geometry while it is drawn (a press on the track jumps there
    // and holding the button drags the knob, like the file-browser scrollbar).
    bool hdd_create_overlay = false;
    int hdd_create_mb = 512;
    std::string hdd_create_name;
    Rect hdd_slider_track;
    bool hdd_slider_drag = false;
    // Hover highlights belong to the topmost layer of the frame: while the
    // file browser modal or an overlay covers the screen, widgets below must
    // not react to the pointer (the modal blocker already swallows clicks).
    bool ui_hover = true;
    int hdd_choice = -1;
    int floppy_choice = -1;
    float game_desc_scroll = 0.0f, game_desc_max_scroll = 0.0f;
    float game_dump_scroll = 0.0f, game_dump_max_scroll = 0.0f;
    Rect game_desc_rect, game_dump_rect;
    LaunchPlan plan;

    ImportForm form;
    bool import_edit = false;
    int editing_game = -1;
    std::string import_status;
    float import_desc_scroll = 0.0f, import_desc_max_scroll = 0.0f;
    float import_dump_scroll = 0.0f, import_dump_max_scroll = 0.0f;
    Rect import_desc_rect, import_dump_rect;
    Rect import_dump_panel_rect;

    FileBrowser fb;
    std::vector<std::string> fb_drives;
    ActiveText active;

    std::string toast;
    double toast_until = 0.0;
    bool toast_error = false;
    std::string last_browse_dir;

    // Development hooks (environment variables) for reproducible UI
    // screenshots without a human at the keyboard.  They are inert when the
    // variables are not set.
    std::string shot_path;
    int shot_frames = 0;
    int frame_count = 0;
    std::vector<std::string> script;
    std::size_t script_pos = 0;
    int script_wait = 0;
};

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------
double now_seconds() { return static_cast<double>(SDL_GetTicks()) / 1000.0; }

SDL_FColor to_fcolor(SDL_Color c) {
    return {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
}

SDL_Color with_alpha(SDL_Color c, Uint8 a) { return {c.r, c.g, c.b, a}; }

SDL_Color mix_color(SDL_Color a, SDL_Color b, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return {Uint8(a.r + (b.r - a.r) * t), Uint8(a.g + (b.g - a.g) * t), Uint8(a.b + (b.b - a.b) * t),
            Uint8(a.a + (b.a - a.a) * t)};
}

struct ThemeSpec {
    const char* id;
    const char* name;
    const char* description;
    SDL_Color background_top, background_bottom;
    SDL_Color panel, panel_light, border;
    SDL_Color text, muted, faint;
    SDL_Color accent, accent_dark, dark_text;
    bool neon;
};

struct ThemeDefinition {
    std::string id;
    std::string name;
    std::string description;
    ThemeColors colors;
};

ThemeColors make_theme_colors(const ThemeSpec& s) {
    ThemeColors t;
    t.text = s.text;
    t.muted = s.muted;
    t.faint = s.faint;
    t.accent = s.accent;
    t.accent_dark = s.accent_dark;
    t.dark_text = s.dark_text;
    t.panel = s.panel;
    t.panel_light = s.panel_light;
    t.border = s.border;
    t.success = {102, 214, 158, 255};
    t.warning = {240, 196, 107, 255};
    t.error = {255, 112, 112, 255};
    t.info = {104, 174, 234, 255};
    t.background_top = s.background_top;
    t.background_bottom = s.background_bottom;
    t.header_bar = with_alpha(mix_color(s.panel, s.background_bottom, 0.45f), 235);
    t.image_well_top = mix_color(s.background_top, SDL_Color{0, 0, 0, 255}, 0.35f);
    t.image_well_bottom = mix_color(s.background_bottom, s.panel, 0.25f);
    t.field_top = mix_color(s.panel, s.background_top, 0.35f);
    t.field_bottom = s.panel;
    t.field_hover_border = mix_color(s.border, s.accent_dark, 0.55f);
    t.command_fill = mix_color(s.background_bottom, s.panel, 0.20f);
    t.primary_top = mix_color(s.accent, SDL_Color{255, 255, 255, 255}, 0.10f);
    t.primary_bottom = mix_color(s.accent, s.background_bottom, 0.28f);
    t.primary_hover_top = mix_color(s.accent, SDL_Color{255, 255, 255, 255}, 0.28f);
    t.primary_hover_bottom = mix_color(s.accent, s.background_bottom, 0.16f);
    t.primary_border = mix_color(s.accent, SDL_Color{255, 255, 255, 255}, 0.55f);
    t.primary_hover_border = mix_color(s.accent, SDL_Color{255, 255, 255, 255}, 0.75f);
    t.primary_disabled_top = mix_color(s.panel, s.border, 0.35f);
    t.primary_disabled_bottom = mix_color(s.background_top, s.panel, 0.50f);
    t.primary_disabled_border = mix_color(s.border, s.panel, 0.50f);
    t.secondary_fill = with_alpha(mix_color(s.panel, s.background_top, 0.25f), 245);
    t.secondary_hover_fill = with_alpha(mix_color(s.panel_light, s.accent, 0.15f), 250);
    t.secondary_disabled_fill = with_alpha(mix_color(s.background_top, s.panel, 0.30f), 200);
    t.secondary_border_disabled = mix_color(s.border, s.background_bottom, 0.50f);
    t.quiet_fill = with_alpha(mix_color(s.panel, s.background_bottom, 0.35f), 235);
    t.quiet_hover_fill = with_alpha(mix_color(s.panel_light, s.background_top, 0.20f), 245);
    t.chip_on_fill = mix_color(s.accent_dark, s.panel, 0.35f);
    t.row_selected = with_alpha(mix_color(s.panel_light, s.accent, 0.18f), 245);
    t.row_normal = with_alpha(mix_color(s.panel, s.background_bottom, 0.25f), 220);
    t.row_marked = with_alpha(mix_color(s.panel_light, s.accent_dark, 0.45f), 235);
    t.logo_top = mix_color(s.muted, s.text, 0.20f);
    t.logo_bottom = mix_color(s.accent_dark, s.background_top, 0.15f);
    t.logo_button_top = mix_color(t.logo_top, s.background_top, 0.15f);
    t.logo_button_bottom = mix_color(t.logo_bottom, s.background_top, 0.15f);
    t.logo_base_top = mix_color(t.logo_top, s.text, 0.10f);
    t.logo_base_bottom = mix_color(t.logo_bottom, s.background_top, 0.15f);
    t.toast_fill = with_alpha(mix_color(s.panel_light, s.background_bottom, 0.30f), 250);
    t.toast_fill_bottom = with_alpha(mix_color(s.panel, s.background_bottom, 0.40f), 250);
    t.neon = s.neon;
    return t;
}

std::vector<ThemeDefinition> build_theme_definitions() {
    const ThemeSpec specs[] = {
        {"blue-steel", "Синяя сталь", "Холодная сине-стальная палитра",
         {9, 17, 31, 255}, {3, 6, 12, 255}, {14, 23, 38, 245}, {22, 34, 54, 245},
         {38, 57, 84, 255}, {231, 238, 247, 255}, {140, 158, 182, 255}, {96, 112, 134, 255},
         {122, 200, 255, 255}, {58, 112, 168, 255}, {8, 16, 28, 255}, false},
        {"emerald-terminal", "Изумрудный терминал", "Зелёный люминофор на тёмном фоне",
         {5, 18, 14, 255}, {1, 7, 5, 255}, {10, 27, 21, 245}, {16, 40, 31, 245},
         {28, 65, 50, 255}, {223, 246, 235, 255}, {128, 172, 151, 255}, {85, 118, 103, 255},
         {112, 242, 173, 255}, {38, 126, 86, 255}, {3, 18, 11, 255}, false},
        {"ultraviolet", "Ультрафиолет", "Фиолетовые панели и лавандовый акцент",
         {12, 7, 26, 255}, {4, 2, 10, 255}, {19, 12, 38, 245}, {29, 19, 57, 245},
         {53, 36, 96, 255}, {236, 229, 250, 255}, {158, 143, 193, 255}, {107, 93, 142, 255},
         {205, 158, 255, 255}, {103, 73, 177, 255}, {14, 7, 30, 255}, false},
        {"ice-horizon", "Ледяной горизонт", "Полярный циан и глубокий синий",
         {4, 16, 26, 255}, {1, 5, 10, 255}, {9, 25, 37, 245}, {15, 39, 55, 245},
         {30, 70, 93, 255}, {229, 247, 253, 255}, {132, 168, 184, 255}, {86, 116, 132, 255},
         {143, 233, 255, 255}, {42, 119, 145, 255}, {3, 14, 21, 255}, false},
        {"neon-punk-blade-runner", "Стиль неон панк Бегущий по Лезвию",
         "Неоновая ночь: маджента, циан и фиолетовый туман",
         {18, 6, 32, 255}, {3, 0, 8, 255}, {20, 9, 33, 245}, {32, 14, 53, 245},
         {74, 29, 95, 255}, {247, 239, 255, 255}, {181, 146, 207, 255}, {119, 85, 150, 255},
         {255, 61, 172, 255}, {0, 191, 216, 255}, {18, 2, 22, 255}, true},
    };
    std::vector<ThemeDefinition> out;
    for (const ThemeSpec& spec : specs) {
        ThemeDefinition definition;
        definition.id = spec.id;
        definition.name = spec.name;
        definition.description = spec.description;
        definition.colors = make_theme_colors(spec);
        out.push_back(std::move(definition));
    }
    return out;
}

const std::vector<ThemeDefinition>& theme_definitions() {
    static const std::vector<ThemeDefinition> definitions = build_theme_definitions();
    return definitions;
}

std::string gThemeId;

bool apply_theme(const std::string& id) {
    for (const ThemeDefinition& definition : theme_definitions()) {
        if (definition.id != id) continue;
        gTheme = definition.colors;
        gThemeId = id;
        return true;
    }
    return false;
}

std::string default_theme_id() { return theme_definitions().front().id; }

int current_theme_index() {
    const std::vector<ThemeDefinition>& definitions = theme_definitions();
    for (std::size_t i = 0; i < definitions.size(); ++i)
        if (definitions[i].id == gThemeId) return int(i);
    return 0;
}

std::string lower_ascii(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string lower_text(const std::string& text) {
    std::string out;
    for (std::uint32_t cp : ui::decode_utf8(text)) {
        if (cp >= 'A' && cp <= 'Z') cp += 32;
        else if (cp >= 0x0410 && cp <= 0x042F) cp += 32;
        else if (cp == 0x0401) cp = 0x0451;
        out += ui::encode_utf8(cp);
    }
    return out;
}

std::string upper_text(const std::string& text) {
    std::string out;
    for (std::uint32_t cp : ui::decode_utf8(text)) {
        if (cp >= 'a' && cp <= 'z') cp -= 32;
        else if (cp >= 0x0430 && cp <= 0x044F) cp -= 32;
        else if (cp == 0x0451) cp = 0x0401;
        out += ui::encode_utf8(cp);
    }
    return out;
}

std::string trim_text(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

bool contains_cyrillic(const std::string& text) {
    for (unsigned char c : text)
        if (c >= 0x80) return true;
    return false;
}

std::string extension_lower(const std::string& path) {
    std::string ext = fs::path(path).extension().string();
    return lower_ascii(ext);
}

bool exists_path(const std::string& path) {
    std::error_code ec;
    return !path.empty() && fs::exists(path, ec);
}
bool is_directory(const std::string& path) {
    std::error_code ec;
    return fs::is_directory(path, ec);
}

std::string absolute_path(const std::string& path) {
    std::error_code ec;
    fs::path p = fs::weakly_canonical(path, ec);
    if (ec) p = fs::absolute(path, ec);
    return p.string();
}

std::string basename_of(const std::string& path) { return fs::path(path).filename().string(); }

std::string format_mb(std::uint64_t mb) {
    if (mb >= 1024) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.1f ГБ", double(mb) / 1024.0);
        return buf;
    }
    return std::to_string(mb) + " МБ";
}

std::string join_strings(const std::vector<std::string>& items, const std::string& sep) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i) out += sep;
        out += items[i];
    }
    return out;
}

std::string os_label(const GameRecord& game) {
    std::vector<std::string> parts;
    for (const std::string& os : game.os) {
        const std::string o = lower_ascii(os);
        if (o == "dos") parts.push_back("DOS");
        else if (o == "win95" || o == "windows") parts.push_back("Windows 95");
        else parts.push_back(os);
    }
    return parts.empty() ? "не указана" : join_strings(parts, ", ");
}

bool game_needs_windows(const GameRecord& game) {
    for (const std::string& os : game.os) {
        const std::string o = lower_ascii(os);
        if (o == "win95" || o == "windows" || o == "win98" || o == "win") return true;
    }
    return false;
}
bool game_needs_dos(const GameRecord& game) {
    for (const std::string& os : game.os)
        if (lower_ascii(os) == "dos") return true;
    return false;
}

bool is_image_extension(const std::string& ext) {
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".tga" || ext == ".gif";
}
bool is_dump_extension(const std::string& ext) {
    return ext == ".iso" || ext == ".cue" || ext == ".bin" || ext == ".img" || ext == ".ima";
}

SDL_Texture* make_texture_from_image(App& app, const Image& image) {
    if (image.empty() || !app.renderer) return nullptr;
    SDL_Texture* texture = SDL_CreateTexture(app.renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC,
                                             image.width, image.height);
    if (!texture) return nullptr;
    if (!SDL_UpdateTexture(texture, nullptr, image.rgba.data(), image.width * 4)) {
        SDL_DestroyTexture(texture);
        return nullptr;
    }
    SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
    return texture;
}

SDL_Texture* texture_for(App& app, const std::string& relative_path) {
    if (relative_path.empty()) return nullptr;
    auto found = app.textures.find(relative_path);
    if (found != app.textures.end()) return found->second.texture;
    TextureEntry entry;
    const std::string path = fs::path(relative_path).is_absolute()
                                 ? relative_path
                                 : (fs::path(app.assets_dir) / relative_path).string();
    std::string error;
    std::optional<Image> image = load_image_file(path, &error);
    if (!image) {
        entry.failed = true;
    } else {
        entry.texture = make_texture_from_image(app, *image);
        entry.width = image->width;
        entry.height = image->height;
        entry.failed = entry.texture == nullptr;
    }
    auto [it, inserted] = app.textures.emplace(relative_path, entry);
    return it->second.texture;
}

void destroy_cached_textures(App& app) {
    for (auto& [key, entry] : app.textures)
        if (entry.texture) SDL_DestroyTexture(entry.texture);
    app.textures.clear();
}

// ---------------------------------------------------------------------------
// Procedural drawing primitives
// ---------------------------------------------------------------------------
void fill_rect(SDL_Renderer* renderer, Rect r, SDL_Color color) {
    if (r.w <= 0 || r.h <= 0) return;
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
    SDL_FRect fr{r.x, r.y, r.w, r.h};
    SDL_RenderFillRect(renderer, &fr);
}

void fill_rounded(SDL_Renderer* renderer, Rect r, float radius, SDL_Color top, SDL_Color bottom) {
    if (r.w <= 0 || r.h <= 0) return;
    radius = std::clamp(radius, 0.0f, std::min(r.w, r.h) * 0.5f);
    auto make_vertex = [](float x, float y, SDL_Color c) {
        SDL_Vertex v{};
        v.position.x = x;
        v.position.y = y;
        v.color = to_fcolor(c);
        v.tex_coord.x = 0;
        v.tex_coord.y = 0;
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
            const float a = (start_deg + (end_deg - start_deg) * float(i) / float(segments)) * 3.14159265358979f / 180.0f;
            const float x = cx + std::cos(a) * radius;
            const float y = cy + std::sin(a) * radius;
            const float t = (y - r.y) / r.h;
            verts.push_back(make_vertex(x, y, mix_color(top, bottom, t)));
        }
    };
    add_arc(r.x + radius, r.y + radius, 180.0f, 270.0f);
    add_arc(r.x + r.w - radius, r.y + radius, 270.0f, 360.0f);
    add_arc(r.x + r.w - radius, r.y + r.h - radius, 0.0f, 90.0f);
    add_arc(r.x + radius, r.y + r.h - radius, 90.0f, 180.0f);
    const int perimeter = int(verts.size());
    // Centre vertex for the triangle fan.
    SDL_Vertex centre = make_vertex(r.x + r.w * 0.5f, r.y + r.h * 0.5f, mix_color(top, bottom, 0.5f));
    std::vector<SDL_Vertex> all;
    all.reserve(verts.size() + 1);
    all.push_back(centre);
    all.insert(all.end(), verts.begin(), verts.end());
    std::vector<int> indices;
    indices.reserve(perimeter * 3);
    for (int i = 0; i < perimeter; ++i) {
        indices.push_back(0);
        indices.push_back(1 + i);
        indices.push_back(1 + ((i + 1) % perimeter));
    }
    SDL_RenderGeometry(renderer, nullptr, all.data(), int(all.size()), indices.data(), int(indices.size()));
}

void fill_circle(SDL_Renderer* renderer, float cx, float cy, float radius, SDL_Color color) {
    if (radius <= 0.0f) return;
    // Rounded rectangles only need a few corner segments; large circles need
    // a proper fan to avoid angular silhouettes.
    const int segments = std::clamp(int(std::ceil(radius * 0.75f)), 24, 192);
    std::array<SDL_Vertex, 193> verts{};
    std::array<int, 192 * 3> indices{};
    verts[0].position.x = cx;
    verts[0].position.y = cy;
    verts[0].color = to_fcolor(color);
    for (int i = 0; i < segments; ++i) {
        const float angle = float(i) * 2.0f * 3.14159265358979f / float(segments);
        SDL_Vertex& v = verts[std::size_t(i) + 1];
        v.position.x = cx + std::cos(angle) * radius;
        v.position.y = cy + std::sin(angle) * radius;
        v.color = to_fcolor(color);
    }
    for (int i = 0; i < segments; ++i) {
        indices[std::size_t(i) * 3 + 0] = 0;
        indices[std::size_t(i) * 3 + 1] = 1 + i;
        indices[std::size_t(i) * 3 + 2] = 1 + ((i + 1) % segments);
    }
    SDL_RenderGeometry(renderer, nullptr, verts.data(), segments + 1, indices.data(), segments * 3);
}

void fill_panel(SDL_Renderer* renderer, Rect r, float radius, SDL_Color fill, SDL_Color border, bool shadow = true) {
    (void)radius;
    constexpr float corner = 0.0f;
    if (shadow) {
        fill_rounded(renderer, Rect{r.x, r.y + 5, r.w, r.h}, corner, {0, 0, 0, 70}, {0, 0, 0, 70});
    }
    fill_rounded(renderer, r, corner, border, border);
    fill_rounded(renderer, r.inset(1.0f), corner, fill, fill);
}

void fill_gradient(SDL_Renderer* renderer, SDL_Color top, SDL_Color bottom) {
    fill_rounded(renderer, Rect{0, 0, kWidth, kHeight}, 0.0f, top, bottom);
}

void draw_texture_fit(SDL_Renderer* renderer, SDL_Texture* texture, int tex_w, int tex_h, Rect box, Uint8 alpha = 255) {
    if (!texture || tex_w <= 0 || tex_h <= 0) return;
    const float scale = std::min(box.w / tex_w, box.h / tex_h);
    const float w = tex_w * scale, h = tex_h * scale;
    SDL_FRect dst{box.x + (box.w - w) * 0.5f, box.y + (box.h - h) * 0.5f, w, h};
    SDL_SetTextureAlphaMod(texture, alpha);
    SDL_RenderTexture(renderer, texture, nullptr, &dst);
    SDL_SetTextureAlphaMod(texture, 255);
}

// ---------------------------------------------------------------------------
// App operations
// ---------------------------------------------------------------------------
void set_toast(App& app, const std::string& text, bool error = false) {
    app.toast = text;
    app.toast_error = error;
    app.toast_until = now_seconds() + (error ? 5.0 : 3.5);
}

void select_theme(App& app, int index) {
    const std::vector<ThemeDefinition>& definitions = theme_definitions();
    if (index < 0 || index >= int(definitions.size())) return;
    const ThemeDefinition& definition = definitions[std::size_t(index)];
    app.settings.theme = definition.id;
    apply_theme(definition.id);
    save_settings(app.settings_path, app.settings);
}

void theme_step(App& app, int delta) {
    const int count = int(theme_definitions().size());
    if (count <= 0) return;
    int index = current_theme_index();
    index = (index + delta) % count;
    if (index < 0) index += count;
    select_theme(app, index);
}

void add_hotspot(App& app, Rect rect, const std::string& action, int index = -1) {
    app.hotspots.push_back(Hotspot{rect, action, index});
}

std::string* field_text(App& app, int field) {
    switch (field) {
        case FIELD_TITLE: return &app.form.title;
        case FIELD_YEAR: return &app.form.year;
        case FIELD_PLATFORM: return &app.form.platform;
        case FIELD_PUBLISHER: return &app.form.publisher;
        case FIELD_DEVELOPER: return &app.form.developer;
        case FIELD_GENRE: return &app.form.genre;
        case FIELD_INSTALL: return &app.form.install_mb;
        case FIELD_SBIRQ: return &app.form.sb_irq;
        case FIELD_DESCRIPTION: return &app.form.description;
        case FIELD_SEARCH: return &app.search;
        case FIELD_FB_PATH: return &app.fb.path_edit;
        case FIELD_HDD_NAME: return &app.hdd_create_name;
        default: return nullptr;
    }
}

bool field_multiline(int field) { return field == FIELD_DESCRIPTION; }
bool field_numeric(int field) { return field == FIELD_YEAR || field == FIELD_INSTALL || field == FIELD_SBIRQ; }

void clear_active(App& app) {
    if (app.active.text && app.window) SDL_StopTextInput(app.window);
    app.active = ActiveText{};
}

void focus_field(App& app, int field) {
    std::string* text = field_text(app, field);
    if (!text) return;
    if (app.active.text && app.window && app.active.text != text) SDL_StopTextInput(app.window);
    app.active.text = text;
    app.active.caret = text->size();
    app.active.multiline = field_multiline(field);
    app.active.numeric = field_numeric(field);
    app.active.path_mode = field == FIELD_FB_PATH;
    if (app.window) SDL_StartTextInput(app.window);
}

std::vector<const FoundDump*> found_for_game(App& app, const GameRecord& game) {
    std::vector<const FoundDump*> out;
    out.reserve(game.dumps.size());
    for (const DumpRecord& dump : game.dumps) {
        auto it = app.found.find(dump.fingerprint);
        out.push_back(it == app.found.end() ? nullptr : &it->second);
    }
    return out;
}

int first_found_dump(const GameRecord& game, const std::vector<const FoundDump*>& found) {
    for (int i = 0; i < int(game.dumps.size()) && i < int(found.size()); ++i)
        if (found[std::size_t(i)]) return i;
    return -1;
}

bool floppy_has_cd_drivers(const DiskAsset& floppy) {
    for (const std::string& name : floppy.root_entries) {
        if (name == "MSCDEX.EXE" || name == "QCDROM.SYS" || name == "SHSUCDX.COM" || name == "CDROM.SYS" ||
            name == "OAKCDROM.SYS" || name == "VIDECDD.SYS" || name == "GCDROM.SYS" || name == "IDECD.SYS")
            return true;
    }
    return false;
}

bool is_boot_floppy_candidate(const DiskAsset& floppy) {
    if (!floppy.recognized) return floppy.bootable;
    return floppy.has_dos || floppy.has_freedos || floppy.has_windows;
}

std::vector<int> boot_candidates(App& app) {
    std::vector<int> out;
    for (int i = 0; i < int(app.floppies.size()); ++i)
        if (is_boot_floppy_candidate(app.floppies[std::size_t(i)])) out.push_back(i);
    return out;
}

int choose_boot_floppy(App& app, bool prefer_cd) {
    int fallback = -1;
    for (int i = 0; i < int(app.floppies.size()); ++i) {
        const DiskAsset& f = app.floppies[std::size_t(i)];
        if (!is_boot_floppy_candidate(f)) continue;
        if (prefer_cd) {
            if (floppy_has_cd_drivers(f)) return i;
        }
        if (fallback < 0) fallback = i;
    }
    return fallback;
}

bool hdd_has_any_dos(const DiskAsset* hdd) {
    return hdd && (hdd->has_dos || hdd->has_freedos || hdd->has_windows);
}

void configure_game_targets(App& app, int game_index) {
    app.primary_dump = -1;
    app.secondary_dump = -1;
    app.disc_scan_index = 0;
    app.hdd_choice = -1;
    app.floppy_choice = -1;
    if (game_index < 0 || game_index >= int(app.library.games.size())) return;
    const GameRecord& game = app.library.games[std::size_t(game_index)];
    const std::vector<const FoundDump*> found = found_for_game(app, game);
    app.primary_dump = first_found_dump(game, found);
    if (app.primary_dump < 0 && !game.dumps.empty()) app.primary_dump = 0;
    const bool primary_is_cd = app.primary_dump >= 0 && app.primary_dump < int(game.dumps.size()) &&
                               game.dumps[std::size_t(app.primary_dump)].media == "cd";
    const bool primary_is_floppy = app.primary_dump >= 0 && app.primary_dump < int(game.dumps.size()) &&
                                   game.dumps[std::size_t(app.primary_dump)].media == "floppy";
    if (primary_is_floppy) {
        for (int i = 0; i < int(game.dumps.size()) && i < int(found.size()); ++i) {
            if (i != app.primary_dump && found[std::size_t(i)] && game.dumps[std::size_t(i)].media == "floppy") {
                app.secondary_dump = i;
                break;
            }
        }
    }
    if (app.primary_dump >= 0 && app.primary_dump < int(game.discs.size()))
        app.disc_scan_index = app.primary_dump;
    const bool needs_windows = game_needs_windows(game);
    const bool needs_dos = game_needs_dos(game);
    auto pick_hdd = [&](bool windows_only) {
        for (int i = 0; i < int(app.hdds.size()); ++i) {
            const DiskAsset& hdd = app.hdds[std::size_t(i)];
            if (!hdd.recognized) continue;
            if (windows_only && !hdd.has_windows) continue;
            if (!windows_only && !hdd_has_any_dos(&hdd)) continue;
            const Compatibility c = evaluate_hdd_for_game(game, &hdd, false);
            if (c.verdict != TargetVerdict::Error) return i;
        }
        return -1;
    };
    auto pick_data_hdd = [&]() {
        for (int i = 0; i < int(app.hdds.size()); ++i) {
            const DiskAsset& hdd = app.hdds[std::size_t(i)];
            if (!hdd.recognized) continue;
            if (game.install_mb > 0 && hdd.free_mb < std::uint64_t(game.install_mb)) continue;
            return i;
        }
        return -1;
    };
    if (needs_windows) {
        app.hdd_choice = pick_hdd(true);
        if (app.hdd_choice < 0) app.hdd_choice = pick_data_hdd();
    } else if (needs_dos) {
        if (game.requires_hdd) {
            app.hdd_choice = pick_hdd(false);
            if (app.hdd_choice < 0) app.hdd_choice = pick_data_hdd();
            if (app.hdd_choice >= 0 && !hdd_has_any_dos(&app.hdds[std::size_t(app.hdd_choice)])) {
                app.floppy_choice = choose_boot_floppy(app, primary_is_cd);
            }
        } else if (primary_is_cd) {
            app.hdd_choice = -1;
            app.floppy_choice = choose_boot_floppy(app, true);
            if (app.floppy_choice < 0) {
                app.hdd_choice = pick_hdd(false);
                if (app.hdd_choice < 0) app.hdd_choice = pick_data_hdd();
            }
        } else if (primary_is_floppy) {
            const bool bootable = app.primary_dump >= 0 && app.primary_dump < int(game.dumps.size()) &&
                                  game.dumps[std::size_t(app.primary_dump)].bootable;
            if (!bootable) app.floppy_choice = choose_boot_floppy(app, false);
            app.hdd_choice = game.requires_hdd ? pick_data_hdd() : -1;
        } else {
            app.hdd_choice = game.requires_hdd ? pick_data_hdd() : -1;
            app.floppy_choice = choose_boot_floppy(app, true);
        }
    } else {
        app.hdd_choice = game.requires_hdd ? pick_hdd(false) : -1;
        if (game.requires_hdd && app.hdd_choice < 0) app.hdd_choice = pick_data_hdd();
        app.floppy_choice = game.requires_hdd && app.hdd_choice >= 0 &&
                                    !hdd_has_any_dos(&app.hdds[std::size_t(app.hdd_choice)])
                                ? choose_boot_floppy(app, primary_is_cd)
                                : -1;
    }
    if (app.floppy_choice < 0 && primary_is_cd && needs_dos && !app.settings.last_floppy.empty()) {
        // Nothing to restore: the automatic choice above is intentional.
    }
    app.game_desc_scroll = 0.0f;
    app.game_dump_scroll = 0.0f;
}

void select_primary_dump(App& app, int index) {
    app.primary_dump = index;
    app.secondary_dump = -1;
    if (app.selected_game < 0 || app.selected_game >= int(app.library.games.size())) return;
    const GameRecord& game = app.library.games[std::size_t(app.selected_game)];
    const std::vector<const FoundDump*> found = found_for_game(app, game);
    if (index >= 0 && index < int(game.dumps.size()) && game.dumps[std::size_t(index)].media == "floppy") {
        for (int i = 0; i < int(game.dumps.size()) && i < int(found.size()); ++i) {
            if (i != index && found[std::size_t(i)] && game.dumps[std::size_t(i)].media == "floppy") {
                app.secondary_dump = i;
                break;
            }
        }
    }
    if (index >= 0 && index < int(game.discs.size())) app.disc_scan_index = index;
}

LaunchPlan plan_for_game(App& app, const GameRecord& game) {
    LaunchContext context;
    context.game = &game;
    context.hdd = app.hdd_choice >= 0 && app.hdd_choice < int(app.hdds.size()) ? &app.hdds[std::size_t(app.hdd_choice)]
                                                                                : nullptr;
    context.boot_floppy = app.floppy_choice >= 0 && app.floppy_choice < int(app.floppies.size())
                              ? &app.floppies[std::size_t(app.floppy_choice)]
                              : nullptr;
    context.found = found_for_game(app, game);
    context.primary_dump = app.primary_dump;
    context.secondary_dump = app.secondary_dump;
    context.executable = app.exe_path;
    context.bios_path = app.bios_path;
    context.vga_bios_path = app.vga_bios_path;
    context.cmos_image_path = app.cmos_path;
    context.cpu = app.settings.cpu;
    context.sched_mhz = app.settings.sched_mhz;
    context.memory_mb = app.settings.memory_mb;
    context.hud_key = app.settings.hud_key;
    context.audio_enabled = app.settings.audio_enabled;
    context.voodoo_enabled = app.settings.voodoo_enabled;
    context.voodoo_threads = app.settings.voodoo_threads;
    context.perf_enabled = app.settings.perf_counters;
    return make_launch_plan(context);
}

void scan_dumps(App& app, bool show_loading);

void open_game(App& app, int index) {
    if (index < 0 || index >= int(app.library.games.size())) return;
    clear_active(app);
    app.selected_game = index;
    app.gallery_overlay = false;
    app.gallery_index = 0;
    app.gallery_list.clear();
    app.gallery_captions.clear();
    app.gallery_title.clear();
    app.theme_overlay = false;
    app.settings_overlay = false;
    app.hud_key_capture = false;
    configure_game_targets(app, index);
    app.screen = Screen::Game;
}

// Opens the scan viewer over an arbitrary image list (assets-relative
// paths).  `title` is the overlay header, `captions` (when non-empty)
// annotates the page counter line.
void open_scan_viewer(App& app, std::vector<std::string> paths, std::vector<std::string> captions,
                      std::string title, int index) {
    if (paths.empty()) return;
    app.gallery_overlay = true;
    app.gallery_list = std::move(paths);
    app.gallery_captions = std::move(captions);
    app.gallery_title = std::move(title);
    app.gallery_index = std::clamp(index, 0, int(app.gallery_list.size()) - 1);
    clear_active(app);
}

void open_gallery(App& app, int index) {
    if (app.selected_game < 0 || app.selected_game >= int(app.library.games.size())) return;
    const GameRecord& game = app.library.games[std::size_t(app.selected_game)];
    if (game.gallery.empty()) return;
    std::vector<std::string> captions(game.gallery.size());
    for (std::size_t i = 0; i < captions.size(); ++i) captions[i] = "Скан " + std::to_string(i + 1);
    open_scan_viewer(app, game.gallery, std::move(captions), game.title + " — дополнительные сканы", index);
}

void gallery_step(App& app, int delta) {
    if (!app.gallery_overlay) return;
    const int count = int(app.gallery_list.size());
    if (count == 0) {
        app.gallery_overlay = false;
        return;
    }
    if (count == 1) return;
    app.gallery_index = (app.gallery_index + delta) % count;
    if (app.gallery_index < 0) app.gallery_index += count;
}

int scan_trio_index(const App& app, const std::string& path) {
    for (int i = 0; i < int(app.scan_trio.size()); ++i)
        if (app.scan_trio[std::size_t(i)] == path) return i;
    return -1;
}

void initialize_scan_slots(App& app) {
    static const char* labels[3] = {"Обложка", "Задняя обложка", "Диск"};
    for (ImportScanSlot& slot : app.form.extra_discs) {
        if (slot.preview_owned && slot.preview) {
            SDL_DestroyTexture(slot.preview);
            slot.preview = nullptr;
            slot.preview_owned = false;
        }
    }
    app.form.extra_discs.clear();
    for (int i = 0; i < 3; ++i) {
        if (app.form.scans[i].preview_owned && app.form.scans[i].preview) {
            SDL_DestroyTexture(app.form.scans[i].preview);
            app.form.scans[i].preview = nullptr;
            app.form.scans[i].preview_owned = false;
        }
        app.form.scans[i] = ImportScanSlot{};
        app.form.scans[i].label = labels[i];
    }
}

void reset_import_form(App& app) {
    initialize_scan_slots(app);
    app.form = ImportForm{};
    initialize_scan_slots(app);
    app.import_status.clear();
    app.import_desc_scroll = 0.0f;
    app.import_dump_scroll = 0.0f;
}

void open_import_new(App& app) {
    clear_active(app);
    reset_import_form(app);
    app.import_edit = false;
    app.editing_game = -1;
    app.screen = Screen::Import;
    app.import_status = "Выберите сканы и добавьте образы игры";
}

void open_import_edit(App& app, int game_index) {
    if (game_index < 0 || game_index >= int(app.library.games.size())) return;
    clear_active(app);
    reset_import_form(app);
    const GameRecord& game = app.library.games[std::size_t(game_index)];
    app.import_edit = true;
    app.editing_game = game_index;
    app.form.title = game.title;
    app.form.year = game.year > 0 ? std::to_string(game.year) : "";
    app.form.publisher = game.publisher;
    app.form.developer = game.developer;
    app.form.genre = game.genre;
    app.form.platform = game.platform;
    app.form.install_mb = game.install_mb > 0 ? std::to_string(game.install_mb) : "";
    app.form.sb_irq = game.sb_irq > 0 ? std::to_string(game.sb_irq) : "";
    app.form.description = game.description;
    app.form.description_source = game.description_source.empty() ? "manual" : game.description_source;
    for (const std::string& os : game.os) {
        const std::string o = lower_ascii(os);
        if (o == "dos") app.form.req_dos = true;
        if (o == "win95" || o == "windows") app.form.req_win95 = true;
    }
    app.form.requires_hdd = game.requires_hdd;
    app.form.scans[0].existing_rel = game.cover;
    app.form.scans[1].existing_rel = game.back;
    std::string primary_disc = game.disc;
    if (!game.discs.empty()) {
        primary_disc = game.discs.front().path;
        if (!game.discs.front().label.empty()) app.form.scans[2].label = game.discs.front().label;
    }
    app.form.scans[2].existing_rel = primary_disc;
    for (std::size_t i = 1; i < game.discs.size(); ++i) {
        ImportScanSlot slot;
        slot.label = game.discs[i].label.empty() ? "Диск " + std::to_string(i + 1) : game.discs[i].label;
        slot.existing_rel = game.discs[i].path;
        app.form.extra_discs.push_back(std::move(slot));
    }
    app.screen = Screen::Import;
    app.import_status = "Изменение записи: " + game.title;
}

std::vector<std::string> logical_drives() {
    std::vector<std::string> out;
#ifdef _WIN32
    const DWORD mask = GetLogicalDrives();
    for (char letter = 'A'; letter <= 'Z'; ++letter) {
        if (mask & (DWORD(1) << (letter - 'A'))) {
            std::string drive = std::string(1, letter) + ":\\";
            out.push_back(drive);
        }
    }
#else
    out.push_back("/");
#endif
    return out;
}

void refresh_browser_entries(App& app) {
    app.fb.entries.clear();
    app.fb.selected = -1;
    app.fb.scroll = 0;
    app.fb.error.clear();
    std::error_code ec;
    if (app.fb.dir.empty() || !fs::is_directory(app.fb.dir, ec)) {
        app.fb.error = "Папка недоступна: " + app.fb.dir;
        return;
    }
    std::vector<FbEntry> dirs, files;
    for (const auto& entry : fs::directory_iterator(app.fb.dir, fs::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        const std::string name = entry.path().filename().string();
        if (name.empty() || name[0] == '.') continue;
        std::error_code type_ec;
        FbEntry item;
        item.name = name;
        item.path = entry.path().string();
        if (entry.is_directory(type_ec)) {
            item.directory = true;
            dirs.push_back(std::move(item));
        } else if (app.fb.mode != BrowseMode::Folder && entry.is_regular_file(type_ec)) {
            const std::string ext = extension_lower(item.path);
            if (app.fb.mode == BrowseMode::Image && !is_image_extension(ext)) continue;
            if (app.fb.mode == BrowseMode::Dumps && !is_dump_extension(ext)) continue;
            files.push_back(std::move(item));
        }
    }
    auto comparator = [](const FbEntry& a, const FbEntry& b) { return lower_text(a.name) < lower_text(b.name); };
    std::sort(dirs.begin(), dirs.end(), comparator);
    std::sort(files.begin(), files.end(), comparator);
    app.fb.entries = std::move(dirs);
    app.fb.entries.insert(app.fb.entries.end(), files.begin(), files.end());
}

void open_file_browser(App& app, BrowseMode mode, int image_field, const std::string& title) {
    clear_active(app);
    app.fb.open = true;
    app.fb.mode = mode;
    app.fb.image_field = image_field;
    app.fb.title = title;
    app.fb.multi.clear();
    app.fb.selected = -1;
    app.fb.scroll = 0;
    app.fb_drives = logical_drives();
    std::string start = app.last_browse_dir;
    if (start.empty() || !is_directory(start)) start = app.assets_dir;
    if (mode == BrowseMode::Dumps && !app.settings.dump_dirs.empty() && is_directory(app.settings.dump_dirs.back()))
        start = app.settings.dump_dirs.back();
    app.fb.dir = absolute_path(start);
    app.fb.path_edit = app.fb.dir;
    refresh_browser_entries(app);
}

void browse_to(App& app, const std::string& path) {
    std::error_code ec;
    fs::path p = fs::absolute(path, ec);
    if (ec || !fs::is_directory(p, ec)) {
        app.fb.error = "Папка не найдена: " + path;
        return;
    }
    app.fb.dir = p.lexically_normal().string();
    app.fb.path_edit = app.fb.dir;
    app.last_browse_dir = app.fb.dir;
    app.fb.multi.clear();
    refresh_browser_entries(app);
}

void append_search_dirs(App& app, const std::vector<std::string>& paths) {
    for (const std::string& p : paths) {
        const std::string dir = absolute_path(fs::path(p).parent_path().string());
        if (dir.empty()) continue;
        if (std::find(app.form.search_dirs.begin(), app.form.search_dirs.end(), dir) == app.form.search_dirs.end())
            app.form.search_dirs.push_back(dir);
    }
}

void add_dumps_from_paths(App& app, const std::vector<std::string>& paths) {
    if (paths.empty()) return;
    std::string error;
    std::vector<DumpFileSet> built = build_dumps_from_paths(paths, error);
    int added = 0;
    for (DumpFileSet& set : built) {
        bool duplicate = false;
        if (app.import_edit && app.editing_game >= 0 && app.editing_game < int(app.library.games.size()))
            for (const DumpRecord& existing : app.library.games[std::size_t(app.editing_game)].dumps)
                if (existing.fingerprint == set.record.fingerprint) duplicate = true;
        for (const DumpFileSet& existing : app.form.new_dumps)
            if (existing.record.fingerprint == set.record.fingerprint) duplicate = true;
        if (!duplicate) {
            append_search_dirs(app, set.payload_paths);
            if (!set.launch_path.empty()) append_search_dirs(app, {set.launch_path});
            app.form.new_dumps.push_back(std::move(set));
            ++added;
        }
    }
    if (!error.empty() && added == 0) {
        app.import_status = "Ошибка: " + error;
        set_toast(app, error, true);
    } else if (added > 0) {
        app.import_status = "Добавлено образов: " + std::to_string(added);
        set_toast(app, "Добавлено образов: " + std::to_string(added));
    } else if (!built.empty()) {
        app.import_status = "Эти образы уже есть в записи";
        set_toast(app, "Образы уже добавлены");
    }
}

bool process_scan_into_slot(App& app, ImportScanSlot& slot, const std::string& path, bool disc) {
    std::string error;
    std::optional<Image> loaded = load_image_file(path, &error);
    if (!loaded) {
        set_toast(app, "Не удалось открыть скан: " + error, true);
        return false;
    }
    Image processed;
    float angle = 0.0f;
    bool clipped = false, restored = false;
    if (disc) {
        DiscScanResult result = process_disc_scan(*loaded);
        processed = std::move(result.image);
        angle = result.angle_deg;
        clipped = result.clipped;
        restored = result.restored;
    } else {
        CoverScanResult result = process_cover_scan(*loaded);
        processed = std::move(result.image);
        angle = result.angle_deg;
    }
    processed = scale_to_fit(processed, 1024);
    if (processed.empty()) {
        set_toast(app, "Не удалось обработать скан", true);
        return false;
    }
    if (slot.preview_owned && slot.preview) SDL_DestroyTexture(slot.preview);
    slot.preview = make_texture_from_image(app, processed);
    slot.preview_owned = slot.preview != nullptr;
    slot.processed = std::move(processed);
    slot.source_path = path;
    slot.existing_cleared = false;
    slot.angle = angle;
    slot.clipped = clipped;
    slot.restored = restored;
    slot.has_info = true;
    return true;
}

void apply_scan_choice(App& app, const std::string& path, int field) {
    ImportScanSlot* target = nullptr;
    bool appended = false;
    bool disc = false;
    if (field >= 0 && field <= 2) {
        target = &app.form.scans[field];
        disc = field == 2;
    } else if (field == kPickAddDisc) {
        if (int(app.form.extra_discs.size()) >= kMaxExtraDiscs) {
            set_toast(app, "Достигнут лимит дополнительных дисков", true);
            return;
        }
        app.form.extra_discs.emplace_back();
        target = &app.form.extra_discs.back();
        target->label = "Диск " + std::to_string(app.form.extra_discs.size() + 1);
        appended = true;
        disc = true;
    } else if (field >= kPickExtraDiscBase) {
        const int idx = field - kPickExtraDiscBase;
        if (idx < 0 || idx >= int(app.form.extra_discs.size())) return;
        target = &app.form.extra_discs[std::size_t(idx)];
        disc = true;
    } else {
        return;
    }
    if (!process_scan_into_slot(app, *target, path, disc)) {
        if (appended) app.form.extra_discs.pop_back();
        return;
    }
    app.last_browse_dir = absolute_path(fs::path(path).parent_path().string());
    set_toast(app, target->label + ": скан обработан" +
                      (disc && target->restored ? ", край восстановлен" : ""));
}

void clear_scan_slot(App& app, int field) {
    if (field < 0 || field > 2) return;
    ImportScanSlot& slot = app.form.scans[field];
    if (slot.preview_owned && slot.preview) SDL_DestroyTexture(slot.preview);
    slot.preview = nullptr;
    slot.preview_owned = false;
    slot.processed.reset();
    slot.source_path.clear();
    slot.has_info = false;
    slot.existing_cleared = true;
}

void remove_extra_disc(App& app, int index) {
    if (index < 0 || index >= int(app.form.extra_discs.size())) return;
    ImportScanSlot& slot = app.form.extra_discs[std::size_t(index)];
    if (slot.preview_owned && slot.preview) SDL_DestroyTexture(slot.preview);
    app.form.extra_discs.erase(app.form.extra_discs.begin() + index);
}

void present_busy(App& app, const std::string& message);

void fetch_wikipedia_into_form(App& app) {
    if (trim_text(app.form.title).empty()) {
        set_toast(app, "Сначала введите название игры", true);
        return;
    }
    const std::string title = trim_text(app.form.title);
    const std::vector<std::string> langs = contains_cyrillic(title) ? std::vector<std::string>{"ru", "en"}
                                                                   : std::vector<std::string>{"en", "ru"};
    present_busy(app, "Запрос описания из Wikipedia…");
    std::string error;
    for (const std::string& lang : langs) {
        std::string extract, page_title, url;
        if (fetch_wikipedia_summary(title, lang, extract, page_title, url, error)) {
            app.form.description = extract;
            app.form.description_source = "wikipedia";
            app.import_status = "Описание загружено из Wikipedia: " + page_title +
                                (url.empty() ? std::string() : " (" + url + ")");
            if (trim_text(app.form.year).empty()) {
                // A modest year guess from the first plausible 19xx/20xx token.
                for (std::size_t i = 0; i + 4 <= extract.size(); ++i) {
                    if (extract[i] < '1' || extract[i] > '2') continue;
                    if (!std::isdigit(static_cast<unsigned char>(extract[i + 1])) ||
                        !std::isdigit(static_cast<unsigned char>(extract[i + 2])) ||
                        !std::isdigit(static_cast<unsigned char>(extract[i + 3])))
                        continue;
                    const int year = std::atoi(extract.substr(i, 4).c_str());
                    if (year >= 1970 && year <= 2030) { app.form.year = std::to_string(year); break; }
                }
            }
            set_toast(app, "Описание загружено");
            return;
        }
    }
    app.import_status = "Wikipedia: " + error;
    set_toast(app, "Не удалось загрузить описание: " + error, true);
}

void save_import(App& app) {
    const bool editing = app.import_edit && app.editing_game >= 0 && app.editing_game < int(app.library.games.size());
    GameRecord game = editing ? app.library.games[std::size_t(app.editing_game)] : GameRecord{};
    const std::string title = trim_text(app.form.title);
    const std::string description = trim_text(app.form.description);
    if (title.empty()) { set_toast(app, "Введите название игры", true); return; }
    if (description.empty()) { set_toast(app, "Добавьте описание игры", true); return; }
    if (!editing && app.form.new_dumps.empty()) {
        set_toast(app, "Добавьте хотя бы один образ (ISO, CUE/BIN или дискету)", true);
        return;
    }
    auto parse_number = [](const std::string& text, int fallback) {
        const std::string t = trim_text(text);
        if (t.empty()) return fallback;
        try { return std::stoi(t); } catch (...) { return fallback; }
    };
    if (editing) game.modified = now_iso8601();
    else {
        game.id = make_unique_game_id(app.library, title);
        game.created = now_iso8601();
        game.modified = game.created;
    }
    game.title = title;
    game.year = parse_number(app.form.year, 0);
    game.publisher = trim_text(app.form.publisher);
    game.developer = trim_text(app.form.developer);
    game.genre = trim_text(app.form.genre);
    game.platform = trim_text(app.form.platform);
    game.description = description;
    game.description_source = app.form.description_source;
    game.os.clear();
    if (app.form.req_dos) game.os.push_back("dos");
    if (app.form.req_win95) game.os.push_back("win95");
    game.install_mb = std::max(0, parse_number(app.form.install_mb, 0));
    game.sb_irq = parse_number(app.form.sb_irq, 0);
    game.requires_hdd = app.form.requires_hdd;

    // Save processed scans into the library assets.
    const fs::path scan_dir = fs::path(app.assets_dir) / "launcher" / "scans" / game.id;
    std::error_code ec;
    bool scan_saved = true;
    auto save_scan = [&](ImportScanSlot& slot, const std::string& name, bool jpeg, std::string& out) {
        out.clear();
        if (slot.processed) {
            fs::create_directories(scan_dir, ec);
            const fs::path file = scan_dir / (name + (jpeg ? ".jpg" : ".png"));
            std::string error;
            const bool ok = jpeg ? save_jpeg_file(file.string(), *slot.processed, 90, &error)
                                 : save_png_file(file.string(), *slot.processed, &error);
            if (!ok) {
                set_toast(app, "Не удалось сохранить скан: " + error, true);
                scan_saved = false;
                return;
            }
            out = "launcher/scans/" + game.id + "/" + name + (jpeg ? ".jpg" : ".png");
            return;
        }
        if (!slot.existing_cleared) out = slot.existing_rel;
    };
    std::string cover, back, disc;
    save_scan(app.form.scans[0], "cover", true, cover);
    save_scan(app.form.scans[1], "back", true, back);
    save_scan(app.form.scans[2], "disc", false, disc);
    if (!scan_saved) return;
    game.cover = cover;
    game.back = back;
    game.discs.clear();
    if (!disc.empty()) {
        std::string primary_label = app.form.scans[2].label;
        if (primary_label == "Диск") primary_label.clear();
        game.discs.push_back({primary_label, disc});
    }
    for (std::size_t i = 0; i < app.form.extra_discs.size(); ++i) {
        ImportScanSlot& slot = app.form.extra_discs[i];
        std::string path;
        save_scan(slot, "disc-" + std::to_string(i + 2), false, path);
        if (!scan_saved) return;
        if (path.empty()) continue;
        game.discs.push_back({slot.label.empty() ? "Диск " + std::to_string(i + 2) : slot.label, path});
    }
    game.disc = game.discs.empty() ? std::string() : game.discs.front().path;

    bool any_bootable = false;
    for (DumpFileSet& set : app.form.new_dumps) {
        bool duplicate = false;
        for (const DumpRecord& existing : game.dumps)
            if (existing.fingerprint == set.record.fingerprint) duplicate = true;
        if (duplicate) continue;
        set.record.id = game.id + "-d" + std::to_string(game.dumps.size() + 1);
        if (set.record.label.empty()) set.record.label = "Диск " + std::to_string(game.dumps.size() + 1);
        game.dumps.push_back(set.record);
    }
    for (const DumpRecord& d : game.dumps)
        if (d.bootable) any_bootable = true;
    game.media_bootable = any_bootable;

    int game_index = editing ? app.editing_game : int(app.library.games.size());
    if (editing) app.library.games[std::size_t(app.editing_game)] = game;
    else app.library.games.push_back(game);
    app.library.updated = now_iso8601();
    std::string save_error;
    if (!save_library(app.library_path, app.library, save_error)) {
        set_toast(app, "Не удалось записать базу: " + save_error, true);
        return;
    }
    // Remember the folders of the new dumps and add them to the runtime
    // identification map immediately.
    for (const std::string& dir : app.form.search_dirs) {
        if (std::find(app.settings.dump_dirs.begin(), app.settings.dump_dirs.end(), dir) == app.settings.dump_dirs.end())
            app.settings.dump_dirs.push_back(dir);
    }
    for (DumpFileSet& set : app.form.new_dumps) {
        FoundDump found;
        found.fingerprint = set.record.fingerprint;
        found.media = set.record.media;
        found.format = set.record.format;
        found.launch_path = set.launch_path;
        found.payload_paths = set.payload_paths;
        for (const std::string& p : set.payload_paths) {
            std::error_code size_ec;
            const auto size = fs::file_size(p, size_ec);
            if (!size_ec) found.bytes += size;
        }
        app.found[found.fingerprint] = found;
    }
    app.settings.last_game = game.id;
    save_settings(app.settings_path, app.settings);
    app.selected_game = game_index;
    configure_game_targets(app, game_index);
    app.screen = Screen::Game;
    clear_active(app);
    reset_import_form(app);
    set_toast(app, editing ? "Запись обновлена" : "Игра добавлена в библиотеку");
}

void scan_dumps(App& app, bool show_loading) {
    std::vector<std::string> folders;
    auto add_folder = [&](const std::string& path) {
        const std::string abs = absolute_path(path);
        if (abs.empty() || !is_directory(abs)) return;
        if (std::find(folders.begin(), folders.end(), abs) == folders.end()) folders.push_back(abs);
    };
    add_folder((fs::path(app.assets_dir) / "floppy").string());
    add_folder((fs::path(app.assets_dir) / "cdrom").string());
    for (const std::string& dir : app.settings.dump_dirs) add_folder(dir);
    if (show_loading) present_busy(app, "Поиск образов в папках…");
    std::map<std::string, FoundDump> found;
    int problems = 0;
    for (const std::string& folder : folders) {
        DumpScanResult result;
        std::string error;
        if (!scan_dump_folder(folder, result, error)) {
            std::fprintf(stderr, "oldbox launcher: %s\n", error.c_str());
            continue;
        }
        problems += int(result.problems.size());
        for (const FoundDump& dump : result.dumps) {
            if (!found.count(dump.fingerprint)) found.emplace(dump.fingerprint, dump);
        }
    }
    app.found = std::move(found);
    if (problems > 0) std::fprintf(stderr, "oldbox launcher: %d dump folder problem(s)\n", problems);
}

void apply_folder_choice(App& app, const std::string& folder) {
    const std::string abs = absolute_path(folder);
    if (!is_directory(abs)) {
        set_toast(app, "Папка не найдена", true);
        return;
    }
    if (std::find(app.settings.dump_dirs.begin(), app.settings.dump_dirs.end(), abs) == app.settings.dump_dirs.end())
        app.settings.dump_dirs.push_back(abs);
    save_settings(app.settings_path, app.settings);
    scan_dumps(app, true);
    set_toast(app, "Найдено образов: " + std::to_string(app.found.size()));
}

void launch_game(App& app) {
    if (app.selected_game < 0 || app.selected_game >= int(app.library.games.size())) return;
    const GameRecord& game = app.library.games[std::size_t(app.selected_game)];
    LaunchPlan plan = plan_for_game(app, game);
    if (!plan.playable) {
        if (!plan.errors.empty()) set_toast(app, plan.errors.front(), true);
        else set_toast(app, "Запуск недоступен", true);
        return;
    }
    std::vector<std::string> argv_storage;
    argv_storage.push_back(app.exe_path);
    for (const std::string& arg : plan.args) argv_storage.push_back(arg);
    std::vector<const char*> argv;
    argv.reserve(argv_storage.size() + 1);
    for (const std::string& s : argv_storage) argv.push_back(s.c_str());
    argv.push_back(nullptr);
    // The emulator resolves its default assets relative to the working
    // directory; start it in the directory that contains assets/.
    const fs::path old_cwd = fs::current_path();
    const fs::path root = fs::path(app.assets_dir).parent_path();
    std::error_code ec;
    fs::current_path(root, ec);
    SDL_Process* process = SDL_CreateProcess(argv.data(), false);
    if (!process) {
        fs::current_path(old_cwd, ec);
        set_toast(app, std::string("Не удалось запустить эмулятор: ") + SDL_GetError(), true);
        return;
    }
    SDL_DestroyProcess(process);
    app.settings.last_game = game.id;
    if (app.hdd_choice >= 0 && app.hdd_choice < int(app.hdds.size()))
        app.settings.last_hdd = app.hdds[std::size_t(app.hdd_choice)].path;
    if (app.floppy_choice >= 0 && app.floppy_choice < int(app.floppies.size()))
        app.settings.last_floppy = app.floppies[std::size_t(app.floppy_choice)].path;
    save_settings(app.settings_path, app.settings);
    app.launch_requested = true;
    app.running = false;
}

// ---------------------------------------------------------------------------
// Text field and button widgets
// ---------------------------------------------------------------------------
bool measure_fits(App& app, int size, const std::string& text, float width);
SDL_Color field_focused_label_color(bool focused);

void draw_button(App& app, Rect r, const std::string& label, int style, bool disabled, const std::string& action,
                 int index = -1) {
    const bool hovered = !disabled && app.ui_hover && r.contains(app.mouse_x, app.mouse_y);
    SDL_Color top, bottom, border, text_color = kText;
    if (style == 1) { // primary
        top = disabled ? gTheme.primary_disabled_top : (hovered ? gTheme.primary_hover_top : gTheme.primary_top);
        bottom = disabled ? gTheme.primary_disabled_bottom
                          : (hovered ? gTheme.primary_hover_bottom : gTheme.primary_bottom);
        border = disabled ? gTheme.primary_disabled_border
                          : (hovered ? gTheme.primary_hover_border : gTheme.primary_border);
        text_color = disabled ? kFaint : kDarkText;
    } else if (style == 2) { // quiet/ghost
        top = hovered ? gTheme.quiet_hover_fill : gTheme.quiet_fill;
        bottom = top;
        border = hovered ? kAccentDark : kBorder;
        text_color = disabled ? kFaint : kText;
    } else { // secondary
        top = disabled ? gTheme.secondary_disabled_fill
                       : (hovered ? gTheme.secondary_hover_fill : gTheme.secondary_fill);
        bottom = top;
        border = disabled ? gTheme.secondary_border_disabled : (hovered ? kAccent : kBorder);
        text_color = disabled ? kFaint : kText;
    }
    fill_rounded(app.renderer, r, 0.0f, border, border);
    fill_rounded(app.renderer, r.inset(1.2f), 0.0f, top, bottom);
    const float lh = app.text.line_height(14, true);
    app.text.draw_centered(14, r.x + r.w * 0.5f, r.y + (r.h - lh) * 0.5f - 1.0f, label, text_color, true);
    if (!disabled) add_hotspot(app, r, action, index);
}

void draw_chip(App& app, Rect r, const std::string& label, bool on, const std::string& action, int index) {
    const bool hovered = app.ui_hover && r.contains(app.mouse_x, app.mouse_y);
    SDL_Color fill = on ? gTheme.chip_on_fill : (hovered ? gTheme.quiet_hover_fill : gTheme.quiet_fill);
    SDL_Color border = on ? kAccent : (hovered ? kAccentDark : kBorder);
    fill_rounded(app.renderer, r, 0.0f, border, border);
    fill_rounded(app.renderer, r.inset(1.0f), 0.0f, fill, fill);
    const float lh = app.text.line_height(12, true);
    app.text.draw_centered(12, r.x + r.w * 0.5f, r.y + (r.h - lh) * 0.5f - 0.5f, label, on ? kAccent : kText, true);
    add_hotspot(app, r, action, index);
}

// Horizontal slider: thin track, accent fill up to the knob, round knob.  A
// press on the track jumps to that position and holding the button drags the
// knob — the caller keeps the interaction state, like the file-browser
// scrollbar does.  `t` is the normalised position [0, 1].
void draw_slider(App& app, Rect track, float t, const std::string& action) {
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    constexpr float knob_r = 10.0f;
    const float knob_x = track.x + t * (track.w - 2.0f * knob_r) + knob_r;
    const float cy = track.y + track.h * 0.5f;
    fill_rounded(app.renderer, Rect{track.x, cy - 3.0f, track.w, 6.0f}, 3.0f, kBorder, kBorder);
    fill_rounded(app.renderer, Rect{track.x, cy - 3.0f, knob_x - track.x, 6.0f}, 3.0f, kAccent, kAccent);
    const bool hovered = app.ui_hover && track.contains(app.mouse_x, app.mouse_y);
    fill_circle(app.renderer, knob_x, cy, knob_r, hovered ? kAccentDark : kBorder);
    fill_circle(app.renderer, knob_x, cy, knob_r - 2.0f, kAccent);
    const Rect hit{track.x - knob_r, cy - knob_r, track.w + 2.0f * knob_r, 2.0f * knob_r};
    add_hotspot(app, hit, action);
}

void draw_checkbox_toggle(App& app, Rect r, const std::string& label, bool on, const std::string& action) {
    const bool hovered = app.ui_hover && r.contains(app.mouse_x, app.mouse_y);
    constexpr float box = 18.0f;
    const Rect box_rect{r.x, r.y + (r.h - box) * 0.5f, box, box};
    const SDL_Color frame = on ? kAccent : (hovered ? kAccentDark : kBorder);
    fill_rounded(app.renderer, box_rect, 0.0f, frame, frame);
    fill_rounded(app.renderer, box_rect.inset(1.5f), 0.0f, on ? kAccent : gTheme.field_top,
                 on ? kAccent : gTheme.field_top);
    if (on) {
        SDL_SetRenderDrawColor(app.renderer, kDarkText.r, kDarkText.g, kDarkText.b, 255);
        SDL_RenderLine(app.renderer, box_rect.x + 4.0f, box_rect.y + 9.0f, box_rect.x + 8.0f,
                       box_rect.y + 13.0f);
        SDL_RenderLine(app.renderer, box_rect.x + 8.0f, box_rect.y + 13.0f, box_rect.x + 14.5f,
                       box_rect.y + 5.0f);
    }
    const float lh = app.text.line_height(12, true);
    app.text.draw_clipped(12, box_rect.x + box + 10.0f, r.y + (r.h - lh) * 0.5f - 1.0f, label,
                          on ? kAccent : kText, r.w - box - 10.0f, true);
    add_hotspot(app, r, action);
}

void draw_edit_field(App& app, Rect r, const std::string& label, int field_id, const std::string& placeholder = {}) {
    std::string* text = field_text(app, field_id);
    if (!text) return;
    const bool focused = app.active.text == text;
    const bool hovered = app.ui_hover && r.contains(app.mouse_x, app.mouse_y);
    const SDL_Color border = focused ? kAccent : (hovered ? gTheme.field_hover_border : kBorder);
    fill_rounded(app.renderer, r, 0.0f, border, border);
    fill_rounded(app.renderer, r.inset(1.2f), 0.0f, gTheme.field_top, gTheme.field_bottom);
    float value_y = r.y + 9.0f;
    if (!label.empty()) {
        app.text.draw(10, r.x + 10.0f, r.y + 3.0f, label, field_focused_label_color(focused));
        value_y = r.y + 19.0f;
    }
    if (text->empty() && !focused) {
        app.text.draw_clipped(13, r.x + 10.0f, value_y, placeholder, kFaint, r.w - 20.0f);
    } else {
        const float maxw = r.w - 20.0f;
        const std::string& value = *text;
        if (measure_fits(app, 15, value, maxw)) {
            app.text.draw(15, r.x + 10.0f, value_y, value, kText);
        } else if (focused) {
            // Keep the caret visible by drawing the tail of a long value.
            std::size_t caret = std::min(app.active.caret, value.size());
            std::size_t start = 0;
            while (start < caret && app.text.measure(15, value.substr(start, caret - start)) > maxw - 10.0f) {
                ++start;
                while (start < value.size() && (static_cast<unsigned char>(value[start]) & 0xC0) == 0x80) ++start;
            }
            app.text.draw_clipped(15, r.x + 10.0f, value_y, value.substr(start), kText, maxw);
        } else {
            app.text.draw_clipped(15, r.x + 10.0f, value_y, value, kText, maxw);
        }
        if (focused) {
            const float prefix = app.text.measure(15, value.substr(0, std::min(app.active.caret, value.size())));
            float caret_x = r.x + 10.0f + std::min(prefix, maxw);
            if (prefix > maxw) caret_x = r.x + r.w - 10.0f;
            const float blink = std::fmod(float(SDL_GetTicks()), 1000.0f) < 600.0f ? 1.0f : 0.0f;
            if (blink > 0.0f)
                fill_rect(app.renderer, Rect{caret_x + 1.0f, value_y + 1.0f, 1.5f, app.text.line_height(15) - 2.0f}, kAccent);
        }
    }
    add_hotspot(app, r, "focus_field", field_id);
}

bool measure_fits(App& app, int size, const std::string& text, float width) {
    return app.text.measure(size, text) <= width;
}

SDL_Color field_focused_label_color(bool focused) { return focused ? kAccent : kMuted; }

// ---------------------------------------------------------------------------
// Backgrounds and decorative art
// ---------------------------------------------------------------------------
// Soft light cone, like a headlight spill on a wall.  The mesh is built from
// triangles with per-vertex alpha, so the cone has no hard boundary.
void draw_light_cone(SDL_Renderer* renderer, float apex_x, float apex_y, float base_x, float base_y,
                     float apex_half_width, float base_half_width, SDL_Color color, float peak_alpha) {
    const float dx = base_x - apex_x;
    const float dy = base_y - apex_y;
    const float length = std::sqrt(dx * dx + dy * dy);
    if (length < 1.0f) return;
    const float ux = dx / length;
    const float uy = dy / length;
    const float px = -uy;
    const float py = ux;
    const int along = 28;
    const int across = 16;
    std::vector<SDL_Vertex> vertices;
    vertices.reserve(std::size_t(along + 1) * std::size_t(across + 1));
    for (int i = 0; i <= along; ++i) {
        const float t = float(i) / float(along);
        const float cx = apex_x + dx * t;
        const float cy = apex_y + dy * t;
        const float half = apex_half_width + (base_half_width - apex_half_width) * t;
        const float along_falloff = std::pow(std::max(0.0f, 1.0f - t), 1.35f);
        for (int j = 0; j <= across; ++j) {
            const float s = float(j) / float(across) * 2.0f - 1.0f;
            const float edge = std::max(0.0f, 1.0f - std::fabs(s));
            const float lateral = edge * edge * (3.0f - 2.0f * edge);
            const int alpha = std::clamp(int(std::lround(peak_alpha * along_falloff * lateral * 255.0f)), 0, 255);
            SDL_Vertex vertex{};
            vertex.position.x = cx + px * half * s;
            vertex.position.y = cy + py * half * s;
            vertex.color = to_fcolor(with_alpha(color, Uint8(alpha)));
            vertices.push_back(vertex);
        }
    }
    std::vector<int> indices;
    indices.reserve(std::size_t(along * across * 6));
    for (int i = 0; i < along; ++i) {
        for (int j = 0; j < across; ++j) {
            const int a = i * (across + 1) + j;
            const int b = a + 1;
            const int c = a + (across + 1);
            const int d = c + 1;
            indices.push_back(a);
            indices.push_back(c);
            indices.push_back(b);
            indices.push_back(b);
            indices.push_back(c);
            indices.push_back(d);
        }
    }
    SDL_RenderGeometry(renderer, nullptr, vertices.data(), int(vertices.size()), indices.data(),
                       int(indices.size()));
}

void draw_background(App& app) {
    fill_gradient(app.renderer, gTheme.background_top, gTheme.background_bottom);
    // Two crossing light cones, with the apices slightly below the frame and
    // the bases slightly above it.  Their alpha falls off along the beam and
    // towards its edges, so no hard silhouette is visible.
    const float boost = gTheme.neon ? 1.25f : 1.0f;
    draw_light_cone(app.renderer, 760.0f, 860.0f, 360.0f, -180.0f, 48.0f, 620.0f, kAccent,
                    0.45f * boost);
    draw_light_cone(app.renderer, 1120.0f, 860.0f, 1280.0f, -180.0f, 30.0f, 380.0f, kAccentDark,
                    0.24f * boost);
}

void draw_logo(App& app, float x, float y, float scale) {
    const Rect monitor{x, y, 48.0f * scale, 33.0f * scale};
    fill_rounded(app.renderer, monitor, 5.0f * scale, gTheme.logo_top, gTheme.logo_bottom);
    const Rect screen = monitor.inset(4.0f * scale);
    fill_rounded(app.renderer, screen, 2.5f * scale, SDL_Color{8, 15, 20, 255}, SDL_Color{4, 9, 12, 255});
    app.text.draw(int(10.0f * scale), x + 8.0f * scale, y + 8.0f * scale, "C:\\_", kAccent, true);
    fill_rounded(app.renderer, Rect{x + 12.0f * scale, y + 29.0f * scale, 24.0f * scale, 4.0f * scale}, 2.0f * scale,
                 gTheme.logo_button_top, gTheme.logo_button_bottom);
    fill_rounded(app.renderer, Rect{x + 5.0f * scale, y + 33.0f * scale, 38.0f * scale, 4.0f * scale}, 2.0f * scale,
                 gTheme.logo_base_top, gTheme.logo_base_bottom);
}

std::string initials_of(const std::string& title) {
    std::string out;
    bool start = true;
    for (std::uint32_t cp : ui::decode_utf8(title)) {
        const bool letter = (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') ||
                            (cp >= 0x0410 && cp <= 0x044F) || cp == 0x0401 || cp == 0x0451;
        if (!letter) {
            start = true;
            continue;
        }
        if (!start) continue;
        start = false;
        std::string ch = ui::encode_utf8(cp);
        ch = upper_text(ch);
        out += ch;
        if (ui::decode_utf8(out).size() >= 2) break;
    }
    if (out.empty()) out = "?";
    return out;
}

void draw_placeholder_cover(App& app, Rect box, const std::string& title, bool disc) {
    std::uint32_t hash = 2166136261u;
    for (unsigned char c : title) { hash ^= c; hash *= 16777619u; }
    const float hue = float(hash % 360);
    auto hsv = [](float h, float s, float v) {
        const float c = v * s;
        const float hp = h / 60.0f;
        const float x = c * (1.0f - std::fabs(std::fmod(hp, 2.0f) - 1.0f));
        float r = 0, g = 0, b = 0;
        if (hp < 1) { r = c; g = x; }
        else if (hp < 2) { r = x; g = c; }
        else if (hp < 3) { g = c; b = x; }
        else if (hp < 4) { g = x; b = c; }
        else if (hp < 5) { r = x; b = c; }
        else { r = c; b = x; }
        const float m = v - c;
        return SDL_Color{Uint8((r + m) * 255.0f), Uint8((g + m) * 255.0f), Uint8((b + m) * 255.0f), 255};
    };
    const SDL_Color c1 = hsv(hue, 0.55f, 0.42f);
    const SDL_Color c2 = hsv(std::fmod(hue + 35.0f, 360.0f), 0.65f, 0.18f);
    fill_rounded(app.renderer, box, 0.0f, c1, c2);
    // A stylised box / disc motif.
    if (disc) {
        const float cx = box.x + box.w * 0.5f, cy = box.y + box.h * 0.5f;
        const float r = std::min(box.w, box.h) * 0.35f;
        fill_circle(app.renderer, cx, cy, r, with_alpha(kAccent, 190));
        fill_circle(app.renderer, cx, cy, r * 0.82f, gTheme.image_well_bottom);
        fill_circle(app.renderer, cx, cy, r * 0.52f, with_alpha(kAccent, 70));
        fill_circle(app.renderer, cx, cy, r * 0.22f, with_alpha(kText, 235));
        app.text.draw_centered(22, cx, cy - app.text.line_height(22, true) * 0.5f, initials_of(title), kAccent, true);
    } else {
        const float w = box.w * 0.54f, h = box.h * 0.36f;
        const Rect monitor{box.x + (box.w - w) * 0.5f, box.y + box.h * 0.22f, w, h};
        fill_rounded(app.renderer, monitor, 8.0f, gTheme.logo_top, gTheme.logo_bottom);
        fill_rounded(app.renderer, monitor.inset(7.0f), 4.0f, SDL_Color{7, 13, 17, 255}, SDL_Color{4, 8, 10, 255});
        fill_rounded(app.renderer, Rect{monitor.x + w * 0.22f, monitor.y + h - 2.0f, w * 0.56f, 7.0f}, 3.0f,
                     gTheme.logo_button_top, gTheme.logo_button_bottom);
        app.text.draw_centered(26, box.x + box.w * 0.5f, monitor.y + (h - app.text.line_height(26, true)) * 0.5f - 2.0f,
                              initials_of(title), kAccent, true);
    }
}

// ---------------------------------------------------------------------------
// Wrapped text layout (byte ranges)
// ---------------------------------------------------------------------------
std::vector<std::pair<std::size_t, std::size_t>> layout_wrapped(const ui::TextRenderer& text, int size,
                                                                const std::string& value, float max_width) {
    std::vector<std::pair<std::size_t, std::size_t>> lines;
    std::size_t paragraph_start = 0;
    while (paragraph_start <= value.size()) {
        const std::size_t nl = value.find('\n', paragraph_start);
        const std::size_t paragraph_end = nl == std::string::npos ? value.size() : nl;
        std::size_t line_start = paragraph_start;
        std::size_t i = paragraph_start;
        std::size_t last_space = std::string::npos;
        while (i < paragraph_end) {
            const unsigned char c = static_cast<unsigned char>(value[i]);
            std::size_t cp_end = i + 1;
            if ((c & 0xE0) == 0xC0) cp_end = i + 2;
            else if ((c & 0xF0) == 0xE0) cp_end = i + 3;
            else if ((c & 0xF8) == 0xF0) cp_end = i + 4;
            cp_end = std::min(cp_end, paragraph_end);
            const float width = text.measure(size, value.substr(line_start, cp_end - line_start));
            if (width > max_width && i > line_start) {
                if (last_space != std::string::npos && last_space > line_start) {
                    lines.emplace_back(line_start, last_space);
                    line_start = last_space + 1;
                    i = line_start;
                    last_space = std::string::npos;
                } else {
                    lines.emplace_back(line_start, i);
                    line_start = i;
                    last_space = std::string::npos;
                }
                continue;
            }
            if (c == ' ') last_space = i;
            i = cp_end;
        }
        lines.emplace_back(line_start, paragraph_end);
        if (nl == std::string::npos) break;
        paragraph_start = nl + 1;
    }
    if (lines.empty()) lines.emplace_back(0, 0);
    return lines;
}

// ---------------------------------------------------------------------------
// Wrap helpers and descriptions
// ---------------------------------------------------------------------------
float draw_wrapped_text(App& app, const std::string& value, int size, float x, float& y, float max_width,
                        SDL_Color color, float bottom_limit, bool bold = false) {
    const auto lines = layout_wrapped(app.text, size, value, max_width);
    const float line_height = app.text.line_height(size, bold);
    int drawn = 0;
    for (const auto& span : lines) {
        if (y + line_height > bottom_limit) break;
        app.text.draw(size, x, y, value.substr(span.first, span.second - span.first), color, bold);
        y += line_height;
        ++drawn;
    }
    if (drawn < int(lines.size()) && y + line_height <= bottom_limit) {
        app.text.draw(size, x, y, "…", color, bold);
        y += line_height;
    }
    return y;
}

void draw_description_area(App& app, Rect inner, const std::string& value, float& scroll, float& max_scroll,
                           bool editable, const std::string& placeholder) {
    const int font_size = 14;
    const float line_height = app.text.line_height(font_size);
    const auto lines = layout_wrapped(app.text, font_size, value, inner.w);
    const float total_height = float(lines.size()) * line_height;
    max_scroll = std::max(0.0f, total_height - inner.h);
    const bool focused = editable && app.active.text == &value;
    int caret_line = -1;
    if (focused) {
        const std::size_t caret = std::min(app.active.caret, value.size());
        for (int i = 0; i < int(lines.size()); ++i) {
            if (caret <= lines[std::size_t(i)].second) { caret_line = i; break; }
        }
        if (caret_line < 0) caret_line = int(lines.size()) - 1;
        const float top = float(caret_line) * line_height - scroll;
        if (top < 0.0f) scroll = float(caret_line) * line_height;
        else if (top + line_height > inner.h) scroll = float(caret_line + 1) * line_height - inner.h;
    }
    scroll = std::clamp(scroll, 0.0f, max_scroll);
    SDL_Rect clip{int(inner.x), int(inner.y), int(inner.w), int(inner.h)};
    SDL_SetRenderClipRect(app.renderer, &clip);
    if (value.empty()) {
        if (!focused) app.text.draw(13, inner.x, inner.y, placeholder, kFaint);
    } else {
        float y = inner.y - scroll;
        for (const auto& span : lines) {
            if (y + line_height >= inner.y && y <= inner.y + inner.h)
                app.text.draw(font_size, inner.x, y, value.substr(span.first, span.second - span.first), kText);
            y += line_height;
        }
    }
    if (focused) {
        const std::size_t caret = std::min(app.active.caret, value.size());
        const int line_index = std::max(0, caret_line);
        const auto& span = lines[std::size_t(line_index)];
        const std::size_t prefix = caret >= span.first ? std::min(caret, span.second) - span.first : 0;
        const float cx = inner.x + app.text.measure(font_size, value.substr(span.first, prefix));
        const float cy = inner.y + float(line_index) * line_height - scroll;
        if (std::fmod(float(SDL_GetTicks()), 1000.0f) < 600.0f)
            fill_rect(app.renderer, Rect{cx + 1.0f, cy + 2.0f, 1.5f, line_height - 4.0f}, kAccent);
    }
    SDL_SetRenderClipRect(app.renderer, nullptr);
    if (max_scroll > 0.0f) {
        const float thumb_h = std::max(22.0f, inner.h * inner.h / std::max(1.0f, total_height));
        const float thumb_y = inner.y + (inner.h - thumb_h) * (scroll / max_scroll);
        fill_rounded(app.renderer, Rect{inner.x + inner.w + 6.0f, inner.y, 4.0f, inner.h}, 0.0f,
                     with_alpha(kBorder, 150), with_alpha(kBorder, 150));
        fill_rounded(app.renderer, Rect{inner.x + inner.w + 6.0f, thumb_y, 4.0f, thumb_h}, 0.0f, kAccentDark,
                     kAccentDark);
    }
}

void draw_game_cover(App& app, Rect box, const std::string& relative_path, const std::string& title) {
    fill_rounded(app.renderer, box, 0.0f, gTheme.image_well_top, gTheme.image_well_bottom);
    SDL_Texture* texture = texture_for(app, relative_path);
    if (texture) {
        int w = 0, h = 0;
        auto it = app.textures.find(relative_path);
        if (it != app.textures.end()) { w = it->second.width; h = it->second.height; }
        draw_texture_fit(app.renderer, texture, w, h, box);
    } else {
        draw_placeholder_cover(app, box, title, false);
    }
    fill_rounded(app.renderer, box, 0.0f, with_alpha(kBorder, 40), with_alpha(kBorder, 40));
}

void draw_small_disc(App& app, Rect box, const std::string& relative_path, const std::string& title, bool disc = true) {
    fill_rounded(app.renderer, box, 0.0f, gTheme.image_well_top, gTheme.image_well_bottom);
    SDL_Texture* texture = texture_for(app, relative_path);
    if (texture) {
        int w = 0, h = 0;
        auto it = app.textures.find(relative_path);
        if (it != app.textures.end()) { w = it->second.width; h = it->second.height; }
        draw_texture_fit(app.renderer, texture, w, h, box);
    } else {
        draw_placeholder_cover(app, box, title, disc);
    }
}

// ---------------------------------------------------------------------------
// Library screen
// ---------------------------------------------------------------------------
bool game_has_cd_media(const GameRecord& game) {
    if (!game.disc.empty()) return true;
    for (const DiscArtwork& disc : game.discs)
        if (!disc.path.empty()) return true;
    for (const DumpRecord& dump : game.dumps)
        if (dump.media == "cd") return true;
    return false;
}

void library_tile_metrics(App& app, float& tile_w, float& tile_h, float& gap) {
    gap = 18.0f;
    const float base_tile_w = (app.grid_rect.w - gap * 4.0f) / 5.0f;
    tile_w = std::clamp(base_tile_w * app.grid_zoom, 80.0f, app.grid_rect.w);
    app.grid_cols = std::max(1, int((app.grid_rect.w + gap + 0.01f) / (tile_w + gap)));
    const int actual_columns = app.grid_cols;
    const float row_w = float(actual_columns) * tile_w + float(actual_columns - 1) * gap;
    app.grid_offset = std::max(0.0f, (app.grid_rect.w - row_w) * 0.5f);
    const float cover_w = tile_w - 20.0f;
    const float cover_h = cover_w * 4.0f / 3.0f;
    tile_h = cover_h + 84.0f;
}

void zoom_library_grid(App& app, float wheel_y) {
    const float factor = std::pow(1.1f, wheel_y);
    const float previous_zoom = app.grid_zoom;
    app.grid_zoom = std::clamp(app.grid_zoom * factor, kLibraryZoomMin, kLibraryZoomMax);
    if (std::fabs(app.grid_zoom - previous_zoom) > 0.0001f) {
        app.settings.tile_zoom = app.grid_zoom;
    }
    if (app.visible_games.empty()) return;
    float tile_w = 0, tile_h = 0, gap = 0;
    library_tile_metrics(app, tile_w, tile_h, gap);
    const int columns = std::max(1, app.grid_cols);
    const int rows = (int(app.visible_games.size()) + columns - 1) / columns;
    const float content_h = rows > 0 ? float(rows) * tile_h + float(rows - 1) * gap : 0.0f;
    app.grid_max_scroll = std::max(0.0f, content_h - app.grid_rect.h);
    int pos = 0;
    for (int i = 0; i < int(app.visible_games.size()); ++i) {
        if (app.visible_games[std::size_t(i)] == app.selected_game) {
            pos = i;
            break;
        }
    }
    const int row = pos / columns;
    const float top = float(row) * (tile_h + gap);
    if (top < app.grid_scroll) app.grid_scroll = top;
    if (top + tile_h > app.grid_scroll + app.grid_rect.h) app.grid_scroll = top + tile_h - app.grid_rect.h;
    app.grid_scroll = std::clamp(app.grid_scroll, 0.0f, app.grid_max_scroll);
}

void render_library(App& app) {
    fill_rect(app.renderer, Rect{0, 0, kWidth, 120}, gTheme.header_bar);
    SDL_SetRenderDrawColor(app.renderer, kBorder.r, kBorder.g, kBorder.b, 140);
    SDL_RenderLine(app.renderer, 0, 84, kWidth, 84);
    SDL_SetRenderDrawColor(app.renderer, kAccent.r, kAccent.g, kAccent.b, 55);
    SDL_RenderLine(app.renderer, 0, 120, kWidth, 120);
    draw_logo(app, 28.0f, 20.0f, 1.0f);
    app.text.draw(26, 88.0f, 15.0f, "OldBox", kAccent, true);
    app.text.draw(12, 90.0f, 48.0f, "Библиотека игр", kMuted);

    const Rect search_rect{330.0f, 22.0f, 360.0f, 40.0f};
    const bool search_focused = app.active.text == &app.search;
    fill_rounded(app.renderer, search_rect, 0.0f, search_focused ? kAccent : kBorder,
                 search_focused ? kAccent : kBorder);
    fill_rounded(app.renderer, search_rect.inset(1.2f), 0.0f, gTheme.field_top, gTheme.field_bottom);
    if (app.search.empty() && !search_focused) {
        app.text.draw_clipped(13, search_rect.x + 14.0f, search_rect.y + 10.0f,
                              "Поиск: название, издатель, жанр…", kFaint, search_rect.w - 28.0f);
    } else {
        app.text.draw_clipped(14, search_rect.x + 14.0f, search_rect.y + 9.0f, app.search, kText,
                              search_rect.w - 28.0f);
        if (search_focused) {
            const float prefix = app.text.measure(14, app.search.substr(0, std::min(app.active.caret, app.search.size())));
            const float cx = search_rect.x + 14.0f + std::min(prefix, search_rect.w - 30.0f);
            if (std::fmod(float(SDL_GetTicks()), 1000.0f) < 600.0f)
                fill_rect(app.renderer, Rect{cx + 1.0f, search_rect.y + 11.0f, 1.5f, 19.0f}, kAccent);
        }
    }
    add_hotspot(app, search_rect, "focus_search");
    app.text.draw(12, 704.0f, 36.0f,
                  "Игр: " + std::to_string(app.library.games.size()) + "  ·  образов: " + std::to_string(app.found.size()),
                  kMuted);
    draw_button(app, Rect{846.0f, 22.0f, 108.0f, 42.0f}, "Настройки", 0, false, "settings_open");
    draw_button(app, Rect{968.0f, 22.0f, 152.0f, 42.0f}, "Импорт игры", 1, false, "import_new");
    draw_button(app, Rect{1130.0f, 22.0f, 126.0f, 42.0f}, "Образы…", 0, false, "folder_pick");
    draw_checkbox_toggle(app, Rect{32.0f, 88.0f, 300.0f, 28.0f}, "Показывать только игры CD",
                         app.cd_only, "toggle_cd_only");
    app.text.draw_right(12, 1248.0f, 94.0f,
                        "Масштаб плиток: " + std::to_string(int(std::lround(app.grid_zoom * 100.0f))) +
                            "%  ·  Ctrl+колесо",
                        kMuted);

    app.grid_rect = Rect{32.0f, 128.0f, 1216.0f, 568.0f};
    const std::string needle = lower_text(trim_text(app.search));
    app.visible_games.clear();
    for (int i = 0; i < int(app.library.games.size()); ++i) {
        const GameRecord& game = app.library.games[std::size_t(i)];
        if (app.cd_only && !game_has_cd_media(game)) continue;
        if (needle.empty()) {
            app.visible_games.push_back(i);
        } else {
            const std::string haystack = lower_text(game.title + " " + game.publisher + " " + game.developer + " " +
                                                    game.genre + " " + game.platform);
            if (haystack.find(needle) != std::string::npos) app.visible_games.push_back(i);
        }
    }
    std::sort(app.visible_games.begin(), app.visible_games.end(), [&](int a, int b) {
        const std::string ta = lower_text(app.library.games[std::size_t(a)].title);
        const std::string tb = lower_text(app.library.games[std::size_t(b)].title);
        if (ta != tb) return ta < tb;
        return a < b;
    });
    if (!app.visible_games.empty()) {
        if (std::find(app.visible_games.begin(), app.visible_games.end(), app.selected_game) == app.visible_games.end())
            app.selected_game = app.visible_games.front();
    } else {
        app.selected_game = -1;
    }
    if (app.cd_only || !needle.empty()) {
        app.text.draw(12, 350.0f, 92.0f,
                      "Показано: " + std::to_string(app.visible_games.size()) + " из " +
                          std::to_string(app.library.games.size()),
                      kMuted);
    }
    float tile_w = 0, tile_h = 0, gap = 0;
    library_tile_metrics(app, tile_w, tile_h, gap);
    const int columns = app.grid_cols;
    const int rows = app.visible_games.empty() ? 0 : (int(app.visible_games.size()) + columns - 1) / columns;
    const float content_h = rows > 0 ? float(rows) * tile_h + float(rows - 1) * gap : 0.0f;
    app.grid_max_scroll = std::max(0.0f, content_h - app.grid_rect.h);
    app.grid_scroll = std::clamp(app.grid_scroll, 0.0f, app.grid_max_scroll);

    SDL_Rect clip{int(app.grid_rect.x), int(app.grid_rect.y), int(app.grid_rect.w), int(app.grid_rect.h)};
    SDL_SetRenderClipRect(app.renderer, &clip);
    for (int pos = 0; pos < int(app.visible_games.size()); ++pos) {
        const int row = pos / columns;
        const int col = pos % columns;
        const float x = app.grid_rect.x + app.grid_offset + float(col) * (tile_w + gap);
        const float y = app.grid_rect.y + float(row) * (tile_h + gap) - app.grid_scroll;
        if (y > app.grid_rect.y + app.grid_rect.h || y + tile_h < app.grid_rect.y) continue;
        const int game_index = app.visible_games[std::size_t(pos)];
        const GameRecord& game = app.library.games[std::size_t(game_index)];
        const Rect tile{x, y, tile_w, tile_h};
        const bool hovered = app.ui_hover && tile.contains(app.mouse_x, app.mouse_y);
        const bool selected = game_index == app.selected_game;
        const SDL_Color border = selected ? kAccent : (hovered ? kAccentDark : kBorder);
        fill_panel(app.renderer, tile, 12.0f, selected ? kPanelLight : kPanel, border, true);
        add_hotspot(app, tile, "open_game", game_index);

        const Rect cover_rect{tile.x + 10.0f, tile.y + 10.0f, tile_w - 20.0f, (tile_w - 20.0f) * 4.0f / 3.0f};
        fill_rounded(app.renderer, cover_rect, 0.0f, gTheme.image_well_top, gTheme.image_well_bottom);
        SDL_Texture* texture = texture_for(app, game.cover);
        if (texture) {
            int tw = 0, th = 0;
            auto it = app.textures.find(game.cover);
            if (it != app.textures.end()) { tw = it->second.width; th = it->second.height; }
            draw_texture_fit(app.renderer, texture, tw, th, cover_rect);
        } else {
            draw_placeholder_cover(app, cover_rect, game.title, false);
        }
        app.text.draw_clipped(15, tile.x + 12.0f, cover_rect.y + cover_rect.h + 9.0f, game.title, kText,
                              tile_w - 24.0f, true);
        std::string meta;
        if (game.year > 0) meta += std::to_string(game.year);
        if (!game.publisher.empty()) meta += (meta.empty() ? "" : " · ") + game.publisher;
        if (meta.empty()) meta = game.platform;
        app.text.draw_clipped(11, tile.x + 12.0f, cover_rect.y + cover_rect.h + 34.0f, meta, kMuted,
                              tile_w - 24.0f);
        int found_count = 0;
        for (const DumpRecord& dump : game.dumps)
            if (app.found.count(dump.fingerprint)) ++found_count;
        const bool has_found = found_count > 0;
        const std::string media = game.dumps.empty() ? "" : (game.dumps.front().media == "cd" ? "CD" : "Дискета");
        std::string status = media;
        if (!game.dumps.empty()) {
            status += " · ";
            status += has_found ? "образ найден" : "образ не найден";
        } else {
            status = "дамп не привязан";
        }
        const SDL_Color status_color = has_found ? kGreen : kAmber;
        fill_circle(app.renderer, tile.x + 16.0f, cover_rect.y + cover_rect.h + 59.0f, 3.0f, status_color);
        app.text.draw_clipped(10, tile.x + 24.0f, cover_rect.y + cover_rect.h + 52.0f, status, kMuted,
                              tile_w - 36.0f);
    }
    SDL_SetRenderClipRect(app.renderer, nullptr);

    if (app.visible_games.empty()) {
        const Rect empty{420.0f, 248.0f, 440.0f, 190.0f};
        fill_panel(app.renderer, empty, 14.0f, kPanel, kBorder, true);
        draw_placeholder_cover(app, Rect{empty.x + 28.0f, empty.y + 30.0f, 120.0f, 132.0f}, "OldBox", false);
        app.text.draw(20, empty.x + 174.0f, empty.y + 44.0f,
                      app.library.games.empty() ? "Библиотека пуста" : "Ничего не найдено", kText, true);
        app.text.draw(12, empty.x + 174.0f, empty.y + 76.0f,
                      app.library.games.empty()
                          ? "Нажмите «Импорт игры», чтобы добавить игру"
                          : (app.cd_only ? "Отключите фильтр «Только CD» или измените запрос"
                                         : "Измените поисковый запрос"),
                      kMuted);
        app.text.draw(12, empty.x + 174.0f, empty.y + 100.0f,
                      app.library.games.empty() ? "или укажите папку с образами кнопкой «Образы…»" : "",
                      kMuted);
    }
    if (app.grid_max_scroll > 0.0f) {
        const float track_x = app.grid_rect.x + app.grid_rect.w + 10.0f;
        const float thumb_h = std::max(30.0f, app.grid_rect.h * app.grid_rect.h / (app.grid_rect.h + app.grid_max_scroll));
        const float thumb_y = app.grid_rect.y + (app.grid_rect.h - thumb_h) * (app.grid_scroll / app.grid_max_scroll);
        fill_rounded(app.renderer, Rect{track_x, app.grid_rect.y, 4.0f, app.grid_rect.h}, 0.0f,
                     with_alpha(kBorder, 110), with_alpha(kBorder, 110));
        fill_rounded(app.renderer, Rect{track_x, thumb_y, 4.0f, thumb_h}, 0.0f, kAccentDark, kAccentDark);
    }
    app.text.draw(11, 32.0f, 700.0f,
                  "Колесо — прокрутка · Ctrl+колесо — масштаб плиток · Enter — открыть игру", kFaint);
}

// ---------------------------------------------------------------------------
// Game page
// ---------------------------------------------------------------------------
void render_game(App& app) {
    if (app.selected_game < 0 || app.selected_game >= int(app.library.games.size())) {
        app.screen = Screen::Library;
        return;
    }
    const GameRecord& game = app.library.games[std::size_t(app.selected_game)];
    fill_rect(app.renderer, Rect{0, 0, kWidth, 64}, gTheme.header_bar);
    SDL_SetRenderDrawColor(app.renderer, kAccent.r, kAccent.g, kAccent.b, 45);
    SDL_RenderLine(app.renderer, 0, 64, kWidth, 64);
    draw_button(app, Rect{24.0f, 15.0f, 138.0f, 34.0f}, "‹ Библиотека", 2, false, "back_library");
    app.text.draw(16, 182.0f, 20.0f, "Карточка игры", kAccent, true);
    draw_button(app, Rect{868.0f, 15.0f, 112.0f, 34.0f}, "Настройки", 0, false, "settings_open");
    draw_button(app, Rect{994.0f, 15.0f, 112.0f, 34.0f}, "Образы…", 0, false, "folder_pick");
    draw_button(app, Rect{1118.0f, 15.0f, 138.0f, 34.0f}, "Изменить", 0, false, "import_edit");

    // Left column: cover, disc, back cover.
    const Rect cover_panel{24.0f, 72.0f, 316.0f, 410.0f};
    fill_panel(app.renderer, cover_panel, 12.0f, kPanel, kBorder, true);
    draw_game_cover(app, Rect{36.0f, 80.0f, 292.0f, 394.0f}, game.cover, game.title);
    const Rect disc_panel{24.0f, 494.0f, 154.0f, 188.0f};
    const Rect back_panel{186.0f, 494.0f, 154.0f, 188.0f};
    fill_panel(app.renderer, disc_panel, 10.0f, kPanel, kBorder, false);
    fill_panel(app.renderer, back_panel, 10.0f, kPanel, kBorder, false);
    std::string disc_title = "Диск";
    std::string disc_path = game.disc;
    if (!game.discs.empty()) {
        app.disc_scan_index = std::clamp(app.disc_scan_index, 0, int(game.discs.size()) - 1);
        const DiscArtwork& art = game.discs[std::size_t(app.disc_scan_index)];
        disc_path = art.path;
        if (!art.label.empty()) disc_title += " · " + art.label;
    } else {
        app.disc_scan_index = 0;
    }
    app.text.draw_clipped(11, disc_panel.x + 10.0f, disc_panel.y + 6.0f, disc_title, kMuted, disc_panel.w - 20.0f);
    app.text.draw(11, back_panel.x + 10.0f, back_panel.y + 6.0f, "Задняя обложка", kMuted);
    draw_small_disc(app, Rect{34.0f, 518.0f, 134.0f, 134.0f}, disc_path, game.title);
    draw_small_disc(app, Rect{196.0f, 518.0f, 134.0f, 134.0f}, game.back, game.title, false);
    // Clicking any of the three scans opens it enlarged in the viewer; the
    // trio list (cover -> selected disc scan -> back cover) is what the
    // viewer pages through.
    app.scan_trio.clear();
    app.scan_trio_captions.clear();
    for (const ScanViewItem& item : main_scan_items(game, disc_path)) {
        app.scan_trio.push_back(item.path);
        app.scan_trio_captions.push_back(item.caption);
    }
    {
        const int cover_i = scan_trio_index(app, game.cover);
        if (cover_i >= 0) add_hotspot(app, Rect{36.0f, 80.0f, 292.0f, 394.0f}, "scan_open", cover_i);
        const int disc_i = scan_trio_index(app, disc_path);
        if (disc_i >= 0) add_hotspot(app, Rect{34.0f, 518.0f, 134.0f, 134.0f}, "scan_open", disc_i);
        const int back_i = scan_trio_index(app, game.back);
        if (back_i >= 0) add_hotspot(app, Rect{196.0f, 518.0f, 134.0f, 134.0f}, "scan_open", back_i);
    }

    // Middle column: title, metadata, description, media.
    float title_y = 74.0f;
    std::vector<std::string> title_lines = app.text.wrap(26, game.title, 470.0f, true);
    const float title_lh = app.text.line_height(26, true);
    for (int i = 0; i < 2 && i < int(title_lines.size()); ++i)
        app.text.draw_clipped(26, 360.0f, title_y + float(i) * title_lh, title_lines[std::size_t(i)], kText, 470.0f, true);
    std::string meta;
    if (game.year > 0) meta = std::to_string(game.year);
    if (!game.publisher.empty()) meta += (meta.empty() ? "" : " · ") + game.publisher;
    if (!game.developer.empty() && game.developer != game.publisher)
        meta += (meta.empty() ? "" : " · ") + game.developer;
    if (!game.genre.empty()) meta += (meta.empty() ? "" : " · ") + game.genre;
    app.text.draw_clipped(12, 360.0f, 156.0f, meta, kMuted, 470.0f);

    const Rect desc_panel{360.0f, 182.0f, 470.0f, 252.0f};
    fill_panel(app.renderer, desc_panel, 12.0f, kPanel, kBorder, false);
    app.text.draw(12, desc_panel.x + 12.0f, desc_panel.y + 8.0f, "Описание", kMuted, true);
    const Rect desc_inner{desc_panel.x + 12.0f, desc_panel.y + 28.0f, desc_panel.w - 24.0f, desc_panel.h - 54.0f};
    app.game_desc_rect = desc_panel;
    draw_description_area(app, desc_inner, game.description, app.game_desc_scroll, app.game_desc_max_scroll, false,
                          "Описание не заполнено.");
    {
        std::string source = "источник: " +
                             (game.description_source.empty() ? std::string("manual") : game.description_source);
        if (!game.description_url.empty()) source += " · " + game.description_url;
        app.text.draw_clipped(9, desc_panel.x + 12.0f, desc_panel.y + desc_panel.h - 16.0f, source, kFaint,
                              desc_panel.w - 24.0f);
    }

    const Rect dumps_panel{360.0f, 444.0f, 470.0f, 184.0f};
    fill_panel(app.renderer, dumps_panel, 12.0f, kPanel, kBorder, false);
    app.text.draw(12, dumps_panel.x + 12.0f, dumps_panel.y + 8.0f, "Носители", kMuted, true);
    const Rect dumps_inner{dumps_panel.x + 12.0f, dumps_panel.y + 28.0f, dumps_panel.w - 24.0f,
                          dumps_panel.h - 38.0f};
    app.game_dump_rect = dumps_panel;
    const std::vector<const FoundDump*> found = found_for_game(app, game);
    constexpr float row_h = 36.0f;
    const float total_h = float(game.dumps.size()) * row_h;
    app.game_dump_max_scroll = std::max(0.0f, total_h - dumps_inner.h);
    app.game_dump_scroll = std::clamp(app.game_dump_scroll, 0.0f, app.game_dump_max_scroll);
    SDL_Rect dump_clip{int(dumps_inner.x), int(dumps_inner.y), int(dumps_inner.w), int(dumps_inner.h)};
    SDL_SetRenderClipRect(app.renderer, &dump_clip);
    if (game.dumps.empty()) {
        app.text.draw(12, dumps_inner.x, dumps_inner.y, "В записи нет носителей. Добавьте образы через «Изменить».",
                      kMuted);
    } else {
        for (int i = 0; i < int(game.dumps.size()); ++i) {
            const float y = dumps_inner.y + float(i) * row_h - app.game_dump_scroll;
            if (y + row_h < dumps_inner.y || y > dumps_inner.y + dumps_inner.h) continue;
            const DumpRecord& dump = game.dumps[std::size_t(i)];
            const bool is_found = i < int(found.size()) && found[std::size_t(i)] != nullptr;
            const bool selected = i == app.primary_dump;
            const Rect row{dumps_inner.x, y, dumps_inner.w, row_h - 4.0f};
            if (selected || (app.ui_hover && row.contains(app.mouse_x, app.mouse_y))) {
                fill_rounded(app.renderer, row, 0.0f, selected ? gTheme.row_selected : gTheme.row_normal,
                             selected ? gTheme.row_selected : gTheme.row_normal);
            }
            fill_circle(app.renderer, row.x + 12.0f, row.y + row.h * 0.5f, 4.0f, is_found ? kGreen : kAmber);
            app.text.draw_clipped(13, row.x + 24.0f, row.y + 2.0f,
                                  dump.label.empty() ? "Диск " + std::to_string(i + 1) : dump.label, kText,
                                  row.w - 150.0f, selected);
            const std::string media = (dump.media == "cd" ? "CD" : "Дискета") + std::string(" · ") +
                                      (dump.format.empty() ? dump.media : upper_text(dump.format));
            app.text.draw_clipped(10, row.x + 24.0f, row.y + 20.0f, media, kMuted, row.w - 150.0f);
            app.text.draw_right(10, row.x + row.w - 10.0f, row.y + 10.0f, is_found ? "найден" : "не найден",
                                is_found ? kGreen : kAmber);
            add_hotspot(app, row, "primary_dump", i);
        }
    }
    SDL_SetRenderClipRect(app.renderer, nullptr);
    if (app.game_dump_max_scroll > 0.0f) {
        const float thumb_h = std::max(18.0f, dumps_inner.h * dumps_inner.h / (dumps_inner.h + app.game_dump_max_scroll));
        const float thumb_y = dumps_inner.y + (dumps_inner.h - thumb_h) * (app.game_dump_scroll / app.game_dump_max_scroll);
        fill_rounded(app.renderer, Rect{dumps_inner.x + dumps_inner.w + 6.0f, dumps_inner.y, 4.0f, dumps_inner.h}, 0.0f,
                     with_alpha(kBorder, 150), with_alpha(kBorder, 150));
        fill_rounded(app.renderer, Rect{dumps_inner.x + dumps_inner.w + 6.0f, thumb_y, 4.0f, thumb_h}, 0.0f,
                     kAccentDark, kAccentDark);
    }
    {
        // Additional disc scans (multi-disc games) and supplementary artwork.
        // A disc thumbnail selects the disc shown in the left panel (and, when
        // a dump exists for that disc, the disc to insert on launch).
        struct StripItem {
            std::string path;
            int disc_index = -1;
            int gallery_index = -1;
        };
        std::vector<StripItem> extras;
        std::vector<std::string> seen;
        if (game.discs.size() > 1) {
            for (int i = 0; i < int(game.discs.size()); ++i) {
                extras.push_back({game.discs[std::size_t(i)].path, i, -1});
                seen.push_back(game.discs[std::size_t(i)].path);
            }
        }
        for (std::size_t gi = 0; gi < game.gallery.size(); ++gi) {
            const std::string& relative = game.gallery[gi];
            if (std::find(seen.begin(), seen.end(), relative) != seen.end()) continue;
            extras.push_back({relative, -1, int(gi)});
        }
        if (!extras.empty()) {
            std::string header;
            if (game.discs.size() > 1 && !game.gallery.empty()) header = "Диски и сканы";
            else if (game.discs.size() > 1) header = "Сканы дисков";
            else header = "Дополнительные сканы";
            app.text.draw(10, 360.0f, 632.0f, header, kFaint);
            int shown = 0;
            for (const auto& item : extras) {
                if (shown >= 6) break;
                const Rect thumb{360.0f + float(shown) * 62.0f, 648.0f, 56.0f, 52.0f};
                const bool selected_disc = item.disc_index >= 0 && item.disc_index == app.disc_scan_index;
                fill_rounded(app.renderer, thumb, 0.0f, selected_disc ? kAccent : with_alpha(kBorder, 130),
                             selected_disc ? kAccent : with_alpha(kBorder, 130));
                const Rect inner = thumb.inset(1.5f);
                fill_rounded(app.renderer, inner, 0.0f, gTheme.image_well_top, gTheme.image_well_bottom);
                SDL_Texture* texture = texture_for(app, item.path);
                if (texture) {
                    auto it = app.textures.find(item.path);
                    const int tw = it == app.textures.end() ? 0 : it->second.width;
                    const int th = it == app.textures.end() ? 0 : it->second.height;
                    draw_texture_fit(app.renderer, texture, tw, th, inner, 235);
                }
                if (item.disc_index >= 0) add_hotspot(app, thumb, "disc_scan", item.disc_index);
                else if (item.gallery_index >= 0) add_hotspot(app, thumb, "gallery_open", item.gallery_index);
                ++shown;
            }
            if (!game.gallery.empty()) {
                const std::string all_label = "Все (" + std::to_string(game.gallery.size()) + ")";
                draw_chip(app, Rect{740.0f, 626.0f, 92.0f, 24.0f}, all_label, false, "gallery_open", 0);
            }
        }
    }

    // Right column: target selection, compatibility, command line, play.
    const LaunchPlan plan = plan_for_game(app, game);
    app.plan = plan;
    const Rect right_panel{844.0f, 72.0f, 408.0f, 624.0f};
    fill_panel(app.renderer, right_panel, 12.0f, kPanel, kBorder, true);
    const float inner_x = 858.0f, inner_w = 380.0f;
    app.text.draw(13, inner_x, 84.0f, "Системный диск (HDD)", kMuted, true);
    draw_button(app, Rect{inner_x + inner_w - 118.0f, 79.0f, 118.0f, 22.0f}, "+ Создать", 2, false,
                "hdd_create_open");
    const int nslots = std::min(5, 1 + int(app.hdds.size()));
    const float hdd_gap = 4.0f;
    const float card_h = std::min(52.0f, (214.0f - hdd_gap * float(nslots - 1)) / float(std::max(1, nslots)));
    float y = 104.0f;
    for (int slot = 0; slot < nslots; ++slot) {
        const DiskAsset* hdd = slot == 0 ? nullptr : &app.hdds[std::size_t(slot - 1)];
        const bool selected = slot == 0 ? app.hdd_choice == -1 : app.hdd_choice == slot - 1;
        const Compatibility compat = evaluate_hdd_for_game(game, hdd, app.floppy_choice >= 0);
        const Rect card{inner_x, y, inner_w, card_h};
        const bool hovered = app.ui_hover && card.contains(app.mouse_x, app.mouse_y);
        fill_panel(app.renderer, card, 8.0f, selected ? kPanelLight : kPanel,
                   selected ? kAccent : (hovered ? kAccentDark : kBorder), false);
        fill_circle(app.renderer, card.x + 16.0f, card.y + card.h * 0.5f, 6.0f, kBorder);
        if (selected) fill_circle(app.renderer, card.x + 16.0f, card.y + card.h * 0.5f, 3.5f, kAccent);
        const std::string name = hdd ? hdd->name : "Без HDD";
        app.text.draw_clipped(13, card.x + 30.0f, card.y + 3.0f, name, kText, card.w - 40.0f, selected);
        std::string info;
        if (!hdd) info = "запуск без жёсткого диска";
        else if (!hdd->recognized) info = "файловая система не распознана";
        else info = hdd->os + " · " + format_mb(hdd->free_mb) + " свободно";
        app.text.draw_clipped(10, card.x + 30.0f, card.y + card.h - 18.0f, info, kMuted, card.w - 30.0f - 138.0f);
        const SDL_Color badge = compat.verdict == TargetVerdict::Ok ? kGreen
                              : compat.verdict == TargetVerdict::Warning ? kAmber : kRed;
        app.text.draw_right(10, card.x + card.w - 10.0f, card.y + card.h - 18.0f, compat.summary, badge);
        add_hotspot(app, card, "hdd", slot);
        y += card_h + hdd_gap;
    }
    y -= hdd_gap;

    y += 8.0f;
    app.text.draw(13, inner_x, y, "Загрузочная дискета (A:)", kMuted, true);
    y += 20.0f;
    const Rect selector{inner_x, y, inner_w, 34.0f};
    fill_panel(app.renderer, selector, 8.0f, kPanel, kBorder, false);
    fill_rounded(app.renderer, Rect{inner_x + 2.0f, y + 2.0f, 30.0f, 30.0f}, 0.0f, gTheme.panel_light,
                 gTheme.panel_light);
    fill_rounded(app.renderer, Rect{inner_x + inner_w - 32.0f, y + 2.0f, 30.0f, 30.0f}, 0.0f, gTheme.panel_light,
                 gTheme.panel_light);
    app.text.draw_centered(18, inner_x + 17.0f, y + 4.0f, "‹", kText, true);
    app.text.draw_centered(18, inner_x + inner_w - 17.0f, y + 4.0f, "›", kText, true);
    std::string floppy_label = "Нет";
    if (app.floppy_choice >= 0 && app.floppy_choice < int(app.floppies.size())) {
        const DiskAsset& f = app.floppies[std::size_t(app.floppy_choice)];
        floppy_label = f.name + " · " + (f.os.empty() ? f.filesystem : f.os);
    }
    app.text.draw_clipped(12, inner_x + 40.0f, y + 8.0f, floppy_label, kText, inner_w - 84.0f);
    add_hotspot(app, Rect{inner_x, y, 36.0f, 34.0f}, "floppy_prev");
    add_hotspot(app, Rect{inner_x + inner_w - 36.0f, y, 36.0f, 34.0f}, "floppy_next");
    y += 44.0f;

    std::string requirement = "Требуется: " + os_label(game);
    if (game.install_mb > 0) requirement += " · установка ~" + std::to_string(game.install_mb) + " МБ";
    float notes_y = y;
    app.text.draw_clipped(11, inner_x, notes_y, requirement, kMuted, inner_w);
    notes_y += 17.0f;
    const float notes_bottom = 464.0f;
    if (plan.errors.empty() && plan.warnings.empty()) {
        app.text.draw(11, inner_x, notes_y, "Совместимость: без замечаний", kGreen);
    } else {
        for (const std::string& error : plan.errors) {
            if (notes_y > notes_bottom) break;
            notes_y = draw_wrapped_text(app, "× " + error, 11, inner_x, notes_y, inner_w, kRed, notes_bottom);
        }
        for (const std::string& warning : plan.warnings) {
            if (notes_y > notes_bottom) break;
            notes_y = draw_wrapped_text(app, "! " + warning, 11, inner_x, notes_y, inner_w, kAmber, notes_bottom);
        }
    }

    app.text.draw(12, inner_x, 478.0f, "Команда запуска", kMuted, true);
    {
        const float cw = app.text.measure(11, "Копировать");
        const Rect copy_rect{inner_x + inner_w - cw - 8.0f, 474.0f, cw + 10.0f, 22.0f};
        app.text.draw(11, copy_rect.x + 4.0f, copy_rect.y + 2.0f, "Копировать", kBlue, true);
        add_hotspot(app, copy_rect, "copy_cmd");
    }
    const Rect command_box{inner_x, 502.0f, inner_w, 112.0f};
    fill_panel(app.renderer, command_box, 8.0f, gTheme.command_fill, kBorder, false);
    {
        const auto lines = layout_wrapped(app.text, 10, plan.command_line, command_box.w - 16.0f);
        const float lh = app.text.line_height(10);
        SDL_Rect clip{int(command_box.x + 6.0f), int(command_box.y + 4.0f), int(command_box.w - 12.0f),
                      int(command_box.h - 8.0f)};
        SDL_SetRenderClipRect(app.renderer, &clip);
        float ly = command_box.y + 7.0f;
        for (const auto& span : lines) {
            if (ly + lh > command_box.y + command_box.h - 4.0f) break;
            app.text.draw(10, command_box.x + 8.0f, ly,
                          plan.command_line.substr(span.first, span.second - span.first), kText);
            ly += lh;
        }
        SDL_SetRenderClipRect(app.renderer, nullptr);
    }
    draw_button(app, Rect{inner_x, 630.0f, inner_w, 48.0f}, "ЗАПУСТИТЬ", 1, !plan.playable, "play");
    if (!plan.playable) {
        app.text.draw_right(10, inner_x + inner_w - 8.0f, 680.0f, "Запуск недоступен: см. сообщения выше", kRed);
    }
}

// ---------------------------------------------------------------------------
// Import screen
// ---------------------------------------------------------------------------
void draw_scan_preview(App& app, Rect box, ImportScanSlot& slot, bool disc) {
    fill_rounded(app.renderer, box, 0.0f, gTheme.image_well_top, gTheme.image_well_bottom);
    SDL_Texture* texture = nullptr;
    int tw = 0, th = 0;
    if (slot.processed && slot.preview) {
        texture = slot.preview;
        tw = slot.processed->width;
        th = slot.processed->height;
    } else if (!slot.existing_cleared && !slot.existing_rel.empty()) {
        texture = texture_for(app, slot.existing_rel);
        auto it = app.textures.find(slot.existing_rel);
        if (it != app.textures.end()) { tw = it->second.width; th = it->second.height; }
    }
    if (texture) draw_texture_fit(app.renderer, texture, tw, th, box);
    else draw_placeholder_cover(app, box, app.form.title.empty() ? slot.label : app.form.title, disc);
}

void render_import(App& app) {
    fill_rect(app.renderer, Rect{0, 0, kWidth, 64}, gTheme.header_bar);
    SDL_SetRenderDrawColor(app.renderer, kAccent.r, kAccent.g, kAccent.b, 45);
    SDL_RenderLine(app.renderer, 0, 64, kWidth, 64);
    draw_button(app, Rect{24.0f, 15.0f, 118.0f, 34.0f}, "‹ Назад", 2, false, "cancel_import");
    app.text.draw(26, 170.0f, 16.0f, app.import_edit ? "Редактирование игры" : "Импорт игры", kAccent, true);
    draw_button(app, Rect{1124.0f, 15.0f, 132.0f, 34.0f}, "Настройки", 0, false, "settings_open");

    app.text.draw(12, 24.0f, 70.0f, "Сканы · поворот и обрезка выполняются автоматически", kMuted);
    const Rect panels[3] = {Rect{24.0f, 92.0f, 316.0f, 186.0f}, Rect{24.0f, 286.0f, 316.0f, 186.0f},
                            Rect{24.0f, 480.0f, 316.0f, 204.0f}};
    const Rect previews[3] = {Rect{36.0f, 104.0f, 104.0f, 138.0f}, Rect{36.0f, 298.0f, 104.0f, 138.0f},
                              Rect{36.0f, 494.0f, 140.0f, 140.0f}};
    for (int i = 0; i < 3; ++i) {
        ImportScanSlot& slot = app.form.scans[i];
        fill_panel(app.renderer, panels[i], 10.0f, kPanel, kBorder, true);
        draw_scan_preview(app, previews[i], slot, i == 2);
        add_hotspot(app, previews[i], "pick_scan", i);
        const float tx = previews[i].x + previews[i].w + 12.0f;
        const float tw = panels[i].x + panels[i].w - tx - 10.0f;
        app.text.draw(14, tx, panels[i].y + 10.0f, slot.label, kText, true);
        std::string info;
        if (slot.processed && slot.has_info) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "обработан · поворот %+.1f°", slot.angle);
            info = buf;
            if (i == 2 && slot.restored) info += " · край восстановлен";
            else if (i == 2 && !slot.clipped) info += " · без обрезки";
        } else if (!slot.existing_cleared && !slot.existing_rel.empty()) {
            info = "скан из библиотеки";
        } else {
            info = "скан не выбран";
        }
        app.text.draw_clipped(10, tx, panels[i].y + 32.0f, info, slot.processed ? kGreen : kMuted, tw);
        std::string source = slot.processed ? basename_of(slot.source_path)
                             : (!slot.existing_cleared ? basename_of(slot.existing_rel) : "");
        app.text.draw_clipped(10, tx, panels[i].y + 48.0f, source, kFaint, tw);
        draw_button(app, Rect{tx, panels[i].y + 68.0f, 122.0f, 32.0f}, "Выбрать…", 0, false, "pick_scan", i);
        const bool has_scan = slot.processed.has_value() ||
                              (!slot.existing_cleared && !slot.existing_rel.empty());
        draw_button(app, Rect{tx, panels[i].y + 106.0f, 122.0f, 28.0f}, "Очистить", 2, !has_scan, "clear_scan", i);
        if (i == 2) {
            draw_chip(app, Rect{tx, panels[i].y + 142.0f, 122.0f, 28.0f}, "+ Диск", false, "pick_scan",
                      kPickAddDisc);
        }
    }
    // Additional disc scans of a multi-disc game.  Click a thumbnail to
    // replace it, click its cross to remove it.
    {
        for (std::size_t e = 0; e < app.form.extra_discs.size() && e < std::size_t(kMaxExtraDiscs); ++e) {
            ImportScanSlot& slot = app.form.extra_discs[e];
            const Rect thumb{36.0f + float(e) * 30.0f, 656.0f, 26.0f, 26.0f};
            draw_scan_preview(app, thumb, slot, true);
            add_hotspot(app, thumb, "pick_scan", kPickExtraDiscBase + int(e));
            const Rect remove{thumb.x + thumb.w - 10.0f, thumb.y - 4.0f, 14.0f, 14.0f};
            fill_rounded(app.renderer, remove, 0.0f, SDL_Color{52, 22, 22, 255}, SDL_Color{52, 22, 22, 255});
            app.text.draw_centered(9, remove.x + 7.0f, remove.y + 1.0f, "×", kRed, true);
            add_hotspot(app, remove, "remove_extra_disc", int(e));
        }
        if (app.form.extra_discs.size() > std::size_t(kMaxExtraDiscs))
            app.text.draw(9, 36.0f + float(kMaxExtraDiscs) * 30.0f + 2.0f, 663.0f,
                          "+" + std::to_string(app.form.extra_discs.size() - kMaxExtraDiscs), kMuted);
    }

    draw_edit_field(app, Rect{356.0f, 80.0f, 520.0f, 46.0f}, "Название", FIELD_TITLE, "Название игры");
    draw_edit_field(app, Rect{890.0f, 80.0f, 90.0f, 46.0f}, "Год", FIELD_YEAR, "1998");
    draw_edit_field(app, Rect{994.0f, 80.0f, 258.0f, 46.0f}, "Платформа", FIELD_PLATFORM, "DOS / Windows 95");
    draw_edit_field(app, Rect{356.0f, 134.0f, 330.0f, 46.0f}, "Издатель", FIELD_PUBLISHER);
    draw_edit_field(app, Rect{698.0f, 134.0f, 330.0f, 46.0f}, "Разработчик", FIELD_DEVELOPER);
    draw_edit_field(app, Rect{1040.0f, 134.0f, 212.0f, 46.0f}, "Жанр", FIELD_GENRE);
    draw_edit_field(app, Rect{356.0f, 188.0f, 120.0f, 46.0f}, "Установка, МБ", FIELD_INSTALL, "0");
    draw_edit_field(app, Rect{488.0f, 188.0f, 110.0f, 46.0f}, "SB IRQ", FIELD_SBIRQ, "5");
    draw_chip(app, Rect{612.0f, 196.0f, 104.0f, 32.0f}, "DOS", app.form.req_dos, "toggle", 0);
    draw_chip(app, Rect{724.0f, 196.0f, 160.0f, 32.0f}, "Windows 95", app.form.req_win95, "toggle", 1);
    draw_chip(app, Rect{894.0f, 196.0f, 190.0f, 32.0f}, "Требует HDD", app.form.requires_hdd, "toggle", 2);

    const Rect desc_panel{356.0f, 246.0f, 536.0f, 250.0f};
    fill_panel(app.renderer, desc_panel, 10.0f, kPanel, kBorder, false);
    app.text.draw(12, desc_panel.x + 12.0f, desc_panel.y + 8.0f, "Описание", kMuted, true);
    const Rect desc_inner{desc_panel.x + 12.0f, desc_panel.y + 28.0f, desc_panel.w - 24.0f, desc_panel.h - 40.0f};
    app.import_desc_rect = desc_inner;
    add_hotspot(app, desc_inner, "focus_field", FIELD_DESCRIPTION);
    draw_description_area(app, desc_inner, app.form.description, app.import_desc_scroll, app.import_desc_max_scroll,
                          true, "Введите описание игры…");
    draw_button(app, Rect{356.0f, 504.0f, 260.0f, 34.0f}, "Загрузить из Wikipedia", 0, false, "fetch_wiki");
    app.text.draw(10, 628.0f, 512.0f, "источник: " + (app.form.description_source.empty() ? "manual" : app.form.description_source),
                  kFaint);

    const Rect dumps_panel{908.0f, 246.0f, 344.0f, 292.0f};
    fill_panel(app.renderer, dumps_panel, 10.0f, kPanel, kBorder, false);
    app.text.draw(12, dumps_panel.x + 12.0f, dumps_panel.y + 8.0f, "Образы игры", kMuted, true);
    const Rect dumps_inner{dumps_panel.x + 12.0f, dumps_panel.y + 30.0f, dumps_panel.w - 24.0f,
                          dumps_panel.h - 82.0f};
    app.import_dump_panel_rect = dumps_panel;
    app.import_dump_rect = dumps_inner;
    const GameRecord* existing_game =
        app.import_edit && app.editing_game >= 0 && app.editing_game < int(app.library.games.size())
            ? &app.library.games[std::size_t(app.editing_game)]
            : nullptr;
    const int existing_dumps = existing_game ? int(existing_game->dumps.size()) : 0;
    const int total_rows = existing_dumps + int(app.form.new_dumps.size());
    constexpr float row_h = 30.0f;
    app.import_dump_max_scroll = std::max(0.0f, float(total_rows) * row_h - dumps_inner.h);
    app.import_dump_scroll = std::clamp(app.import_dump_scroll, 0.0f, app.import_dump_max_scroll);
    SDL_Rect dump_clip{int(dumps_inner.x), int(dumps_inner.y), int(dumps_inner.w), int(dumps_inner.h)};
    SDL_SetRenderClipRect(app.renderer, &dump_clip);
    if (total_rows == 0) {
        app.text.draw(12, dumps_inner.x, dumps_inner.y, "Образы не выбраны", kMuted);
    }
    for (int i = 0; i < total_rows; ++i) {
        const float y = dumps_inner.y + float(i) * row_h - app.import_dump_scroll;
        if (y + row_h < dumps_inner.y || y > dumps_inner.y + dumps_inner.h) continue;
        const Rect row{dumps_inner.x, y, dumps_inner.w, row_h - 4.0f};
        if (app.ui_hover && row.contains(app.mouse_x, app.mouse_y))
            fill_rounded(app.renderer, row, 0.0f, gTheme.row_normal, gTheme.row_normal);
        std::string label;
        bool is_new = i >= existing_dumps;
        if (is_new) {
            const DumpFileSet& set = app.form.new_dumps[std::size_t(i - existing_dumps)];
            label = set.record.label.empty() ? "Диск " + std::to_string(i + 1) : set.record.label;
            label += " · " + (set.record.media == "cd" ? std::string("CD") : std::string("дискета"));
        } else {
            const DumpRecord& dump = existing_game->dumps[std::size_t(i)];
            label = (dump.label.empty() ? "Диск " + std::to_string(i + 1) : dump.label) + " · в базе";
        }
        app.text.draw_clipped(11, row.x + 8.0f, row.y + 6.0f, label, is_new ? kText : kMuted,
                              row.w - (is_new ? 42.0f : 14.0f));
        if (is_new) {
            const Rect remove_rect{row.x + row.w - 28.0f, row.y + 2.0f, 24.0f, 22.0f};
            app.text.draw_centered(14, remove_rect.x + 12.0f, remove_rect.y, "×", kRed, true);
            add_hotspot(app, remove_rect, "remove_new_dump", i - existing_dumps);
        }
    }
    SDL_SetRenderClipRect(app.renderer, nullptr);
    if (app.import_dump_max_scroll > 0.0f) {
        const float thumb_h = std::max(18.0f, dumps_inner.h * dumps_inner.h / (dumps_inner.h + app.import_dump_max_scroll));
        const float thumb_y = dumps_inner.y + (dumps_inner.h - thumb_h) * (app.import_dump_scroll / app.import_dump_max_scroll);
        fill_rounded(app.renderer, Rect{dumps_inner.x + dumps_inner.w + 4.0f, dumps_inner.y, 3.0f, dumps_inner.h}, 0.0f,
                     with_alpha(kBorder, 150), with_alpha(kBorder, 150));
        fill_rounded(app.renderer, Rect{dumps_inner.x + dumps_inner.w + 4.0f, thumb_y, 3.0f, thumb_h}, 0.0f,
                     kAccentDark, kAccentDark);
    }
    draw_button(app, Rect{dumps_panel.x + 12.0f, dumps_panel.y + dumps_panel.h - 42.0f, dumps_panel.w - 24.0f, 32.0f},
                "Добавить образы…", 0, false, "add_dumps");

    float status_y = 552.0f;
    if (!app.import_status.empty())
        draw_wrapped_text(app, app.import_status, 11, 356.0f, status_y, 760.0f, kMuted, 622.0f);
    app.text.draw(10, 356.0f, 602.0f, "Описание обязательно. ISO, CUE+BIN и дискеты распознаются автоматически.",
                  kFaint);
    draw_button(app, Rect{900.0f, 632.0f, 150.0f, 44.0f}, "Отмена", 0, false, "cancel_import");
    draw_button(app, Rect{1064.0f, 632.0f, 188.0f, 44.0f}, "Сохранить игру", 1, false, "save_game");
}

// ---------------------------------------------------------------------------
// File browser modal
// ---------------------------------------------------------------------------
void render_file_browser(App& app) {
    FileBrowser& fb = app.fb;
    fill_rect(app.renderer, Rect{0, 0, kWidth, kHeight}, SDL_Color{0, 0, 0, 150});
    const Rect panel{180.0f, 54.0f, 920.0f, 612.0f};
    fill_panel(app.renderer, panel, 14.0f, kPanel, kAccentDark, true);
    add_hotspot(app, Rect{0, 0, kWidth, kHeight}, "fb_block");

    app.text.draw(18, panel.x + 20.0f, panel.y + 14.0f, fb.title, kAccent, true);
    const Rect close_rect{panel.x + panel.w - 44.0f, panel.y + 10.0f, 32.0f, 30.0f};
    app.text.draw_centered(20, close_rect.x + 16.0f, close_rect.y - 2.0f, "×", kMuted, true);
    add_hotspot(app, close_rect, "fb_cancel");

    const Rect up_rect{panel.x + 20.0f, panel.y + 52.0f, 36.0f, 32.0f};
    fill_panel(app.renderer, up_rect, 7.0f, kPanelLight, kBorder, false);
    app.text.draw_centered(18, up_rect.x + 18.0f, up_rect.y + 1.0f, "..", kText, true);
    add_hotspot(app, up_rect, "fb_up");
    draw_edit_field(app, Rect{panel.x + 62.0f, panel.y + 52.0f, panel.w - 82.0f, 32.0f}, "", FIELD_FB_PATH,
                    "Путь к папке");

    const float drives_y = panel.y + 92.0f;
    int shown_drives = 0;
    for (int i = 0; i < int(app.fb_drives.size()) && shown_drives < 8; ++i, ++shown_drives) {
        std::string label = app.fb_drives[std::size_t(i)];
        if (label.size() > 3) label = label.substr(0, 2);
        const Rect drive_rect{panel.x + 20.0f + float(i) * 54.0f, drives_y, 48.0f, 26.0f};
        draw_button(app, drive_rect, label, 2, false, "fb_drive", i);
    }
    if (shown_drives > 0) {
        app.text.draw(10, panel.x + 20.0f + float(shown_drives) * 54.0f + 4.0f, drives_y + 6.0f,
                      "диски", kFaint);
    }

    const Rect list_rect{panel.x + 20.0f, panel.y + 128.0f, panel.w - 40.0f, panel.h - 128.0f - 62.0f};
    fb.list_rect = list_rect;
    fill_rounded(app.renderer, list_rect, 0.0f, gTheme.image_well_top, gTheme.image_well_bottom);
    SDL_Rect clip{int(list_rect.x), int(list_rect.y), int(list_rect.w), int(list_rect.h)};
    SDL_SetRenderClipRect(app.renderer, &clip);
    constexpr float row_height = 32.0f;
    const int visible_rows = std::max(1, int(list_rect.h / row_height));
    fb.scroll = std::clamp(fb.scroll, 0, std::max(0, int(fb.entries.size()) - visible_rows));
    if (fb.entries.empty()) {
        app.text.draw(13, list_rect.x + 16.0f, list_rect.y + 14.0f, "Папка пуста", kFaint);
    }
    for (int i = fb.scroll; i < int(fb.entries.size()) && i < fb.scroll + visible_rows + 1; ++i) {
        const FbEntry& entry = fb.entries[std::size_t(i)];
        const float y = list_rect.y + float(i - fb.scroll) * row_height;
        const Rect row{list_rect.x + 4.0f, y, list_rect.w - 8.0f, row_height - 3.0f};
        const bool selected = i == fb.selected;
        const bool marked = fb.multi.count(entry.path) > 0;
        const bool hovered = row.contains(app.mouse_x, app.mouse_y);
        if (selected || marked || hovered) {
            SDL_Color fill = selected ? gTheme.row_selected
                            : (marked ? gTheme.row_marked : gTheme.row_normal);
            fill_rounded(app.renderer, row, 0.0f, fill, fill);
        }
        if (entry.directory) {
            fill_rounded(app.renderer, Rect{row.x + 12.0f, row.y + 8.0f, 14.0f, 11.0f}, 0.0f, kAccentDark, kAccentDark);
            fill_rounded(app.renderer, Rect{row.x + 14.0f, row.y + 6.0f, 6.0f, 4.0f}, 0.0f, kAccentDark, kAccentDark);
        } else {
            fill_rounded(app.renderer, Rect{row.x + 12.0f, row.y + 8.0f, 14.0f, 14.0f}, 0.0f, kBorder, kBorder);
            if (marked) fill_rounded(app.renderer, Rect{row.x + 15.0f, row.y + 11.0f, 8.0f, 8.0f}, 0.0f, kGreen, kGreen);
            else if (selected && fb.mode == BrowseMode::Image)
                fill_rounded(app.renderer, Rect{row.x + 15.0f, row.y + 11.0f, 8.0f, 8.0f}, 0.0f, kAccent, kAccent);
        }
        app.text.draw_clipped(13, row.x + 36.0f, row.y + 4.0f, entry.name, entry.directory ? kBlue : kText,
                              row.w - 90.0f);
        if (entry.directory) app.text.draw_right(10, row.x + row.w - 10.0f, row.y + 7.0f, "папка", kFaint);
        add_hotspot(app, row, "fb_entry", i);
    }
    SDL_SetRenderClipRect(app.renderer, nullptr);
    if (fb.entries.size() > std::size_t(visible_rows)) {
        const Rect track{list_rect.x + list_rect.w + 6.0f, list_rect.y, 4.0f, list_rect.h};
        const ui::ScrollThumb thumb =
            ui::scroll_thumb(track.y, track.h, int(fb.entries.size()), visible_rows, fb.scroll);
        fill_rounded(app.renderer, track, 0.0f, with_alpha(kBorder, 150), with_alpha(kBorder, 150));
        fill_rounded(app.renderer, Rect{track.x, thumb.y, 4.0f, thumb.h}, 0.0f, kAccentDark, kAccentDark);
        // The bar is only four pixels wide, so accept presses on a wider
        // stripe: click jumps there, holding the button drags the thumb.
        add_hotspot(app, Rect{track.x - 4.0f, track.y, 12.0f, track.h}, "fb_scroll");
        fb.scroll_track = track;
    }

    const float footer_y = panel.y + panel.h - 46.0f;
    if (!fb.error.empty()) {
        app.text.draw_clipped(11, panel.x + 20.0f, footer_y - 22.0f, fb.error, kRed, panel.w - 40.0f);
    }
    app.text.draw(10, panel.x + 20.0f, footer_y + 10.0f,
                  "Найдено: " + std::to_string(fb.entries.size()) + (fb.mode == BrowseMode::Dumps
                                                                         ? " · выбрано: " + std::to_string(fb.multi.size())
                                                                         : ""),
                  kFaint);
    bool confirm_enabled = false;
    std::string confirm_label = "Выбрать";
    if (fb.mode == BrowseMode::Image) {
        confirm_enabled = fb.selected >= 0 && fb.selected < int(fb.entries.size()) &&
                          !fb.entries[std::size_t(fb.selected)].directory;
    } else if (fb.mode == BrowseMode::Dumps) {
        confirm_enabled = !fb.multi.empty();
        confirm_label = "Добавить (" + std::to_string(fb.multi.size()) + ")";
    } else {
        confirm_enabled = is_directory(fb.dir);
        confirm_label = "Выбрать папку";
    }
    draw_button(app, Rect{panel.x + panel.w - 20.0f - 170.0f, footer_y, 170.0f, 38.0f}, confirm_label, 1,
                !confirm_enabled, "fb_confirm");
    draw_button(app, Rect{panel.x + panel.w - 20.0f - 170.0f - 126.0f, footer_y, 116.0f, 38.0f}, "Отмена", 0, false,
                "fb_cancel");
}

// ---------------------------------------------------------------------------
// Toast, busy screen and frame composition
// ---------------------------------------------------------------------------
void render_toast(App& app) {
    if (app.toast.empty() || now_seconds() >= app.toast_until) return;
    const float width = std::min(900.0f, app.text.measure(13, app.toast) + 48.0f);
    const Rect box{(kWidth - width) * 0.5f, kHeight - 58.0f, width, 38.0f};
    fill_rounded(app.renderer, box, 0.0f, app.toast_error ? SDL_Color{86, 36, 36, 250} : gTheme.toast_fill,
                 app.toast_error ? SDL_Color{76, 30, 30, 250} : gTheme.toast_fill_bottom);
    fill_rounded(app.renderer, box, 0.0f, app.toast_error ? kRed : kAccent, app.toast_error ? kRed : kAccent);
    fill_rounded(app.renderer, box.inset(1.5f), 0.0f, app.toast_error ? SDL_Color{86, 36, 36, 250} : gTheme.toast_fill,
                 app.toast_error ? SDL_Color{76, 30, 30, 250} : gTheme.toast_fill_bottom);
    app.text.draw_centered(13, box.x + box.w * 0.5f, box.y + 9.0f, app.toast, kText);
}

void present_busy(App& app, const std::string& message) {
    if (!app.renderer) return;
    SDL_SetRenderDrawBlendMode(app.renderer, SDL_BLENDMODE_BLEND);
    fill_gradient(app.renderer, gTheme.background_top, gTheme.background_bottom);
    draw_background(app);
    const Rect panel{400.0f, 300.0f, 480.0f, 120.0f};
    fill_panel(app.renderer, panel, 14.0f, kPanel, kAccentDark, true);
    app.text.draw_centered(18, panel.x + panel.w * 0.5f, panel.y + 36.0f, message, kAccent, true);
    app.text.draw_centered(12, panel.x + panel.w * 0.5f, panel.y + 72.0f, "Пожалуйста, подождите…", kMuted);
    SDL_RenderPresent(app.renderer);
}

void render_gallery_overlay(App& app) {
    if (!app.gallery_overlay) return;
    if (app.screen != Screen::Game) {
        app.gallery_overlay = false;
        return;
    }
    if (app.gallery_list.empty()) {
        app.gallery_overlay = false;
        return;
    }
    app.gallery_index = std::clamp(app.gallery_index, 0, int(app.gallery_list.size()) - 1);
    const Rect panel{90.0f, 34.0f, 1100.0f, 652.0f};
    fill_panel(app.renderer, Rect{0.0f, 0.0f, kWidth, kHeight}, 0.0f,
               with_alpha(gTheme.background_bottom, 210), with_alpha(gTheme.background_bottom, 210), false);
    add_hotspot(app, Rect{0.0f, 0.0f, kWidth, kHeight}, "gallery_close");
    fill_panel(app.renderer, panel, 0.0f, kPanel, kAccentDark, true);
    add_hotspot(app, panel, "noop");
    app.text.draw_clipped(18, panel.x + 20.0f, panel.y + 14.0f, app.gallery_title, kText, panel.w - 100.0f, true);
    draw_button(app, Rect{panel.x + panel.w - 50.0f, panel.y + 10.0f, 36.0f, 34.0f}, "×", 2, false,
                "gallery_close");
    const Rect image_box{panel.x + 20.0f, panel.y + 56.0f, panel.w - 40.0f, panel.h - 156.0f};
    fill_panel(app.renderer, image_box, 0.0f, SDL_Color{6, 10, 18, 255}, kBorder, false);
    add_hotspot(app, image_box, "noop");
    const std::string& relative = app.gallery_list[std::size_t(app.gallery_index)];
    SDL_Texture* texture = texture_for(app, relative);
    if (texture) {
        auto it = app.textures.find(relative);
        const int tw = it == app.textures.end() ? 0 : it->second.width;
        const int th = it == app.textures.end() ? 0 : it->second.height;
        draw_texture_fit(app.renderer, texture, tw, th, image_box.inset(8.0f), 255);
    } else {
        app.text.draw_centered(14, image_box.x + image_box.w * 0.5f, image_box.y + image_box.h * 0.5f,
                               "Не удалось открыть скан", kMuted);
    }
    const float control_y = panel.y + panel.h - 84.0f;
    const bool multi = app.gallery_list.size() > 1;
    if (multi) {
        draw_button(app, Rect{panel.x + 20.0f, control_y, 150.0f, 38.0f}, "‹ Назад", 0, false, "gallery_prev");
        draw_button(app, Rect{panel.x + panel.w - 170.0f, control_y, 150.0f, 38.0f}, "Вперёд ›", 0, false,
                    "gallery_next");
    }
    std::string counter = std::to_string(app.gallery_index + 1) + " / " + std::to_string(app.gallery_list.size());
    if (app.gallery_index < int(app.gallery_captions.size()) && !app.gallery_captions[std::size_t(app.gallery_index)].empty())
        counter = app.gallery_captions[std::size_t(app.gallery_index)] + " · " + counter;
    app.text.draw_centered(14, panel.x + panel.w * 0.5f, control_y + 8.0f, counter, kText, true);
    app.text.draw_centered(11, panel.x + panel.w * 0.5f, panel.y + panel.h - 28.0f,
                           multi ? "Стрелки влево/вправо или колесо мыши — листать, Esc — закрыть"
                                 : "Esc — закрыть",
                           kFaint);
}

void render_settings_overlay(App& app) {
    if (!app.settings_overlay) return;
    const Rect panel{90.0f, 34.0f, 1100.0f, 640.0f};
    fill_panel(app.renderer, Rect{0.0f, 0.0f, kWidth, kHeight}, 0.0f,
               with_alpha(gTheme.background_bottom, 210), with_alpha(gTheme.background_bottom, 210), false);
    add_hotspot(app, Rect{0.0f, 0.0f, kWidth, kHeight}, "settings_close");
    fill_panel(app.renderer, panel, 0.0f, kPanel, kAccentDark, true);
    add_hotspot(app, panel, "noop");
    app.text.draw(22, panel.x + 28.0f, panel.y + 12.0f, "Настройки", kAccent, true);
    app.text.draw(11, panel.x + 28.0f, panel.y + 46.0f,
                  "Тема, параметры запуска эмулятора и горячая клавиша HUD — сохраняются автоматически", kMuted);
    draw_button(app, Rect{panel.x + panel.w - 52.0f, panel.y + 12.0f, 36.0f, 34.0f}, "×", 2, false,
                "settings_close");
    fill_rect(app.renderer, Rect{panel.x + 28.0f, panel.y + 76.0f, panel.w - 56.0f, 1.0f},
              with_alpha(kBorder, 200));
    draw_button(app, Rect{panel.x + panel.w - 146.0f, panel.y + panel.h - 44.0f, 118.0f, 32.0f}, "Готово", 1,
                false, "settings_close");
    app.text.draw(11, panel.x + 28.0f, panel.y + panel.h - 36.0f,
                  "Изменения применятся при следующем запуске игры из лаунчера", kFaint);

    const float col_w = (panel.w - 56.0f - 24.0f) * 0.5f;
    const float lx = panel.x + 28.0f;
    const float rx = lx + col_w + 24.0f;
    float y = panel.y + 88.0f;
    auto section = [&](float x, float yy, const std::string& title) {
        app.text.draw(10, x, yy, title, kAccent, true);
    };

    // ---- left column: appearance and HUD ---------------------------------
    section(lx, y, "ОФОРМЛЕНИЕ");
    const ThemeDefinition& theme = theme_definitions()[std::size_t(current_theme_index())];
    const Rect theme_card{lx, y + 18.0f, col_w, 112.0f};
    fill_panel(app.renderer, theme_card, 0.0f, kPanelLight, kBorder, false);
    add_hotspot(app, theme_card, "noop");
    app.text.draw_clipped(17, theme_card.x + 16.0f, theme_card.y + 10.0f, theme.name, kAccent,
                          theme_card.w - 170.0f, true);
    app.text.draw_clipped(11, theme_card.x + 16.0f, theme_card.y + 38.0f, theme.description, kMuted,
                          theme_card.w - 150.0f);
    {
        const SDL_Color* palette[4] = {&theme.colors.background_top, &theme.colors.panel_light,
                                       &theme.colors.accent, &theme.colors.accent_dark};
        const float sw = 22.0f, gap = 6.0f;
        const float sx = theme_card.x + theme_card.w - 16.0f - (4.0f * sw + 3.0f * gap);
        for (int i = 0; i < 4; ++i) {
            const Rect swatch{sx + float(i) * (sw + gap), theme_card.y + 12.0f, sw, sw};
            fill_rounded(app.renderer, swatch, 0.0f, kBorder, kBorder);
            fill_rounded(app.renderer, swatch.inset(1.0f), 0.0f, *palette[i], *palette[i]);
        }
    }
    draw_button(app, Rect{theme_card.x + 16.0f, theme_card.y + 70.0f, 148.0f, 30.0f}, "Список тем…", 0, false,
                "settings_theme_list");
    draw_button(app, Rect{theme_card.x + theme_card.w - 82.0f, theme_card.y + 70.0f, 32.0f, 30.0f}, "‹", 0,
                false, "settings_theme_step", -1);
    draw_button(app, Rect{theme_card.x + theme_card.w - 44.0f, theme_card.y + 70.0f, 32.0f, 30.0f}, "›", 0,
                false, "settings_theme_step", 1);
    y += 144.0f;

    section(lx, y, "HUD И ГОРЯЧАЯ КЛАВИША");
    const Rect key_card{lx, y + 18.0f, col_w, 108.0f};
    fill_panel(app.renderer, key_card, 0.0f, kPanelLight, app.hud_key_capture ? kAccent : kBorder, false);
    add_hotspot(app, key_card, "settings_hud_key");
    app.text.draw(11, key_card.x + 16.0f, key_card.y + 10.0f, "Вызов HUD", kMuted);
    const auto parsed_hotkey = parse_hotkey(app.settings.hud_key);
    const std::string hud_name = parsed_hotkey ? hotkey_name(*parsed_hotkey) : std::string("Ctrl+F1");
    app.text.draw(20, key_card.x + 16.0f, key_card.y + 28.0f,
                  app.hud_key_capture ? std::string("Нажмите сочетание…") : hud_name,
                  app.hud_key_capture ? kAccent : kText, true);
    app.text.draw(11, key_card.x + 16.0f, key_card.y + 74.0f,
                  app.hud_key_capture ? "Ctrl / Alt / Shift / Gui + клавиша · Esc — отмена"
                                      : "Кликните и нажмите новое сочетание; по умолчанию Ctrl+F1",
                  app.hud_key_capture ? kAccent : kFaint);
    y += 140.0f;

    section(lx, y, "ПРОЧЕЕ");
    draw_checkbox_toggle(app, Rect{lx, y + 20.0f, 360.0f, 30.0f}, "Счётчики производительности",
                         app.settings.perf_counters, "settings_perf");
    app.text.draw(11, lx, y + 64.0f, "--no-perf отключает сбор счётчиков и вкладку профайлера", kFaint);

    // ---- right column: machine and devices --------------------------------
    float ry = panel.y + 88.0f;
    section(rx, ry, "МАШИНА");
    app.text.draw(11, rx, ry + 20.0f, "Процессор", kMuted);
    draw_chip(app, Rect{rx, ry + 38.0f, 250.0f, 32.0f}, "Pentium II 233 МГц", app.settings.cpu != "333",
              "settings_cpu", 0);
    draw_chip(app, Rect{rx + 262.0f, ry + 38.0f, 250.0f, 32.0f}, "Pentium II 333 МГц",
              app.settings.cpu == "333", "settings_cpu", 1);
    ry += 80.0f;
    app.text.draw(11, rx, ry, "Память, МБ", kMuted);
    {
        const int mem[] = {8, 16, 32, 64, 128, 256, 512};
        const float cw_ = (col_w - 6.0f * 6.0f) / 7.0f;
        for (int i = 0; i < 7; ++i) {
            const int value = mem[i];
            draw_chip(app, Rect{rx + float(i) * (cw_ + 6.0f), ry + 18.0f, cw_, 30.0f}, std::to_string(value),
                      int(app.settings.memory_mb) == value, "settings_ram", value);
        }
    }
    ry += 60.0f;
    app.text.draw(11, rx, ry, "Частота шедулера, МГц", kMuted);
    app.text.draw_right(13, rx + col_w, ry - 2.0f, std::to_string(app.settings.sched_mhz) + " МГц", kAccent,
                        true);
    {
        const int presets[] = {32, 48, 64, 96, 128, 233, 333};
        const float cw_ = (col_w - 6.0f * 6.0f) / 7.0f;
        for (int i = 0; i < 7; ++i) {
            draw_chip(app, Rect{rx + float(i) * (cw_ + 6.0f), ry + 18.0f, cw_, 30.0f},
                      std::to_string(presets[i]), app.settings.sched_mhz == u32(presets[i]), "settings_sched",
                      presets[i]);
        }
    }
    draw_button(app, Rect{rx, ry + 56.0f, 72.0f, 28.0f}, "−8", 0, false, "settings_sched_step", -8);
    draw_button(app, Rect{rx + 80.0f, ry + 56.0f, 72.0f, 28.0f}, "+8", 0, false, "settings_sched_step", 8);
    app.text.draw(11, rx + 164.0f, ry + 64.0f, "4–1024 МГц · в HUD меняется на лету", kFaint);
    ry += 100.0f;
    section(rx, ry, "УСТРОЙСТВА");
    draw_checkbox_toggle(app, Rect{rx, ry + 20.0f, 240.0f, 30.0f}, "Звук AWE64", app.settings.audio_enabled,
                         "settings_audio");
    draw_checkbox_toggle(app, Rect{rx + 250.0f, ry + 20.0f, 262.0f, 30.0f}, "Voodoo Graphics",
                         app.settings.voodoo_enabled, "settings_voodoo");
    ry += 60.0f;
    app.text.draw(11, rx, ry, "Потоки Voodoo", kMuted);
    {
        const int threads[] = {1, 2, 3, 4, 6, 8};
        for (int i = 0; i < 6; ++i) {
            draw_chip(app, Rect{rx + float(i) * 78.0f, ry + 18.0f, 72.0f, 28.0f}, std::to_string(threads[i]),
                      app.settings.voodoo_threads == unsigned(threads[i]), "settings_threads", threads[i]);
        }
    }
    ry += 58.0f;
    app.text.draw(11, rx, ry, "--no-voodoo отключает 3D-ускоритель; потоки задаёт --voodoo-threads", kFaint);
}

void render_theme_overlay(App& app) {
    if (!app.theme_overlay) return;
    const std::vector<ThemeDefinition>& definitions = theme_definitions();
    const int selected = current_theme_index();
    const Rect panel{150.0f, 76.0f, 980.0f, 568.0f};
    fill_panel(app.renderer, Rect{0.0f, 0.0f, kWidth, kHeight}, 0.0f,
               with_alpha(gTheme.background_bottom, 210), with_alpha(gTheme.background_bottom, 210), false);
    add_hotspot(app, Rect{0.0f, 0.0f, kWidth, kHeight}, "theme_close");
    fill_panel(app.renderer, panel, 0.0f, kPanel, kAccentDark, true);
    add_hotspot(app, panel, "noop");
    app.text.draw(22, panel.x + 24.0f, panel.y + 14.0f, "Тема оформления", kAccent, true);
    app.text.draw(11, panel.x + 24.0f, panel.y + 44.0f,
                  "Применяется сразу и сохраняется в настройках", kMuted);
    draw_button(app, Rect{panel.x + panel.w - 52.0f, panel.y + 12.0f, 36.0f, 34.0f}, "×", 2, false,
                "theme_close");
    const float row_x = panel.x + 24.0f;
    const float row_w = panel.w - 48.0f;
    const float row_h = 80.0f;
    const float gap = 9.0f;
    float y = panel.y + 64.0f;
    for (std::size_t i = 0; i < definitions.size(); ++i) {
        const ThemeDefinition& definition = definitions[i];
        const Rect row{row_x, y, row_w, row_h};
        const bool is_selected = int(i) == selected;
        const bool hovered = row.contains(app.mouse_x, app.mouse_y);
        fill_panel(app.renderer, row, 0.0f, is_selected ? kPanelLight : kPanel,
                   is_selected ? kAccent : (hovered ? kAccentDark : kBorder), false);
        if (is_selected) fill_rect(app.renderer, Rect{row.x, row.y, 4.0f, row.h}, kAccent);
        app.text.draw_clipped(17, row.x + 18.0f, row.y + 8.0f, definition.name,
                              is_selected ? kAccent : kText, row.w - 180.0f, true);
        app.text.draw_clipped(11, row.x + 18.0f, row.y + 39.0f, definition.description, kMuted,
                              row.w - 180.0f);
        const float sw = 26.0f, sw_gap = 7.0f;
        const float total = 4.0f * sw + 3.0f * sw_gap;
        const float sx = row.x + row.w - total - 16.0f;
        const float sy = row.y + (row.h - sw) * 0.5f;
        const SDL_Color* palette[4] = {&definition.colors.background_top, &definition.colors.panel_light,
                                       &definition.colors.accent, &definition.colors.accent_dark};
        for (int s = 0; s < 4; ++s) {
            const Rect chip{sx + float(s) * (sw + sw_gap), sy, sw, sw};
            fill_rounded(app.renderer, chip, 0.0f, kBorder, kBorder);
            fill_rounded(app.renderer, chip.inset(1.0f), 0.0f, *palette[s], *palette[s]);
        }
        add_hotspot(app, row, "theme_select", int(i));
        y += row_h + gap;
    }
    app.text.draw_centered(11, panel.x + panel.w * 0.5f, panel.y + panel.h - 28.0f,
                           "Клик — применить · стрелки или колесо — листать · Esc — закрыть", kFaint);
}

void render_hdd_create_overlay(App& app) {
    if (!app.hdd_create_overlay) return;
    const Rect panel{440.0f, 192.0f, 400.0f, 336.0f};
    fill_panel(app.renderer, Rect{0.0f, 0.0f, kWidth, kHeight}, 0.0f,
               with_alpha(gTheme.background_bottom, 210), with_alpha(gTheme.background_bottom, 210), false);
    add_hotspot(app, Rect{0.0f, 0.0f, kWidth, kHeight}, "hdd_create_close");
    fill_panel(app.renderer, panel, 0.0f, kPanel, kAccentDark, true);
    add_hotspot(app, panel, "noop");
    app.text.draw(17, panel.x + 24.0f, panel.y + 14.0f, "Новый жёсткий диск", kAccent, true);
    draw_button(app, Rect{panel.x + panel.w - 52.0f, panel.y + 12.0f, 36.0f, 34.0f}, "×", 2, false,
                "hdd_create_close");

    const float row_x = panel.x + 24.0f;
    const float row_w = panel.w - 48.0f;
    float y = panel.y + 66.0f;
    app.text.draw(15, row_x, y, "Размер образа: " + format_mb(std::uint64_t(app.hdd_create_mb)), kText, true);
    y += 30.0f;
    const Rect track{row_x, y, row_w, 20.0f};
    app.hdd_slider_track = track;
    draw_slider(app, track, hdd_slider_from_size(app.hdd_create_mb), "hdd_slider");
    y += 26.0f;
    app.text.draw(10, row_x, y, "16 МБ", kFaint);
    app.text.draw_right(10, row_x + row_w, y, "8 ГБ", kFaint);
    y += 20.0f;
    // Same translation the ATA layer and the Award BIOS autodetect use:
    // 16 heads, 63 sectors per track, cylinders = ceil(sectors / 1008),
    // capped at 16383 cylinders — the classic BIOS CHS barrier.
    const std::uint64_t bytes = std::uint64_t(app.hdd_create_mb) * 1024 * 1024;
    const std::uint64_t sectors = std::uint64_t(app.hdd_create_mb) * 2048;
    const std::uint64_t cylinders = std::min<std::uint64_t>(16383, (sectors + 1007) / 1008);
    const HddFormatPlan plan = plan_hdd_format(bytes);
    app.text.draw(11, row_x, y,
                  "BIOS определит: CHS " + std::to_string(cylinders) + "×16×63 (LBA) · " +
                      (plan.valid ? plan.filesystem : "—"),
                  kMuted);
    y += 26.0f;
    draw_edit_field(app, Rect{row_x, y, row_w, 46.0f}, "Имя файла", FIELD_HDD_NAME, "oldbox-hdd-512mb");
    y += 60.0f;
    draw_wrapped_text(app,
                      "Диск сразу размечен и отформатирован, как после FDISK + FORMAT C: — "
                      "карточка показывает свободное место, игры ставятся без FDISK/FORMAT. "
                      "Меньше 48 МБ — FAT16: по спецификации FAT32 нужно 65525 кластеров. "
                      "Файл сохраняется в assets\\hdd и сразу появляется в списке выше.",
                      10, row_x, y, row_w, kMuted, panel.y + panel.h - 66.0f);
    draw_button(app, Rect{row_x, panel.y + panel.h - 58.0f, 170.0f, 38.0f}, "Создать", 1, false,
                "hdd_create_confirm");
    draw_button(app, Rect{row_x + row_w - 170.0f, panel.y + panel.h - 58.0f, 170.0f, 38.0f}, "Отмена", 0,
                false, "hdd_create_close");
}

void render_frame(App& app) {
    app.hotspots.clear();
    SDL_SetRenderDrawBlendMode(app.renderer, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(app.renderer, gTheme.background_bottom.r, gTheme.background_bottom.g,
                           gTheme.background_bottom.b, 255);
    SDL_RenderClear(app.renderer);
    draw_background(app);
    // Only the topmost layer follows the pointer: with a modal or an overlay
    // open, the covered screen must freeze its hover highlights (its clicks
    // are swallowed by the overlay blocker anyway).
    app.ui_hover = !app.fb.open && !app.gallery_overlay && !app.theme_overlay && !app.hdd_create_overlay &&
                   !app.settings_overlay;
    if (app.screen == Screen::Library) render_library(app);
    else if (app.screen == Screen::Game) render_game(app);
    else render_import(app);
    if (app.fb.open) {
        app.ui_hover = true;
        render_file_browser(app);
    }
    if (app.gallery_overlay) {
        app.ui_hover = true;
        render_gallery_overlay(app);
    }
    if (app.settings_overlay) {
        app.ui_hover = true;
        render_settings_overlay(app);
    }
    if (app.theme_overlay) {
        app.ui_hover = true;
        render_theme_overlay(app);
    }
    if (app.hdd_create_overlay) {
        app.ui_hover = true;
        render_hdd_create_overlay(app);
    }
    app.ui_hover = true;
    render_toast(app);
    SDL_RenderPresent(app.renderer);
}

// ---------------------------------------------------------------------------
// Actions and input
// ---------------------------------------------------------------------------
std::string parent_directory(const std::string& path) {
    const fs::path parent = fs::path(path).parent_path();
    return parent.empty() ? path : parent.string();
}

void close_browser(App& app) {
    clear_active(app);
    app.fb.open = false;
    app.fb.scroll_drag = false;
    app.fb.multi.clear();
    app.fb.error.clear();
}

void cycle_floppy(App& app, int direction) {
    std::vector<int> options;
    options.push_back(-1);
    for (int candidate : boot_candidates(app)) options.push_back(candidate);
    int current = 0;
    for (int i = 0; i < int(options.size()); ++i)
        if (options[std::size_t(i)] == app.floppy_choice) { current = i; break; }
    current = (current + direction + int(options.size())) % int(options.size());
    app.floppy_choice = options[std::size_t(current)];
}

void browser_activate(App& app, int index) {
    if (index < 0 || index >= int(app.fb.entries.size())) return;
    const FbEntry entry = app.fb.entries[std::size_t(index)];
    if (entry.directory) {
        app.fb.selected = index;
        browse_to(app, entry.path);
        return;
    }
    app.fb.selected = index;
    if (app.fb.mode == BrowseMode::Dumps) {
        if (app.fb.multi.count(entry.path)) app.fb.multi.erase(entry.path);
        else app.fb.multi.insert(entry.path);
    }
}

void browser_confirm(App& app) {
    if (!app.fb.open) return;
    if (app.fb.mode == BrowseMode::Image) {
        if (app.fb.selected < 0 || app.fb.selected >= int(app.fb.entries.size())) return;
        const FbEntry entry = app.fb.entries[std::size_t(app.fb.selected)];
        if (entry.directory) { browse_to(app, entry.path); return; }
        const int field = app.fb.image_field;
        close_browser(app);
        apply_scan_choice(app, entry.path, field);
    } else if (app.fb.mode == BrowseMode::Dumps) {
        if (app.fb.multi.empty()) return;
        std::vector<std::string> paths(app.fb.multi.begin(), app.fb.multi.end());
        close_browser(app);
        add_dumps_from_paths(app, paths);
    } else {
        const std::string folder = app.fb.dir;
        close_browser(app);
        apply_folder_choice(app, folder);
    }
}

void cancel_import(App& app) {
    const int back_game = app.import_edit ? app.editing_game : -1;
    clear_active(app);
    reset_import_form(app);
    app.import_edit = false;
    app.editing_game = -1;
    if (back_game >= 0 && back_game < int(app.library.games.size())) {
        app.selected_game = back_game;
        configure_game_targets(app, back_game);
        app.screen = Screen::Game;
    } else {
        app.screen = Screen::Library;
    }
}

// Jump the file browser scroll so the scrollbar thumb centres on the pointer;
// also the drag update while the button is held.
void fb_scroll_jump(App& app, float pointer_y) {
    if (!app.fb.open) return;
    const float row_height = 32.0f;
    const int visible = std::max(1, int(app.fb.list_rect.h / row_height));
    if (app.fb.entries.size() <= std::size_t(visible)) return;
    app.fb.scroll = ui::scroll_rows_for_track_y(app.fb.scroll_track.y, app.fb.scroll_track.h,
                                                int(app.fb.entries.size()), visible, pointer_y);
}

// Applies a new size in the "create empty HDD" dialog.  While the name field
// still holds the auto-generated name for the previous size (or nothing), it
// follows the size; a name typed by the user is left alone.
void set_hdd_size(App& app, int size_mb) {
    if (size_mb < kHddSliderMinMb) size_mb = kHddSliderMinMb;
    if (size_mb > kHddSliderMaxMb) size_mb = kHddSliderMaxMb;
    if (size_mb == app.hdd_create_mb) return;
    const std::string previous_default = hdd_default_name(app.hdd_create_mb);
    app.hdd_create_mb = size_mb;
    if (app.hdd_create_name.empty() || app.hdd_create_name == previous_default)
        app.hdd_create_name = hdd_default_name(size_mb);
}

// Same mapping the slider widget uses to place its knob, so a click or a
// drag lands the knob exactly under the pointer.
void set_hdd_size_from_pointer(App& app) {
    const Rect& track = app.hdd_slider_track;
    constexpr float knob_r = 10.0f;
    const float usable = track.w - 2.0f * knob_r;
    const float t = usable <= 1.0f ? 0.0f : (app.mouse_x - track.x - knob_r) / usable;
    set_hdd_size(app, hdd_size_from_slider(t));
}

// Re-scans assets\hdd, keeping the current choice valid.
void refresh_hdds(App& app) {
    app.hdds = discover_hdd_assets(app.assets_dir);
    if (app.hdd_choice >= int(app.hdds.size())) app.hdd_choice = int(app.hdds.size()) - 1;
}

void confirm_hdd_create(App& app) {
    std::string name = sanitize_hdd_file_name(app.hdd_create_name);
    if (name.empty()) name = hdd_default_name(app.hdd_create_mb);
    const std::string hdd_dir = (fs::path(app.assets_dir) / "hdd").string();
    const std::string final_name = unique_hdd_file_name(hdd_dir, name);
    if (final_name.empty()) {
        set_toast(app, "Не удалось подобрать имя файла в " + hdd_dir, true);
        return;
    }
    const std::string path = (fs::path(hdd_dir) / final_name).string();
    const std::uint64_t bytes = std::uint64_t(app.hdd_create_mb) * 1024 * 1024;
    std::string error;
    if (!create_formatted_hdd(path, bytes, error)) {
        set_toast(app, error.empty() ? "Не удалось создать образ " + final_name : error, true);
        return;
    }
    app.hdd_create_overlay = false;
    clear_active(app);
    refresh_hdds(app);
    for (int i = 0; i < int(app.hdds.size()); ++i) {
        if (app.hdds[std::size_t(i)].path == path) {
            app.hdd_choice = i;
            break;
        }
    }
    set_toast(app, "Создан " + final_name + " (" + format_mb(app.hdd_create_mb) + ", " +
                       plan_hdd_format(bytes).filesystem + ")");
}

void dispatch_action(App& app, const std::string& action, int index) {
    if (action == "open_game") {
        open_game(app, index);
    } else if (action == "back_library") {
        clear_active(app);
        app.gallery_overlay = false;
        app.theme_overlay = false;
        app.settings_overlay = false;
        app.hud_key_capture = false;
        app.hdd_create_overlay = false;
        app.screen = Screen::Library;
    } else if (action == "gallery_open") {
        open_gallery(app, index);
    } else if (action == "scan_open") {
        if (app.selected_game >= 0 && app.selected_game < int(app.library.games.size())) {
            const GameRecord& game = app.library.games[std::size_t(app.selected_game)];
            open_scan_viewer(app, app.scan_trio, app.scan_trio_captions, game.title, index);
        }
    } else if (action == "gallery_close") {
        app.gallery_overlay = false;
    } else if (action == "gallery_prev") {
        gallery_step(app, -1);
    } else if (action == "gallery_next") {
        gallery_step(app, 1);
    } else if (action == "theme_open") {
        clear_active(app);
        app.gallery_overlay = false;
        app.theme_overlay = true;
    } else if (action == "theme_close") {
        app.theme_overlay = false;
    } else if (action == "theme_select") {
        select_theme(app, index);
    } else if (action == "settings_open") {
        clear_active(app);
        app.gallery_overlay = false;
        app.theme_overlay = false;
        app.hdd_create_overlay = false;
        app.settings_overlay = true;
        app.hud_key_capture = false;
    } else if (action == "settings_close") {
        app.settings_overlay = false;
        app.hud_key_capture = false;
    } else if (action == "settings_theme_list") {
        app.theme_overlay = true;
    } else if (action == "settings_theme_step") {
        theme_step(app, index);
    } else if (action == "settings_hud_key") {
        app.hud_key_capture = !app.hud_key_capture;
    } else if (action == "settings_cpu") {
        app.settings.cpu = index == 1 ? "333" : "233";
        save_settings(app.settings_path, app.settings);
    } else if (action == "settings_ram") {
        app.settings.memory_mb = unsigned(std::clamp(index, 8, 512));
        save_settings(app.settings_path, app.settings);
    } else if (action == "settings_sched") {
        app.settings.sched_mhz = unsigned(std::clamp(index, 4, 1024));
        save_settings(app.settings_path, app.settings);
    } else if (action == "settings_sched_step") {
        const int next = std::clamp(int(app.settings.sched_mhz) + index, 4, 1024);
        app.settings.sched_mhz = unsigned(next);
        save_settings(app.settings_path, app.settings);
    } else if (action == "settings_threads") {
        app.settings.voodoo_threads = unsigned(std::clamp(index, 1, 8));
        save_settings(app.settings_path, app.settings);
    } else if (action == "settings_audio") {
        app.settings.audio_enabled = !app.settings.audio_enabled;
        save_settings(app.settings_path, app.settings);
    } else if (action == "settings_voodoo") {
        app.settings.voodoo_enabled = !app.settings.voodoo_enabled;
        save_settings(app.settings_path, app.settings);
    } else if (action == "settings_perf") {
        app.settings.perf_counters = !app.settings.perf_counters;
        save_settings(app.settings_path, app.settings);
    } else if (action == "hdd_create_open") {
        clear_active(app);
        app.gallery_overlay = false;
        app.theme_overlay = false;
        app.settings_overlay = false;
        if (app.hdd_create_name.empty()) app.hdd_create_name = hdd_default_name(app.hdd_create_mb);
        app.hdd_create_overlay = true;
    } else if (action == "hdd_create_close") {
        app.hdd_create_overlay = false;
        clear_active(app);
    } else if (action == "hdd_create_confirm") {
        confirm_hdd_create(app);
    } else if (action == "hdd_slider") {
        // Jump to the pressed position and remember the grab; motion events
        // keep moving the knob until the button is released.
        set_hdd_size_from_pointer(app);
        app.hdd_slider_drag = true;
    } else if (action == "toggle_cd_only") {
        app.cd_only = !app.cd_only;
        app.settings.cd_only = app.cd_only;
        app.grid_scroll = 0.0f;
    } else if (action == "noop") {
        // Click-blocker overlay element.
    } else if (action == "import_new") {
        open_import_new(app);
    } else if (action == "import_edit") {
        open_import_edit(app, app.selected_game);
    } else if (action == "folder_pick") {
        open_file_browser(app, BrowseMode::Folder, -1, "Папка с образами");
    } else if (action == "focus_search") {
        focus_field(app, FIELD_SEARCH);
    } else if (action == "focus_field") {
        focus_field(app, index);
    } else if (action == "toggle") {
        if (index == 0) app.form.req_dos = !app.form.req_dos;
        else if (index == 1) app.form.req_win95 = !app.form.req_win95;
        else if (index == 2) app.form.requires_hdd = !app.form.requires_hdd;
    } else if (action == "pick_scan") {
        static const char* titles[3] = {"Выберите обложку", "Выберите заднюю обложку", "Выберите скан диска"};
        open_file_browser(app, BrowseMode::Image, index, titles[std::clamp(index, 0, 2)]);
    } else if (action == "clear_scan") {
        clear_scan_slot(app, index);
    } else if (action == "fetch_wiki") {
        fetch_wikipedia_into_form(app);
    } else if (action == "add_dumps") {
        open_file_browser(app, BrowseMode::Dumps, -1, "Выберите образы (ISO, CUE+BIN, дискеты)");
    } else if (action == "remove_new_dump") {
        if (index >= 0 && index < int(app.form.new_dumps.size()))
            app.form.new_dumps.erase(app.form.new_dumps.begin() + index);
    } else if (action == "save_game") {
        save_import(app);
    } else if (action == "cancel_import") {
        cancel_import(app);
    } else if (action == "hdd") {
        app.hdd_choice = index - 1;
    } else if (action == "floppy_prev") {
        cycle_floppy(app, -1);
    } else if (action == "floppy_next") {
        cycle_floppy(app, 1);
    } else if (action == "primary_dump") {
        select_primary_dump(app, index);
    } else if (action == "disc_scan") {
        if (app.selected_game >= 0 && app.selected_game < int(app.library.games.size())) {
            app.disc_scan_index = index;
            if (index >= 0 && index < int(app.library.games[std::size_t(app.selected_game)].dumps.size()))
                select_primary_dump(app, index);
        }
    } else if (action == "remove_extra_disc") {
        remove_extra_disc(app, index);
    } else if (action == "play") {
        launch_game(app);
    } else if (action == "copy_cmd") {
        if (SDL_SetClipboardText(app.plan.command_line.c_str()))
            set_toast(app, "Команда скопирована в буфер обмена");
        else
            set_toast(app, "Не удалось скопировать команду", true);
    } else if (action == "fb_entry") {
        browser_activate(app, index);
    } else if (action == "fb_up") {
        const std::string parent = parent_directory(app.fb.dir);
        if (parent != app.fb.dir) browse_to(app, parent);
    } else if (action == "fb_drive") {
        if (index >= 0 && index < int(app.fb_drives.size())) browse_to(app, app.fb_drives[std::size_t(index)]);
    } else if (action == "fb_confirm") {
        browser_confirm(app);
    } else if (action == "fb_cancel") {
        close_browser(app);
    } else if (action == "fb_scroll") {
        // Jump to the pressed position and remember the grab; motion events
        // keep re-centring the thumb until the button is released.
        fb_scroll_jump(app, app.mouse_y);
        app.fb.scroll_drag = true;
    } else if (action == "fb_block") {
        // Modal blocker; intentionally swallows clicks on the screen below.
    }
}

void handle_mouse_click(App& app, float x, float y) {
    for (auto it = app.hotspots.rbegin(); it != app.hotspots.rend(); ++it) {
        if (!it->rect.contains(x, y)) continue;
        if (it->action.rfind("focus", 0) != 0) clear_active(app);
        dispatch_action(app, it->action, it->index);
        return;
    }
    clear_active(app);
}

void handle_mouse_wheel(App& app, float wheel_y, bool ctrl) {
    if (app.hdd_create_overlay) {
        // Over the slider the wheel fine-tunes the size in 16 MB steps,
        // matching the slider snap.
        if (app.hdd_slider_track.contains(app.mouse_x, app.mouse_y))
            set_hdd_size(app, app.hdd_create_mb + (wheel_y > 0.0f ? -kHddSliderStepMb : kHddSliderStepMb));
        return;
    }
    if (app.theme_overlay) {
        theme_step(app, wheel_y > 0.0f ? -1 : 1);
        return;
    }
    if (app.gallery_overlay) {
        gallery_step(app, wheel_y > 0.0f ? -1 : 1);
        return;
    }
    if (app.fb.open) {
        const float row_height = 32.0f;
        const int visible = std::max(1, int(app.fb.list_rect.h / row_height));
        const int max_scroll = std::max(0, int(app.fb.entries.size()) - visible);
        app.fb.scroll = std::clamp(app.fb.scroll - int(wheel_y * 2.0f), 0, max_scroll);
        return;
    }
    if (app.screen == Screen::Library) {
        if (ctrl) {
            zoom_library_grid(app, wheel_y);
            return;
        }
        app.grid_scroll = std::clamp(app.grid_scroll - wheel_y * 72.0f, 0.0f, app.grid_max_scroll);
    } else if (app.screen == Screen::Game) {
        if (app.game_desc_rect.contains(app.mouse_x, app.mouse_y))
            app.game_desc_scroll = std::clamp(app.game_desc_scroll - wheel_y * 48.0f, 0.0f, app.game_desc_max_scroll);
        else if (app.game_dump_rect.contains(app.mouse_x, app.mouse_y))
            app.game_dump_scroll = std::clamp(app.game_dump_scroll - wheel_y * 36.0f, 0.0f, app.game_dump_max_scroll);
    } else if (app.screen == Screen::Import) {
        if (app.import_desc_rect.contains(app.mouse_x, app.mouse_y))
            app.import_desc_scroll = std::clamp(app.import_desc_scroll - wheel_y * 48.0f, 0.0f,
                                                app.import_desc_max_scroll);
        else if (app.import_dump_panel_rect.contains(app.mouse_x, app.mouse_y))
            app.import_dump_scroll = std::clamp(app.import_dump_scroll - wheel_y * 30.0f, 0.0f,
                                                app.import_dump_max_scroll);
    }
}

std::size_t utf8_prev(const std::string& text, std::size_t pos) {
    if (pos == 0) return 0;
    --pos;
    while (pos > 0 && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) --pos;
    return pos;
}

std::size_t utf8_next(const std::string& text, std::size_t pos) {
    if (pos >= text.size()) return text.size();
    ++pos;
    while (pos < text.size() && (static_cast<unsigned char>(text[pos]) & 0xC0) == 0x80) ++pos;
    return pos;
}

void insert_into_active(App& app, const std::string& raw) {
    if (!app.active.text) return;
    std::string insert;
    for (std::uint32_t cp : ui::decode_utf8(raw)) {
        if (app.active.numeric && (cp < '0' || cp > '9')) continue;
        if (!app.active.multiline && (cp == '\n' || cp == '\r')) continue;
        insert += ui::encode_utf8(cp);
    }
    if (insert.empty()) return;
    const std::size_t caret = std::min(app.active.caret, app.active.text->size());
    app.active.text->insert(caret, insert);
    app.active.caret = caret + insert.size();
}

void handle_text_input(App& app, const char* text) {
    if (!app.active.text || !text) return;
    insert_into_active(app, text);
}

void handle_key_down(App& app, const SDL_KeyboardEvent& key) {
    const bool ctrl = (key.mod & SDL_KMOD_CTRL) != 0;
    if (app.hdd_create_overlay && !app.active.text) {
        // Only when the name field is not focused: while it is, the keys go
        // into the field and Esc first returns the focus from the field.
        if (key.key == SDLK_ESCAPE) {
            app.hdd_create_overlay = false;
        } else if (key.key == SDLK_RETURN || key.key == SDLK_KP_ENTER) {
            confirm_hdd_create(app);
        } else if (key.key == SDLK_LEFT) {
            set_hdd_size(app, app.hdd_create_mb - kHddSliderStepMb);
        } else if (key.key == SDLK_RIGHT) {
            set_hdd_size(app, app.hdd_create_mb + kHddSliderStepMb);
        }
        return;
    }
    if (app.theme_overlay) {
        if (key.key == SDLK_ESCAPE) app.theme_overlay = false;
        else if (key.key == SDLK_UP || key.key == SDLK_LEFT) theme_step(app, -1);
        else if (key.key == SDLK_DOWN || key.key == SDLK_RIGHT || key.key == SDLK_SPACE)
            theme_step(app, 1);
        return;
    }
    if (app.settings_overlay) {
        if (app.hud_key_capture) {
            const bool alt = (key.mod & SDL_KMOD_ALT) != 0;
            const bool shift = (key.mod & SDL_KMOD_SHIFT) != 0;
            const bool gui = (key.mod & SDL_KMOD_GUI) != 0;
            if (key.scancode == SDL_SCANCODE_ESCAPE && !ctrl && !alt && !shift && !gui) {
                app.hud_key_capture = false;
                return;
            }
            const auto made = make_hotkey(int(key.scancode), ctrl, alt, shift, gui);
            if (made) {
                app.settings.hud_key = hotkey_name(*made);
                app.hud_key_capture = false;
                save_settings(app.settings_path, app.settings);
                set_toast(app, "Хоткей HUD: " + app.settings.hud_key);
            }
            return;
        }
        if (key.key == SDLK_ESCAPE) app.settings_overlay = false;
        return;
    }
    if (app.gallery_overlay) {
        if (key.key == SDLK_ESCAPE || key.key == SDLK_BACKSPACE) app.gallery_overlay = false;
        else if (key.key == SDLK_LEFT || key.key == SDLK_PAGEUP) gallery_step(app, -1);
        else if (key.key == SDLK_RIGHT || key.key == SDLK_PAGEDOWN || key.key == SDLK_SPACE)
            gallery_step(app, 1);
        return;
    }
    if (app.active.text) {
        std::string* text = app.active.text;
        std::size_t caret = std::min(app.active.caret, text->size());
        if (ctrl && key.key == SDLK_V) {
            if (char* clip = SDL_GetClipboardText()) {
                insert_into_active(app, clip);
                SDL_free(clip);
            }
            return;
        }
        switch (key.key) {
            case SDLK_BACKSPACE:
                if (caret > 0) {
                    const std::size_t previous = utf8_prev(*text, caret);
                    text->erase(previous, caret - previous);
                    app.active.caret = previous;
                }
                return;
            case SDLK_DELETE:
                if (caret < text->size()) {
                    const std::size_t next = utf8_next(*text, caret);
                    text->erase(caret, next - caret);
                }
                return;
            case SDLK_LEFT:
                app.active.caret = utf8_prev(*text, caret);
                return;
            case SDLK_RIGHT:
                app.active.caret = utf8_next(*text, caret);
                return;
            case SDLK_HOME:
                app.active.caret = 0;
                return;
            case SDLK_END:
                app.active.caret = text->size();
                return;
            case SDLK_ESCAPE:
                if (app.active.path_mode) app.fb.path_edit = app.fb.dir;
                clear_active(app);
                return;
            case SDLK_RETURN:
                if (app.active.path_mode) {
                    const std::string path = app.fb.path_edit;
                    clear_active(app);
                    browse_to(app, path);
                } else if (app.active.multiline) {
                    insert_into_active(app, "\n");
                } else if (text == &app.search) {
                    if (!app.visible_games.empty()) {
                        const int target = app.visible_games.front();
                        clear_active(app);
                        open_game(app, target);
                    } else {
                        clear_active(app);
                    }
                } else {
                    clear_active(app);
                }
                return;
            default:
                return;
        }
    }

    if (!ctrl && app.fb.open) {
        const int visible = std::max(1, int(app.fb.list_rect.h / 32.0f));
        if (key.key == SDLK_UP) {
            app.fb.selected = std::max(0, app.fb.selected - 1);
            if (app.fb.selected < app.fb.scroll) app.fb.scroll = app.fb.selected;
        } else if (key.key == SDLK_DOWN) {
            app.fb.selected = std::min(int(app.fb.entries.size()) - 1, app.fb.selected + 1);
            if (app.fb.selected >= app.fb.scroll + visible) app.fb.scroll = app.fb.selected - visible + 1;
        } else if (key.key == SDLK_PAGEUP) {
            app.fb.scroll = std::max(0, app.fb.scroll - visible);
            app.fb.selected = std::max(0, app.fb.selected - visible);
        } else if (key.key == SDLK_PAGEDOWN) {
            app.fb.scroll = std::min(std::max(0, int(app.fb.entries.size()) - visible), app.fb.scroll + visible);
            app.fb.selected = std::min(int(app.fb.entries.size()) - 1, app.fb.selected + visible);
        } else if (key.key == SDLK_RETURN) {
            if (app.fb.selected >= 0 && app.fb.selected < int(app.fb.entries.size())) {
                const FbEntry entry = app.fb.entries[std::size_t(app.fb.selected)];
                if (!entry.directory && app.fb.mode == BrowseMode::Image) browser_confirm(app);
                else browser_activate(app, app.fb.selected);
            }
        } else if (key.key == SDLK_SPACE) {
            if (app.fb.selected >= 0 && app.fb.selected < int(app.fb.entries.size()) &&
                !app.fb.entries[std::size_t(app.fb.selected)].directory)
                browser_activate(app, app.fb.selected);
        } else if (key.key == SDLK_BACKSPACE) {
            const std::string parent = parent_directory(app.fb.dir);
            if (parent != app.fb.dir) browse_to(app, parent);
        } else if (key.key == SDLK_ESCAPE) {
            close_browser(app);
        }
        return;
    }

    if (key.key == SDLK_ESCAPE) {
        if (app.screen == Screen::Game) {
            app.screen = Screen::Library;
        } else if (app.screen == Screen::Import) {
            cancel_import(app);
        }
        return;
    }
    if (app.screen == Screen::Library) {
        if (app.visible_games.empty()) return;
        int pos = 0;
        for (int i = 0; i < int(app.visible_games.size()); ++i)
            if (app.visible_games[std::size_t(i)] == app.selected_game) { pos = i; break; }
        const int columns = app.grid_cols;
        if (key.key == SDLK_LEFT) pos -= 1;
        else if (key.key == SDLK_RIGHT) pos += 1;
        else if (key.key == SDLK_UP) pos -= columns;
        else if (key.key == SDLK_DOWN) pos += columns;
        else if (key.key == SDLK_HOME) pos = 0;
        else if (key.key == SDLK_END) pos = int(app.visible_games.size()) - 1;
        else if (key.key == SDLK_PAGEUP) app.grid_scroll = std::max(0.0f, app.grid_scroll - app.grid_rect.h);
        else if (key.key == SDLK_PAGEDOWN)
            app.grid_scroll = std::min(app.grid_max_scroll, app.grid_scroll + app.grid_rect.h);
        else if (key.key == SDLK_RETURN) { open_game(app, app.selected_game); return; }
        else return;
        pos = std::clamp(pos, 0, int(app.visible_games.size()) - 1);
        app.selected_game = app.visible_games[std::size_t(pos)];
        float tile_w = 0, tile_h = 0, gap = 0;
        library_tile_metrics(app, tile_w, tile_h, gap);
        const int row = pos / columns;
        const float top = float(row) * (tile_h + gap);
        if (top < app.grid_scroll) app.grid_scroll = top;
        if (top + tile_h > app.grid_scroll + app.grid_rect.h) app.grid_scroll = top + tile_h - app.grid_rect.h;
        app.grid_scroll = std::clamp(app.grid_scroll, 0.0f, app.grid_max_scroll);
    } else if (app.screen == Screen::Game) {
        if (key.key == SDLK_RETURN) launch_game(app);
        else if (key.key == SDLK_BACKSPACE) app.screen = Screen::Library;
    } else if (app.screen == Screen::Import) {
        if (ctrl && key.key == SDLK_S) save_import(app);
    }
}

void handle_event(App& app, SDL_Event& event) {
    switch (event.type) {
        case SDL_EVENT_QUIT:
            app.running = false;
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_RESIZED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: {
            int w = 0, h = 0;
            if (SDL_GetRenderOutputSize(app.renderer, &w, &h) && w > 0 && h > 0)
                app.text.set_scale(std::min(float(w) / kWidth, float(h) / kHeight));
            break;
        }
        case SDL_EVENT_MOUSE_MOTION:
            SDL_ConvertEventToRenderCoordinates(app.renderer, &event);
            app.mouse_x = event.motion.x;
            app.mouse_y = event.motion.y;
            if (app.fb.open && app.fb.scroll_drag) fb_scroll_jump(app, app.mouse_y);
            if (app.hdd_create_overlay && app.hdd_slider_drag) set_hdd_size_from_pointer(app);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            if (event.button.button != SDL_BUTTON_LEFT) break;
            SDL_ConvertEventToRenderCoordinates(app.renderer, &event);
            app.mouse_x = event.button.x;
            app.mouse_y = event.button.y;
            handle_mouse_click(app, app.mouse_x, app.mouse_y);
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (event.button.button != SDL_BUTTON_LEFT) break;
            app.fb.scroll_drag = false;
            app.hdd_slider_drag = false;
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            handle_mouse_wheel(app, event.wheel.y, (SDL_GetModState() & SDL_KMOD_CTRL) != 0);
            break;
        case SDL_EVENT_TEXT_INPUT:
            handle_text_input(app, event.text.text);
            break;
        case SDL_EVENT_KEY_DOWN:
            handle_key_down(app, event.key);
            break;
        default:
            break;
    }
}

std::string find_assets_root(const std::string& exe_path) {
    std::error_code ec;
    std::vector<fs::path> starts;
    if (!exe_path.empty()) starts.push_back(fs::path(exe_path).parent_path());
    starts.push_back(fs::current_path(ec));
    for (const fs::path& start : starts) {
        fs::path p = start;
        for (int depth = 0; depth < 10; ++depth) {
            const fs::path candidate = p / "assets";
            if (fs::is_directory(candidate, ec)) {
                if (fs::is_directory(candidate / "fonts", ec) || fs::is_directory(candidate / "bios", ec) ||
                    fs::exists(candidate / "launcher" / "library.json", ec))
                    return absolute_path(candidate.string());
            }
            if (!p.has_parent_path() || p.parent_path() == p) break;
            p = p.parent_path();
        }
    }
    return {};
}

std::string find_first_existing(const std::vector<std::string>& candidates) {
    for (const std::string& candidate : candidates)
        if (exists_path(candidate)) return candidate;
    return {};
}

void save_screenshot(App& app, const std::string& path) {
    if (!app.renderer) return;
    SDL_Surface* surface = SDL_RenderReadPixels(app.renderer, nullptr);
    if (!surface) {
        std::fprintf(stderr, "oldbox launcher: screenshot failed: %s\n", SDL_GetError());
        return;
    }
    Image image;
    image.width = surface->w;
    image.height = surface->h;
    image.rgba.resize(std::size_t(surface->w) * std::size_t(surface->h) * 4);
    if (!SDL_ConvertPixels(surface->w, surface->h, surface->format, surface->pixels, surface->pitch,
                           SDL_PIXELFORMAT_RGBA32, image.rgba.data(), surface->w * 4)) {
        std::fprintf(stderr, "oldbox launcher: screenshot conversion failed: %s\n", SDL_GetError());
        SDL_DestroySurface(surface);
        return;
    }
    SDL_DestroySurface(surface);
    std::string error;
    if (!save_png_file(path, image, &error)) std::fprintf(stderr, "oldbox launcher: %s\n", error.c_str());
}

SDL_Keycode keycode_from_name(const std::string& name) {
    if (name == "Return" || name == "Enter") return SDLK_RETURN;
    if (name == "Escape" || name == "Esc") return SDLK_ESCAPE;
    if (name == "Backspace") return SDLK_BACKSPACE;
    if (name == "Delete") return SDLK_DELETE;
    if (name == "Left") return SDLK_LEFT;
    if (name == "Right") return SDLK_RIGHT;
    if (name == "Up") return SDLK_UP;
    if (name == "Down") return SDLK_DOWN;
    if (name == "Home") return SDLK_HOME;
    if (name == "End") return SDLK_END;
    if (name == "PageUp") return SDLK_PAGEUP;
    if (name == "PageDown") return SDLK_PAGEDOWN;
    if (name == "Space") return SDLK_SPACE;
    if (name == "Tab") return SDLK_TAB;
    if (name.size() == 1) return SDL_Keycode(name[0]);
    return SDLK_UNKNOWN;
}

void execute_script_command(App& app, const std::string& raw) {
    const std::string command = trim_text(raw);
    if (command.empty()) return;
    if (command.rfind("wait ", 0) == 0) {
        app.script_wait = std::atoi(command.c_str() + 5);
    } else if (command.rfind("click ", 0) == 0) {
        float x = 0, y = 0;
        if (std::sscanf(command.c_str() + 6, "%f %f", &x, &y) == 2) {
            // Like a real button-down event: actions read the pointer
            // position from the app (slider drags, scrollbar jumps).
            app.mouse_x = x;
            app.mouse_y = y;
            handle_mouse_click(app, x, y);
        }
    } else if (command.rfind("key ", 0) == 0) {
        SDL_KeyboardEvent event{};
        event.key = keycode_from_name(trim_text(command.substr(4)));
        event.mod = SDL_KMOD_NONE;
        if (event.key != SDLK_UNKNOWN) handle_key_down(app, event);
    } else if (command.rfind("text ", 0) == 0) {
        handle_text_input(app, command.c_str() + 5);
    } else if (command.rfind("shot ", 0) == 0) {
        save_screenshot(app, trim_text(command.substr(5)));
    } else if (command.rfind("resize ", 0) == 0) {
        int w = 0, h = 0;
        if (std::sscanf(command.c_str() + 7, "%d %d", &w, &h) == 2 && w > 0 && h > 0)
            SDL_SetWindowSize(app.window, w, h);
    } else if (command.rfind("wheel ", 0) == 0) {
        float dy = 0.0f;
        int ctrl = 0;
        if (std::sscanf(command.c_str() + 6, "%f %d", &dy, &ctrl) >= 1)
            handle_mouse_wheel(app, dy, ctrl != 0);
    } else if (command == "quit") {
        app.running = false;
    }
}

} // namespace

int run_launcher(int argc, char** argv) {
    (void)argc;
    App app;
    std::string startup_error;
    try {
        SDL_SetAppMetadata("OldBox Launcher", OLDBOX_VERSION, "https://example.invalid/oldbox");
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
            std::fprintf(stderr, "oldbox launcher: SDL_Init failed: %s\n", SDL_GetError());
            return 1;
        }
        const char* base = SDL_GetBasePath();
        std::error_code ec;
        std::string exe;
        if (argv && argv[0] && argv[0][0]) {
            std::error_code abs_ec;
            exe = fs::absolute(argv[0], abs_ec).string();
            if (abs_ec || !fs::exists(exe, ec)) exe.clear();
        }
        if (exe.empty() && base) {
#ifdef _WIN32
            exe = (fs::path(base) / "oldbox.exe").string();
#else
            exe = (fs::path(base) / "oldbox").string();
#endif
        }
        app.exe_path = exe;
        app.assets_dir = find_assets_root(exe);
        if (app.assets_dir.empty()) {
            std::fprintf(stderr, "oldbox launcher: assets directory not found (start from the repository root)\n");
            SDL_Quit();
            return 1;
        }
        app.library_path = (fs::path(app.assets_dir) / "launcher" / "library.json").string();
        app.settings_path = (fs::path(app.assets_dir) / "launcher" / "settings.json").string();

        // Keep the window hidden until the first loading frame has been drawn
        // and presented.  Presenting an uninitialised back buffer while the
        // fonts, library and settings are being loaded shows up as a brief
        // flash of garbage on some renderers.
        if (!SDL_CreateWindowAndRenderer("OldBox — Библиотека игр", 1280, 720,
                                         SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN, &app.window,
                                         &app.renderer)) {
            std::fprintf(stderr, "oldbox launcher: cannot create window: %s\n", SDL_GetError());
            SDL_Quit();
            return 1;
        }
        // The loading screen is drawn before the main render loop starts, so
        // the renderer must already be in blend mode.  Without this, every
        // translucent light/panel geometry is rendered as a solid shape until
        // the first regular frame.
        SDL_SetRenderDrawBlendMode(app.renderer, SDL_BLENDMODE_BLEND);
        SDL_SetRenderLogicalPresentation(app.renderer, int(kWidth), int(kHeight),
                                         SDL_LOGICAL_PRESENTATION_LETTERBOX);
        SDL_SetRenderVSync(app.renderer, 1);
        if (SDL_Surface* icon = SDL_CreateSurfaceFrom(kIconWidth, kIconHeight, SDL_PIXELFORMAT_ARGB8888,
                                                      const_cast<std::uint8_t*>(kIconPixels), kIconWidth * 4)) {
            SDL_SetWindowIcon(app.window, icon);
            SDL_DestroySurface(icon);
        }
        int out_w = 0, out_h = 0;
        if (SDL_GetRenderOutputSize(app.renderer, &out_w, &out_h) && out_w > 0 && out_h > 0)
            app.text.set_scale(std::min(float(out_w) / kWidth, float(out_h) / kHeight));
        const std::string font_regular = (fs::path(app.assets_dir) / "fonts" / "PTSans-Regular.ttf").string();
        const std::string font_bold = (fs::path(app.assets_dir) / "fonts" / "PTSans-Bold.ttf").string();
        const std::string font_fallback =
            (fs::path(app.assets_dir) / "fonts" / "SawarabiGothic-Regular.ttf").string();
        std::string font_error;
        if (!app.text.init(app.renderer, font_regular, font_bold, font_error, font_fallback)) {
            std::fprintf(stderr, "oldbox launcher: %s\n", font_error.c_str());
            SDL_DestroyRenderer(app.renderer);
            SDL_DestroyWindow(app.window);
            SDL_Quit();
            return 1;
        }
        load_library(app.library_path, app.library, startup_error);
        load_settings(app.settings_path, app.settings);
        if (!apply_theme(app.settings.theme)) {
            app.settings.theme = default_theme_id();
            apply_theme(app.settings.theme);
        }
        app.grid_zoom = std::clamp(app.settings.tile_zoom, kLibraryZoomMin, kLibraryZoomMax);
        app.settings.tile_zoom = app.grid_zoom;
        app.cd_only = app.settings.cd_only;
        refresh_hdds(app);
        app.floppies = discover_floppy_assets(app.assets_dir);
        app.bios_path = find_first_existing({(fs::path(app.assets_dir) / "bios" / "bios.bin").string(),
                                             (fs::path(app.assets_dir) / "bios" / "BXC09716.BIN").string(),
                                             (fs::path(app.assets_dir) / "bios" / "EP-ZXA.bin").string()});
        app.vga_bios_path = find_first_existing({(fs::path(app.assets_dir) / "vga" / "S3Trio64_1_14-04.bin").string(),
                                                 (fs::path(app.assets_dir) / "vga" / "s3.bin").string()});
        app.cmos_path = find_first_existing({(fs::path(app.assets_dir) / "cmos" / "cmos.bin").string()});
        app.last_browse_dir = app.assets_dir;
        app.selected_game = -1;
        if (const char* shot = std::getenv("OLDBOX_LAUNCHER_SHOT")) app.shot_path = shot;
        if (const char* frames = std::getenv("OLDBOX_LAUNCHER_SHOT_FRAMES")) app.shot_frames = std::atoi(frames);
        if (app.shot_frames <= 0) app.shot_frames = 4;
        if (const char* script = std::getenv("OLDBOX_LAUNCHER_SCRIPT")) {
            std::string text = script;
            std::size_t start = 0;
            while (start <= text.size()) {
                const std::size_t end = text.find(';', start);
                const std::string part = trim_text(text.substr(start, end == std::string::npos ? std::string::npos : end - start));
                if (!part.empty()) app.script.push_back(part);
                if (end == std::string::npos) break;
                start = end + 1;
            }
        }

        present_busy(app, "Поиск образов в папках…");
        SDL_ShowWindow(app.window);
        scan_dumps(app, false);
        if (!startup_error.empty()) set_toast(app, startup_error, true);

        while (app.running) {
            SDL_Event event;
            while (SDL_PollEvent(&event)) handle_event(app, event);
            if (app.launch_requested) break;
            render_frame(app);
            if (!app.script.empty()) {
                if (app.script_wait > 0) --app.script_wait;
                else if (app.script_pos < app.script.size())
                    execute_script_command(app, app.script[app.script_pos++]);
            }
            ++app.frame_count;
            if (!app.shot_path.empty() && app.frame_count >= app.shot_frames) {
                save_screenshot(app, app.shot_path);
                app.running = false;
            }
        }
        save_settings(app.settings_path, app.settings);
        clear_active(app);
        reset_import_form(app);
        destroy_cached_textures(app);
        app.text.shutdown();
        SDL_DestroyRenderer(app.renderer);
        SDL_DestroyWindow(app.window);
        SDL_Quit();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "oldbox launcher: %s\n", e.what());
        if (app.renderer) {
            app.text.shutdown();
            destroy_cached_textures(app);
            SDL_DestroyRenderer(app.renderer);
            SDL_DestroyWindow(app.window);
            SDL_Quit();
        }
        return 1;
    }
}

} // namespace oldbox
