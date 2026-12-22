#pragma once
#include <SDL3/SDL.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace oldbox::ui {

// Small UTF-8 text stack based on stb_truetype.  The launcher uses a real
// TrueType font (PT Sans, Cyrillic + Latin) so the UI stays readable at any
// window size; the bitmap debug font of SDL is far too small for a library.
class TextRenderer {
public:
    TextRenderer();
    ~TextRenderer();
    TextRenderer(const TextRenderer&) = delete;
    TextRenderer& operator=(const TextRenderer&) = delete;

    bool init(SDL_Renderer* renderer, const std::string& regular_font, const std::string& bold_font,
              std::string& error, const std::string& fallback_font = {});
    void shutdown();

    // Logical layout is 1280x720; rasterising glyphs at 1x/2x/3x keeps text
    // crisp on high-DPI windows.  The launcher calls set_scale() when the
    // drawable size changes.
    void set_scale(float scale);
    [[nodiscard]] float scale() const { return scale_; }

    [[nodiscard]] float line_height(int size, bool bold = false) const;
    [[nodiscard]] float ascent(int size, bool bold = false) const;
    [[nodiscard]] float measure(int size, const std::string& text, bool bold = false) const;
    [[nodiscard]] std::vector<std::string> wrap(int size, const std::string& text, float max_width,
                                                bool bold = false) const;
    void draw(int size, float x, float y, const std::string& text, SDL_Color color, bool bold = false);
    void draw_centered(int size, float cx, float y, const std::string& text, SDL_Color color, bool bold = false);
    void draw_right(int size, float right_x, float y, const std::string& text, SDL_Color color, bool bold = false);
    // Draws a single line, shortening it with an ellipsis when it is wider
    // than max_width.
    void draw_clipped(int size, float x, float y, const std::string& text, SDL_Color color, float max_width,
                      bool bold = false);

private:
    struct FontData {
        std::vector<unsigned char> bytes;
        void* info = nullptr; // stbtt_fontinfo*
        bool loaded = false;
    };
    struct Glyph {
        SDL_Texture* texture = nullptr;
        int width = 0;
        int height = 0;
        int xoff = 0;
        int yoff = 0;
        float advance = 0.0f;
    };
    struct GlyphKey {
        std::uint64_t value = 0;
        bool operator==(const GlyphKey& o) const { return value == o.value; }
    };
    struct GlyphKeyHash {
        std::size_t operator()(const GlyphKey& k) const { return std::hash<std::uint64_t>()(k.value); }
    };

    struct ResolvedGlyph {
        int font_id = 0;
        std::uint32_t codepoint = 0;
        int glyph_index = 0;
    };

    enum FontId { kRegularFont = 0, kBoldFont = 1, kFallbackFont = 2 };

    const FontData& font(bool bold) const;
    [[nodiscard]] int primary_font_index(bool bold) const;
    [[nodiscard]] bool has_glyph(int font_id, std::uint32_t codepoint) const;
    [[nodiscard]] ResolvedGlyph resolve_glyph(bool bold, std::uint32_t codepoint) const;
    const Glyph& glyph(int font_id, int px, std::uint32_t codepoint);
    [[nodiscard]] float scale_for_font(int font_id, int px) const;
    void clear_cache();

    SDL_Renderer* renderer_ = nullptr;
    FontData fonts_[3];
    std::unordered_map<std::uint64_t, Glyph> glyphs_;
    float scale_ = 1.0f;
    static constexpr int kCacheLimit = 8192;
};

std::vector<std::string> split_lines(const std::string& text);
std::vector<std::uint32_t> decode_utf8(const std::string& text);
std::string encode_utf8(std::uint32_t codepoint);
void utf8_pop_back(std::string& text);
std::string utf8_tail(const std::string& text, std::size_t start_byte);

} // namespace oldbox::ui
