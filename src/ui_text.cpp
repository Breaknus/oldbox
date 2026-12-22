#include "ui_text.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace oldbox::ui {
namespace {
constexpr std::uint32_t kReplacement = 0xFFFD;
constexpr std::uint32_t kEllipsis = 0x2026;
// The layout was designed at 1280x720; a slight global bump keeps the
// smallest labels legible while preserving the text metrics (measure/wrap
// stay in sync with draw).
constexpr float kFontScale = 1.18f;
} // namespace

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::string current;
    for (char c : text) {
        if (c == '\n') {
            if (!current.empty() && current.back() == '\r') current.pop_back();
            lines.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    if (!current.empty() && current.back() == '\r') current.pop_back();
    lines.push_back(current);
    return lines;
}

std::vector<std::uint32_t> decode_utf8(const std::string& text) {
    std::vector<std::uint32_t> out;
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        std::uint32_t cp = 0;
        std::size_t extra = 0;
        if (c < 0x80) { cp = c; extra = 0; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; extra = 1; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; extra = 2; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; extra = 3; }
        else { cp = kReplacement; extra = 0; }
        ++i;
        bool valid = true;
        for (std::size_t k = 0; k < extra; ++k) {
            if (i >= text.size() || (static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) { valid = false; break; }
            cp = (cp << 6) | (static_cast<unsigned char>(text[i]) & 0x3F);
            ++i;
        }
        if (!valid) cp = kReplacement;
        out.push_back(cp);
    }
    return out;
}

std::string encode_utf8(std::uint32_t cp) {
    std::string out;
    if (cp < 0x80) out.push_back(char(cp));
    else if (cp < 0x800) {
        out.push_back(char(0xC0 | (cp >> 6)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(char(0xE0 | (cp >> 12)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(char(0xF0 | (cp >> 18)));
        out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(char(0x80 | (cp & 0x3F)));
    }
    return out;
}

void utf8_pop_back(std::string& text) {
    if (text.empty()) return;
    std::size_t i = text.size();
    while (i > 0 && (static_cast<unsigned char>(text[i - 1]) & 0xC0) == 0x80) --i;
    if (i > 0) --i;
    text.erase(i);
}

std::string utf8_tail(const std::string& text, std::size_t start_byte) {
    if (start_byte >= text.size()) return {};
    while (start_byte < text.size() && (static_cast<unsigned char>(text[start_byte]) & 0xC0) == 0x80) ++start_byte;
    return text.substr(start_byte);
}

TextRenderer::TextRenderer() = default;

TextRenderer::~TextRenderer() { shutdown(); }

bool TextRenderer::init(SDL_Renderer* renderer, const std::string& regular_font, const std::string& bold_font,
                        std::string& error, const std::string& fallback_font) {
    shutdown();
    renderer_ = renderer;
    auto load = [&](FontData& font, const std::string& path) {
        std::ifstream in(path, std::ios::binary);
        if (!in) return false;
        font.bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        if (font.bytes.empty()) return false;
        auto* info = new stbtt_fontinfo();
        if (!stbtt_InitFont(info, font.bytes.data(), stbtt_GetFontOffsetForIndex(font.bytes.data(), 0))) {
            delete info;
            return false;
        }
        font.info = info;
        font.loaded = true;
        return true;
    };
    if (!load(fonts_[0], regular_font)) {
        error = "cannot load font: " + regular_font;
        return false;
    }
    if (!load(fonts_[1], bold_font)) {
        // A missing bold face is not fatal: fall back to the regular one.
        error.clear();
    }
    if (!fallback_font.empty()) {
        // Optional CJK fallback.  It is not fatal if it is missing; unsupported
        // glyphs then still use the replacement box.
        (void)load(fonts_[2], fallback_font);
    }
    return true;
}

void TextRenderer::shutdown() {
    clear_cache();
    for (FontData& font : fonts_) {
        if (font.info) {
            delete static_cast<stbtt_fontinfo*>(font.info);
            font.info = nullptr;
        }
        font.loaded = false;
        font.bytes.clear();
    }
    renderer_ = nullptr;
}

void TextRenderer::clear_cache() {
    for (auto& [key, glyph] : glyphs_)
        if (glyph.texture) SDL_DestroyTexture(glyph.texture);
    glyphs_.clear();
}

void TextRenderer::set_scale(float scale) {
    scale = std::clamp(scale, 0.5f, 4.0f);
    if (std::fabs(scale - scale_) > 0.01f) {
        clear_cache();
        scale_ = scale;
    }
}

int TextRenderer::primary_font_index(bool bold) const {
    return (bold && fonts_[kBoldFont].loaded) ? kBoldFont : kRegularFont;
}

const TextRenderer::FontData& TextRenderer::font(bool bold) const {
    return fonts_[primary_font_index(bold)];
}

bool TextRenderer::has_glyph(int font_id, std::uint32_t codepoint) const {
    if (font_id < 0 || font_id > kFallbackFont) return false;
    const FontData& f = fonts_[font_id];
    return f.info && stbtt_FindGlyphIndex(static_cast<stbtt_fontinfo*>(f.info), int(codepoint)) != 0;
}

TextRenderer::ResolvedGlyph TextRenderer::resolve_glyph(bool bold, std::uint32_t codepoint) const {
    const int primary = primary_font_index(bold);
    const int candidates[2] = {primary, kFallbackFont};
    for (int font_id : candidates) {
        if (font_id == kFallbackFont && !fonts_[kFallbackFont].loaded) continue;
        if (!has_glyph(font_id, codepoint)) continue;
        ResolvedGlyph resolved;
        resolved.font_id = font_id;
        resolved.codepoint = codepoint;
        resolved.glyph_index =
            stbtt_FindGlyphIndex(static_cast<stbtt_fontinfo*>(fonts_[font_id].info), int(codepoint));
        return resolved;
    }
    // UTF-8 texts often use typographic spaces (for example a thin space
    // around an em dash) that the UI fonts do not cover.  Fall back to a
    // normal space instead of showing a replacement box.
    const bool unicode_space = codepoint == 0x00A0 || (codepoint >= 0x2000 && codepoint <= 0x200A) ||
                               codepoint == 0x202F || codepoint == 0x205F || codepoint == 0x3000;
    if (unicode_space && has_glyph(primary, 0x20)) {
        ResolvedGlyph resolved;
        resolved.font_id = primary;
        resolved.codepoint = 0x20;
        resolved.glyph_index =
            stbtt_FindGlyphIndex(static_cast<stbtt_fontinfo*>(fonts_[primary].info), 0x20);
        return resolved;
    }
    for (int font_id : candidates) {
        if (font_id == kFallbackFont && !fonts_[kFallbackFont].loaded) continue;
        if (!has_glyph(font_id, kReplacement)) continue;
        ResolvedGlyph resolved;
        resolved.font_id = font_id;
        resolved.codepoint = kReplacement;
        resolved.glyph_index =
            stbtt_FindGlyphIndex(static_cast<stbtt_fontinfo*>(fonts_[font_id].info), int(kReplacement));
        return resolved;
    }
    ResolvedGlyph missing;
    missing.font_id = primary;
    missing.codepoint = codepoint;
    missing.glyph_index = 0;
    return missing;
}

float TextRenderer::scale_for_font(int font_id, int px) const {
    if (font_id < 0 || font_id > kFallbackFont) font_id = kRegularFont;
    const FontData& f = fonts_[font_id];
    if (!f.info) return 1.0f;
    // Rasterise at whole physical pixel heights.  Fractional intermediate
    // sizes are then never resampled when the logical 1280x720 coordinate
    // system is mapped to the window.
    float pixel_height = float(px) * scale_ * kFontScale;
    if (pixel_height < 1.0f) pixel_height = 1.0f;
    pixel_height = std::round(pixel_height);
    return stbtt_ScaleForPixelHeight(static_cast<stbtt_fontinfo*>(f.info), pixel_height);
}

float TextRenderer::line_height(int size, bool bold) const {
    const FontData& f = font(bold);
    if (!f.info) return float(size) * 1.4f;
    int ascent = 0, descent = 0, line_gap = 0;
    stbtt_GetFontVMetrics(static_cast<stbtt_fontinfo*>(f.info), &ascent, &descent, &line_gap);
    return float(ascent - descent + line_gap) * scale_for_font(primary_font_index(bold), size) / scale_;
}

float TextRenderer::ascent(int size, bool bold) const {
    const FontData& f = font(bold);
    if (!f.info) return float(size) * 1.1f;
    int ascent = 0, descent = 0, line_gap = 0;
    stbtt_GetFontVMetrics(static_cast<stbtt_fontinfo*>(f.info), &ascent, &descent, &line_gap);
    return float(ascent) * scale_for_font(primary_font_index(bold), size) / scale_;
}

float TextRenderer::measure(int size, const std::string& text, bool bold) const {
    if (text.empty()) return 0.0f;
    float max_width = 0.0f;
    for (const std::string& line : split_lines(text)) {
        float width = 0.0f;
        const std::vector<std::uint32_t> cps = decode_utf8(line);
        int previous_font = -1;
        int previous_glyph = 0;
        for (std::uint32_t cp : cps) {
            const ResolvedGlyph resolved = resolve_glyph(bold, cp);
            const FontData& f = fonts_[resolved.font_id];
            if (!f.info) continue;
            auto* info = static_cast<stbtt_fontinfo*>(f.info);
            const float font_scale = scale_for_font(resolved.font_id, size);
            int advance = 0, bearing = 0;
            stbtt_GetCodepointHMetrics(info, int(resolved.codepoint), &advance, &bearing);
            width += advance * font_scale;
            if (previous_font == resolved.font_id && previous_glyph)
                width += stbtt_GetCodepointKernAdvance(info, previous_glyph, resolved.glyph_index) * font_scale;
            previous_font = resolved.font_id;
            previous_glyph = resolved.glyph_index;
        }
        max_width = std::max(max_width, width / scale_);
    }
    return max_width;
}

const TextRenderer::Glyph& TextRenderer::glyph(int font_id, int px, std::uint32_t codepoint) {
    if (font_id < 0 || font_id > kFallbackFont) font_id = kRegularFont;
    const std::uint64_t key =
        (std::uint64_t(std::uint32_t(font_id)) << 62) | (std::uint64_t(std::uint32_t(px)) << 32) |
        std::uint64_t(codepoint);
    if (glyphs_.size() > kCacheLimit) clear_cache();
    auto found = glyphs_.find(key);
    if (found != glyphs_.end()) return found->second;
    const FontData& f = fonts_[font_id];
    auto* info = static_cast<stbtt_fontinfo*>(f.info);
    int glyph_index = info ? stbtt_FindGlyphIndex(info, int(codepoint)) : 0;
    std::uint32_t render_cp = codepoint;
    if (!glyph_index) {
        render_cp = kReplacement;
        glyph_index = info ? stbtt_FindGlyphIndex(info, int(kReplacement)) : 0;
    }
    Glyph glyph;
    if (info) {
        const float scale = scale_for_font(font_id, px);
        int advance = 0, bearing = 0;
        stbtt_GetCodepointHMetrics(info, int(render_cp), &advance, &bearing);
        glyph.advance = float(advance) * scale;
        int w = 0, h = 0, xoff = 0, yoff = 0;
        unsigned char* bitmap = stbtt_GetCodepointBitmap(info, 0, scale, int(render_cp), &w, &h, &xoff, &yoff);
        glyph.xoff = xoff;
        glyph.yoff = yoff;
        glyph.width = w;
        glyph.height = h;
        if (bitmap && w > 0 && h > 0 && renderer_) {
            std::vector<std::uint8_t> rgba(std::size_t(w) * std::size_t(h) * 4);
            for (int i = 0; i < w * h; ++i) {
                rgba[std::size_t(i) * 4 + 0] = 255;
                rgba[std::size_t(i) * 4 + 1] = 255;
                rgba[std::size_t(i) * 4 + 2] = 255;
                rgba[std::size_t(i) * 4 + 3] = bitmap[i];
            }
            glyph.texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h);
            if (glyph.texture) {
                SDL_UpdateTexture(glyph.texture, nullptr, rgba.data(), w * 4);
                SDL_SetTextureBlendMode(glyph.texture, SDL_BLENDMODE_BLEND);
                // Glyph textures are rendered at the final physical size, so
                // nearest sampling keeps them crisp; linear sampling here is
                // what used to make the small text look blurry.
                SDL_SetTextureScaleMode(glyph.texture, SDL_SCALEMODE_NEAREST);
            }
        }
        if (bitmap) stbtt_FreeBitmap(bitmap, nullptr);
    }
    auto [it, inserted] = glyphs_.emplace(key, glyph);
    (void)inserted;
    return it->second;
}

void TextRenderer::draw(int size, float x, float y, const std::string& text, SDL_Color color, bool bold) {
    if (!renderer_ || text.empty()) return;
    if (!font(bold).info) return;
    const float s = scale_ > 0.0f ? scale_ : 1.0f;
    // Work in physical pixels and snap the pen and baseline to whole pixels.
    // The old code kept fractional logical coordinates, which made SDL resample
    // each glyph even when the effective scale was 1:1.
    const float baseline = std::round((y + ascent(size, bold)) * s);
    for (const std::string& line : split_lines(text)) {
        float pen = std::round(x * s);
        int previous_font = -1;
        int previous_glyph = 0;
        for (std::uint32_t cp : decode_utf8(line)) {
            const ResolvedGlyph resolved = resolve_glyph(bold, cp);
            const Glyph& g = glyph(resolved.font_id, size, resolved.codepoint);
            const FontData& gf = fonts_[resolved.font_id];
            auto* ginfo = static_cast<stbtt_fontinfo*>(gf.info);
            if (previous_font == resolved.font_id && previous_glyph && ginfo)
                pen += stbtt_GetCodepointKernAdvance(ginfo, previous_glyph, resolved.glyph_index) *
                       scale_for_font(resolved.font_id, size);
            if (g.texture && g.width > 0 && g.height > 0) {
                SDL_FRect dst{(std::round(pen + float(g.xoff))) / s,
                              (baseline + float(g.yoff)) / s,
                              float(g.width) / s, float(g.height) / s};
                SDL_SetTextureColorMod(g.texture, color.r, color.g, color.b);
                SDL_SetTextureAlphaMod(g.texture, color.a);
                SDL_RenderTexture(renderer_, g.texture, nullptr, &dst);
            }
            pen += g.advance;
            previous_font = resolved.font_id;
            previous_glyph = resolved.glyph_index;
        }
        break; // draw() is single-line; callers use draw per wrapped line
    }
}

void TextRenderer::draw_centered(int size, float cx, float y, const std::string& text, SDL_Color color, bool bold) {
    draw(size, cx - measure(size, text, bold) * 0.5f, y, text, color, bold);
}

void TextRenderer::draw_right(int size, float right_x, float y, const std::string& text, SDL_Color color, bool bold) {
    draw(size, right_x - measure(size, text, bold), y, text, color, bold);
}

void TextRenderer::draw_clipped(int size, float x, float y, const std::string& text, SDL_Color color, float max_width,
                                bool bold) {
    if (measure(size, text, bold) <= max_width) {
        draw(size, x, y, text, color, bold);
        return;
    }
    const std::vector<std::uint32_t> cps = decode_utf8(text);
    std::string out;
    for (std::size_t i = 0; i < cps.size(); ++i) {
        const std::string candidate = out + encode_utf8(cps[i]);
        if (measure(size, candidate + encode_utf8(kEllipsis), bold) > max_width) break;
        out = candidate;
    }
    out += encode_utf8(kEllipsis);
    draw(size, x, y, out, color, bold);
}

std::vector<std::string> TextRenderer::wrap(int size, const std::string& text, float max_width, bool bold) const {
    std::vector<std::string> out;
    for (const std::string& paragraph : split_lines(text)) {
        if (paragraph.empty()) {
            out.push_back("");
            continue;
        }
        std::string current;
        std::size_t start = 0;
        while (start < paragraph.size()) {
            while (start < paragraph.size() && paragraph[start] == ' ') ++start;
            if (start >= paragraph.size()) break;
            std::size_t end = start;
            while (end < paragraph.size() && paragraph[end] != ' ') ++end;
            std::string word = paragraph.substr(start, end - start);
            start = end;
            std::string candidate = current.empty() ? word : current + " " + word;
            if (measure(size, candidate, bold) <= max_width || current.empty()) {
                if (measure(size, word, bold) > max_width && current.empty()) {
                    // Hard-break a single long token.
                    std::string piece;
                    for (std::uint32_t cp : decode_utf8(word)) {
                        const std::string next = piece + encode_utf8(cp);
                        if (measure(size, next, bold) > max_width && !piece.empty()) {
                            out.push_back(piece);
                            piece = encode_utf8(cp);
                        } else {
                            piece = next;
                        }
                    }
                    current = piece;
                } else {
                    current = candidate;
                }
            } else {
                out.push_back(current);
                current = word;
            }
        }
        out.push_back(current);
    }
    if (out.empty()) out.push_back("");
    return out;
}

} // namespace oldbox::ui
