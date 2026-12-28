// 3dfx Voodoo Graphics (SST-1) -- original implementation written from the
// register descriptions in the Voodoo Graphics Specification (rev 1.61).
//
// The card is modelled as one FBI plus one TREX, which is the entry level
// SST-1 configuration described in the document.  All rendering is done by
// the software rasterizer in this file; nothing is forwarded to Glide or to a
// host 3D API.

#include "voodoo.hpp"
#include "perf.hpp"
#include "voodoo_texture_filter.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <system_error>
#include <thread>
#include <variant>

namespace oldbox {
namespace {

// The CPU cycle budget used for the emulated 60 Hz retrace timer.  The real
// value depends on the video timing registers; this is deliberately only
// accurate enough to make retrace polling and frame pacing behave.
constexpr u64 cycles_per_frame = 4'000'000;

// Reference board strap configuration (SST-1 sections 5.42 and 5.45).
constexpr u32 vga_pass_reset = 1u;
constexpr u32 fbi_strap_mask = 0x1f00u;
constexpr u32 fbi_straps = vga_pass_reset << 11; // EDO DRAM, programmable BAR.

// Documented register byte addresses.
enum : u32 {
    reg_status = 0x000,
    reg_vertex_ax = 0x008,
    reg_vertex_ay = 0x00c,
    reg_vertex_bx = 0x010,
    reg_vertex_by = 0x014,
    reg_vertex_cx = 0x018,
    reg_vertex_cy = 0x01c,
    reg_start_r = 0x020,
    reg_start_g = 0x024,
    reg_start_b = 0x028,
    reg_start_z = 0x02c,
    reg_start_a = 0x030,
    reg_start_s = 0x034,
    reg_start_t = 0x038,
    reg_start_w = 0x03c,
    reg_drdx = 0x040,
    reg_dgdx = 0x044,
    reg_dbdx = 0x048,
    reg_dzdx = 0x04c,
    reg_dadx = 0x050,
    reg_dsdx = 0x054,
    reg_dtdx = 0x058,
    reg_dwdx = 0x05c,
    reg_drdy = 0x060,
    reg_dgdy = 0x064,
    reg_dbdy = 0x068,
    reg_dzdy = 0x06c,
    reg_dady = 0x070,
    reg_dsdy = 0x074,
    reg_dtdy = 0x078,
    reg_dwdy = 0x07c,
    reg_triangle_cmd = 0x080,
    reg_fvertex_ax = 0x088,
    reg_fvertex_ay = 0x08c,
    reg_fvertex_bx = 0x090,
    reg_fvertex_by = 0x094,
    reg_fvertex_cx = 0x098,
    reg_fvertex_cy = 0x09c,
    reg_fstart_r = 0x0a0,
    reg_fstart_g = 0x0a4,
    reg_fstart_b = 0x0a8,
    reg_fstart_z = 0x0ac,
    reg_fstart_a = 0x0b0,
    reg_fstart_s = 0x0b4,
    reg_fstart_t = 0x0b8,
    reg_fstart_w = 0x0bc,
    reg_fdrdx = 0x0c0,
    reg_fdgdx = 0x0c4,
    reg_fdbdx = 0x0c8,
    reg_fdzdx = 0x0cc,
    reg_fdadx = 0x0d0,
    reg_fdsdx = 0x0d4,
    reg_fdtdx = 0x0d8,
    reg_fdwdx = 0x0dc,
    reg_fdrdy = 0x0e0,
    reg_fdgdy = 0x0e4,
    reg_fdbdy = 0x0e8,
    reg_fdzdy = 0x0ec,
    reg_fdady = 0x0f0,
    reg_fdsdy = 0x0f4,
    reg_fdtdy = 0x0f8,
    reg_fdwdy = 0x0fc,
    reg_ftriangle_cmd = 0x100,
    reg_fbz_color_path = 0x104,
    reg_fog_mode = 0x108,
    reg_alpha_mode = 0x10c,
    reg_fbz_mode = 0x110,
    reg_lfb_mode = 0x114,
    reg_clip_lr = 0x118,
    reg_clip_y = 0x11c,
    reg_nop_cmd = 0x120,
    reg_fastfill_cmd = 0x124,
    reg_swapbuffer_cmd = 0x128,
    reg_fog_color = 0x12c,
    reg_za_color = 0x130,
    reg_chroma_key = 0x134,
    reg_stipple = 0x140,
    reg_color0 = 0x144,
    reg_color1 = 0x148,
    reg_pixels_in = 0x14c,
    reg_chroma_fail = 0x150,
    reg_zfunc_fail = 0x154,
    reg_afunc_fail = 0x158,
    reg_pixels_out = 0x15c,
    reg_fog_table = 0x160,
    reg_fbi_init4 = 0x200,
    reg_vretrace = 0x204,
    reg_backporch = 0x208,
    reg_video_dimensions = 0x20c,
    reg_fbi_init0 = 0x210,
    reg_fbi_init1 = 0x214,
    reg_fbi_init2 = 0x218,
    reg_fbi_init3 = 0x21c,
    reg_hsync = 0x220,
    reg_vsync = 0x224,
    reg_clut_data = 0x228,
    reg_dac_data = 0x22c,
    reg_max_rgb_delta = 0x230,
    reg_texture_mode = 0x300,
    reg_tlod = 0x304,
    reg_tdetail = 0x308,
    reg_tex_base0 = 0x30c,
    reg_tex_base1 = 0x310,
    reg_tex_base2 = 0x314,
    reg_tex_base38 = 0x318,
    reg_trex_init0 = 0x31c,
    reg_trex_init1 = 0x320,
    reg_ncc0 = 0x324,
    reg_ncc1 = 0x354,
};

struct Rgba8 {
    u8 r = 0, g = 0, b = 0, a = 255;
};

inline int clamp_int(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline u8 clamp_u8(int v) { return u8(clamp_int(v, 0, 255)); }
inline u8 color_to_u8(float v) { return clamp_u8(int(std::lround(std::clamp(v, -1.0e6f, 1.0e6f)))); }

inline u8 expand5(u32 v) { return u8((v << 3) | (v >> 2)); }
inline u8 expand6(u32 v) { return u8((v << 2) | (v >> 4)); }
inline u8 expand4(u32 v) { return u8(v * 17); }
inline u8 expand3(u32 v) { return u8((v << 5) | (v << 2) | (v >> 1)); }
inline u8 expand2(u32 v) { return u8(v * 85); }

inline u32 pack_rgb(u8 r, u8 g, u8 b) {
    return (u32(r) << 16) | (u32(g) << 8) | u32(b);
}
inline u16 pack_565(const Rgba8& c) {
    return u16((u32(c.r >> 3) << 11) | (u32(c.g >> 2) << 5) | u32(c.b >> 3));
}
inline Rgba8 expand_565(u16 v) {
    Rgba8 c;
    c.r = expand5((v >> 11) & 31u);
    c.g = expand6((v >> 5) & 63u);
    c.b = expand5(v & 31u);
    c.a = 255;
    return c;
}

// Decode the 16-bit linear-frame-buffer formats (texture memory and the
// framebuffer both use RGB565 internally).
Rgba8 decode_lfb16(u16 v, int format, int lanes) {
    Rgba8 c;
    const bool swap = (lanes & 1) != 0;
    const bool second = (lanes & 2) != 0;
    switch (format) {
    case 0: // 16-bit RGB 5-6-5
        c.r = expand5((v >> 11) & 31u);
        c.g = expand6((v >> 5) & 63u);
        c.b = expand5(v & 31u);
        if (swap) std::swap(c.r, c.b);
        break;
    case 1: // 16-bit RGB x-5-5-5
        if (!second) {
            c.r = expand5((v >> 10) & 31u);
            c.g = expand5((v >> 5) & 31u);
            c.b = expand5(v & 31u);
        } else {
            c.r = expand5((v >> 11) & 31u);
            c.g = expand5((v >> 6) & 31u);
            c.b = expand5((v >> 1) & 31u);
        }
        if (swap) std::swap(c.r, c.b);
        break;
    case 2: // 16-bit ARGB 1-5-5-5
        if (!second) {
            c.a = (v & 0x8000u) ? 255 : 0;
            c.r = expand5((v >> 10) & 31u);
            c.g = expand5((v >> 5) & 31u);
            c.b = expand5(v & 31u);
        } else {
            c.r = expand5((v >> 11) & 31u);
            c.g = expand5((v >> 6) & 31u);
            c.b = expand5((v >> 1) & 31u);
            c.a = (v & 1u) ? 255 : 0;
        }
        if (swap) std::swap(c.r, c.b);
        break;
    default:
        break;
    }
    return c;
}

Rgba8 decode_lfb32(u32 v, int format, int lanes) {
    Rgba8 c;
    const bool swap = (lanes & 1) != 0;
    const bool second = (lanes & 2) != 0;
    switch (format) {
    case 4: // 24-bit RGB x-8-8-8
        if (!second) {
            c.r = u8((v >> 16) & 0xff);
            c.g = u8((v >> 8) & 0xff);
            c.b = u8(v & 0xff);
        } else {
            c.r = u8((v >> 24) & 0xff);
            c.g = u8((v >> 16) & 0xff);
            c.b = u8((v >> 8) & 0xff);
        }
        if (swap) std::swap(c.r, c.b);
        break;
    case 5: // 32-bit ARGB 8-8-8-8
        if (!second) {
            c.a = u8((v >> 24) & 0xff);
            c.r = u8((v >> 16) & 0xff);
            c.g = u8((v >> 8) & 0xff);
            c.b = u8(v & 0xff);
        } else {
            c.r = u8((v >> 24) & 0xff);
            c.g = u8((v >> 16) & 0xff);
            c.b = u8((v >> 8) & 0xff);
            c.a = u8(v & 0xff);
        }
        if (swap) std::swap(c.r, c.b);
        break;
    default:
        break;
    }
    return c;
}

u16 dither_565(u8 r, u8 g, u8 b, int x, int y, bool dither, bool mode2x2) {
    if (!dither)
        return u16((u32(r >> 3) << 11) | (u32(g >> 2) << 5) | u32(b >> 3));

    static constexpr int bayer4[4][4] = {
        { 0,  8,  2, 10},
        {12,  4, 14,  6},
        { 3, 11,  1,  9},
        {15,  7, 13,  5},
    };
    static constexpr int bayer2[2][2] = {
        {0, 2},
        {3, 1},
    };
    // The specification defines the ordered dither modes but no exact
    // silicon conversion table. Model each channel as
    // floor(v * maximum / 255 + (rank + 0.5) / ranks).
    // Generate both matrices' channel lookups at compile time using integers.
    struct Quantizer {
        u8 rgb5[256];
        u8 rgb6[256];
    };
    static constexpr auto quantizers = [] {
        std::array<Quantizer, 20> rows{};
        for (int i = 0; i < 20; ++i) {
            const int ranks = i < 16 ? 16 : 4;
            const int rank = i < 16 ? i : i - 16;
            const int denominator = 2 * ranks * 255;
            const int offset = (2 * rank + 1) * 255;
            for (int v = 0; v < 256; ++v) {
                rows[i].rgb5[v] = u8((2 * ranks * v * 31 + offset) / denominator);
                rows[i].rgb6[v] = u8((2 * ranks * v * 63 + offset) / denominator);
            }
        }
        return rows;
    }();
    const auto& q = quantizers[mode2x2 ? 16 + bayer2[y & 1][x & 1] : bayer4[y & 3][x & 3]];
    return u16((u32(q.rgb5[r]) << 11) | (u32(q.rgb6[g]) << 5) | u32(q.rgb5[b]));
}

inline float fixed_vertex(u32 value) {
    return float(sign_extend<i32>(value & 0xffffu, 16)) / 16.0f;
}

inline float float_vertex(u32 bits) {
    const float value = std::bit_cast<float>(bits);
    if (!std::isfinite(value)) return value; // Triangle setup rejects this vertex.

    // Keep the low 16 bits after truncation to 12.4. Reduce before casting
    // so even the largest finite single-precision coordinates fit the cast.
    const double reduced = std::fmod(double(value) * 16.0, 65536.0);
    return fixed_vertex(u32(i32(reduced)));
}

inline float fixed_color(u32 value) {
    return float(sign_extend<i32>(value & 0xffffffu, 24)) / 4096.0f;
}
inline float fixed_st(u32 value) { return float(i32(value)) / 262144.0f; }
inline float fixed_w(u32 value) { return float(i32(value)) / 1073741824.0f; }
inline float fixed_z(u32 value) { return float(i32(value)) / 4096.0f; }
inline float as_float(u32 value) { return std::bit_cast<float>(value); }

inline bool finite(float v) { return std::isfinite(v); }

// When fbiInit3 bit 0 is set, PCI addresses with ad[21] set use the compact
// triangle-parameter register layout from section 5 of the specification.
u32 remap_triangle_reg(u32 address) {
    // The floating-point parameter block has the same layout at +0x80.
    const u32 block = address & ~0x7fu;
    const u32 parameter = address & 0x7fu;
    if (block > 0x80u || parameter < 0x020u) return address;
    static constexpr u32 alias[24] = {
        0x020, 0x040, 0x060, 0x024, 0x044, 0x064, // start/delta R, G
        0x028, 0x048, 0x068, 0x02c, 0x04c, 0x06c, // B, Z
        0x030, 0x050, 0x070, 0x034, 0x054, 0x074, // A, S
        0x038, 0x058, 0x078, 0x03c, 0x05c, 0x07c, // T, W
    };
    return block + alias[(parameter - 0x020u) / 4u];
}

constexpr u32 chip_fbi = 1u << 0;
constexpr u32 chip_trex0 = 1u << 1;

u32 register_write_targets(u32 index) {
    if (index >= reg_texture_mode && index < reg_ncc1 + 48u) return chip_trex0;

    // The combined pipeline shares vertex coordinates between FBI and TREX0.
    if ((index >= reg_vertex_ax && index <= reg_vertex_cy) ||
        (index >= reg_fvertex_ax && index <= reg_fvertex_cy))
        return chip_fbi | chip_trex0;

    switch (index) {
    case reg_start_s: case reg_start_t: case reg_fstart_s: case reg_fstart_t:
    case reg_dsdx: case reg_dtdx: case reg_fdsdx: case reg_fdtdx:
    case reg_dsdy: case reg_dtdy: case reg_fdsdy: case reg_fdtdy:
        return chip_trex0;

    // The existing rasterizer uses one reciprocal W for both chips.
    case reg_start_w: case reg_fstart_w:
    case reg_dwdx: case reg_fdwdx: case reg_dwdy: case reg_fdwdy:
        return chip_fbi | chip_trex0;

    default:
        return chip_fbi;
    }
}

enum class ColorPipeline : u8 { General, DirectTexture, ModulatedTexture, TextureTimesIterated };

ColorPipeline select_color_pipeline(bool textured, u32 cp, u32 fbz, u32 am, u32 fog) {
    if (!textured || (cp & 3u) != 1u) return ColorPipeline::General;

    // SST-1 §5.16: both other inputs from TREX, both locals iterated,
    // no texture-alpha override. Each nine-bit combiner selects only
    // factor 1 (its own local channel) and reverse_blend (factor + 1).
    const u32 ccu = (cp >> 8) & 0x1ffu;
    const u32 acu = (cp >> 17) & 0x1ffu;
    constexpr u32 scale_by_local = (1u << 2) | (1u << 5);
    if (((cp >> 2) & 3u) == 1u && ((cp >> 4) & 0xfu) == 0 &&
        ccu == scale_by_local && acu == scale_by_local) {
        return ColorPipeline::TextureTimesIterated;
    }

    // With TREX as other_rgb and every CCU control bit clear, the
    // multiplier is 256 and the RGB output equals the sampled texel.
    constexpr u32 alpha_or_chroma = (1u << 18) | (1u << 13) | (1u << 1);
    if (ccu || (fbz & alpha_or_chroma) || (am & 1u) || (fog & 1u)) {
        return ColorPipeline::General;
    }
    if (!(am & (1u << 4))) return ColorPipeline::DirectTexture;

    // Only the zero, color, one and one-minus-color RGB blend factors
    // are independent of alpha on both sides of the blender.
    const unsigned sf = (am >> 8) & 0xfu;
    const unsigned df = (am >> 12) & 0xfu;
    const auto color_factor = [](unsigned factor) {
        return factor == 0 || factor == 2 || factor == 4 || factor == 6;
    };
    if (!color_factor(sf) || !color_factor(df)) return ColorPipeline::General;
    if ((sf == 0 && df == 2) || (sf == 2 && df == 0))
        return ColorPipeline::ModulatedTexture;
    return ColorPipeline::DirectTexture;
}

} // namespace

struct Voodoo::Triangle {
    Params params;
    TextureSampler sampler;
    u32 fbz, color_path, alpha_mode, fog_mode, fog_color, za_color, chroma_key;
    u32 color0, color1, stipple;
    int y0, y1, clip_left, clip_right, y_origin, buffer;
    bool textured;
    ColorPipeline color_pipeline;
};

struct Voodoo::Fill {
    int left, right, low, high, y_origin, buffer;
    u32 fbz, color;
    u16 depth;
};

struct Voodoo::TextureUpload {
    std::size_t address;
    u32 value;
    unsigned count;

    void apply(std::span<u8> memory) const {
        // Most transfers are fully inside RAM. Indirect mip addressing can
        // also wrap a transfer at the installed memory boundary.
        if (address + count <= memory.size()) {
            for (unsigned i = 0; i < count; ++i) memory[address + i] = u8(value >> (i * 8));
        } else {
            for (unsigned i = 0; i < count; ++i) memory[(address + i) % memory.size()] = u8(value >> (i * 8));
        }
    }
};

struct Voodoo::RasterContext {
    const Voodoo& device;
    std::span<const u8> texture;
    PixelCounts counts{};

    void render(const Triangle& draw, int row, int step, u32& stipple);
    void render(const Fill& fill, int row, int step);
    template<ColorPipeline Pipeline>
    void render_triangle(const Triangle& draw, int row, int step, u32& stipple);
    template<ColorPipeline Pipeline>
    void shade_pixel(int x, int y, int screen_y, const Triangle& draw, u32& stipple,
                     const TextureSampler* sampler);
    [[nodiscard]] bool test_and_write_depth(int x, int screen_y, const Triangle& draw,
                                            int z, float winv);
    [[nodiscard]] Texel fetch_palette_texel(u8 index, u8 alpha = 255) const;
    [[nodiscard]] Texel fetch_texel(const TextureSampler& sampler, std::size_t address) const;
    [[nodiscard]] Texel sample_level(const TextureSampler& sampler, int level, float s, float t,
                                     bool bilinear) const;
    [[nodiscard]] Texel sample_texture(const TextureSampler& sampler, float s, float t, float lod,
                                       float lodmin, float lodmax, bool bilinear) const;
    [[nodiscard]] u8 fog_alpha(u32 mode, float w, u8 iterated_alpha, u8 z) const;
    [[nodiscard]] u32 apply_fog(const Triangle& draw, u32 rgb, u8 iterated_alpha, u8 z, float w) const;
    [[nodiscard]] static u32 combine(const Triangle& draw, u32 iterated_rgb, u8 iterated_alpha,
                                     u32 tex_rgb, u8 tex_alpha, u8 other_alpha, u8 z);
    [[nodiscard]] static u32 blend(u32 mode, u32 src, u32 dst, u8 src_alpha, u8 dst_alpha,
                                   u32 src_before_fog);
};

namespace {

// Y advances in vertex space, even when the resulting screen row decreases.
int first_owned_row(int first, int origin, bool bottom_up, int row, int step) {
    const int screen_y = bottom_up ? origin - first : first;
    const int delta = bottom_up ? screen_y - row : row - screen_y;
    return first + (delta % step + step) % step;
}

} // namespace

struct Voodoo::RasterWorkers {
    using Command = std::variant<Triangle, Fill, TextureUpload>;
    static constexpr std::size_t command_limit = 128;

    explicit RasterWorkers(const Voodoo& gpu, unsigned count)
        : device(gpu), count(count) {
        pending.reserve(command_limit);
        active.reserve(command_limit);
    }

    ~RasterWorkers() {
        wait();
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        work.notify_all();
        for (auto& thread : threads)
            if (thread.joinable()) thread.join();
    }

    void start() {
        // The owning unique_ptr destroys this pool if any allocation or
        // thread creation fails, including after some threads have started.
        refresh_texture();
        for (unsigned row = 0; row < count; ++row)
            threads[row] = std::thread([this, row] { wait_for_batches(row); });
    }

    void refresh_texture() {
        for (unsigned row = 0; row < count; ++row)
            lanes[row].texture = device.tmu_;
        texture_current = true;
    }

    void broadcast(const TextureUpload& upload) {
        for (unsigned row = 0; row < count; ++row)
            upload.apply(lanes[row].texture);
    }

    [[nodiscard]] bool idle() const { return pending.empty() && active.empty(); }
    [[nodiscard]] bool full() const { return pending.size() == command_limit; }

    [[nodiscard]] bool may_write_scanout() const {
        if (idle()) return false;
        // Geometry changes drain both batches. With this spacing the two
        // color planes and depth are disjoint, even if installed FBI memory
        // truncates a plane (accesses never wrap).
        if (device.buffer_stride() < device.color_bytes()) return true;
        const int front = device.color_buffer(0);
        const auto writes_front = [front](const Command& command) {
            if (const auto* draw = std::get_if<Triangle>(&command))
                return draw->buffer == front && (draw->fbz & (1u << 9));
            if (const auto* fill = std::get_if<Fill>(&command))
                return fill->buffer == front && (fill->fbz & (1u << 9));
            return !std::holds_alternative<TextureUpload>(command);
        };
        // Only the device owner changes the vectors. Active commands are
        // immutable until reap, including their physical target and mask.
        return std::any_of(active.begin(), active.end(), writes_front) ||
               std::any_of(pending.begin(), pending.end(), writes_front);
    }

    // A lane processes commands in guest order. Only this lane writes its
    // FBI rows, and each lane replays decoded texture uploads into its own
    // copy. The caller owns the canonical TMU bytes used for immediate reads.
    void render_lane(unsigned row) {
        auto& lane = lanes[row];
        RasterContext raster{device, lane.texture};
        for (const auto& command : active) {
            if (const auto* draw = std::get_if<Triangle>(&command)) {
                u32 stipple = draw->stipple;
                raster.render(*draw, int(row), int(count), stipple);
            } else if (const auto* fill = std::get_if<Fill>(&command)) {
                raster.render(*fill, int(row), int(count));
            } else {
                std::get<TextureUpload>(command).apply(lane.texture);
            }
        }
        lane.counts = raster.counts;
    }

    void dispatch() {
        // The device owner reaps the previous batch before calling this.
        // Workers read only active; the owner can immediately refill pending.
        {
            std::lock_guard lock(mutex);
            pending.swap(active);
            remaining = count;
            ++generation;
        }
        work.notify_all();
    }

    void wait() {
        std::unique_lock lock(mutex);
        done.wait(lock, [&] { return remaining == 0; });
    }

    void wait_for_batches(unsigned row) {
        std::unique_lock lock(mutex);
        u64 seen = 0;
        for (;;) {
            work.wait(lock, [&] { return stopping || generation != seen; });
            if (stopping) return;
            seen = generation;
            lock.unlock();
            render_lane(row);
            lock.lock();
            if (--remaining == 0) done.notify_one();
        }
    }

    struct Lane {
        std::vector<u8> texture;
        PixelCounts counts;
    };

    const Voodoo& device;
    const unsigned count;
    std::vector<Command> pending, active;
    std::array<Lane, max_raster_threads> lanes;
    bool texture_current = false;

    std::mutex mutex;
    std::condition_variable work, done;
    std::array<std::thread, max_raster_threads> threads;
    u64 generation = 0;
    unsigned remaining = 0;
    bool stopping = false;
};

bool Voodoo::prepare_raster_workers(bool ordered) {
    if (raster_threads_ == 1) return false;
    // Conservative when color/depth ranges alias, including when a stride
    // overlaps rows that would be owned by different workers.
    if (ordered || buffer_stride() < color_bytes()) {
        flush_raster();
        ++raster_stats_.serial_fallbacks;
        return false;
    }
    try {
        if (!raster_workers_) {
            auto workers = std::make_unique<RasterWorkers>(*this, raster_threads_);
            workers->start();
            raster_workers_ = std::move(workers);
            raster_stats_.threads = raster_threads_;
        } else if (!raster_workers_->texture_current) {
            raster_workers_->refresh_texture();
        }
    } catch (const std::system_error&) {
        raster_workers_.reset();
        raster_threads_ = 1;
        raster_stats_.threads = 1;
        ++raster_stats_.serial_fallbacks;
        return false;
    } catch (const std::bad_alloc&) {
        raster_workers_.reset();
        raster_threads_ = 1;
        raster_stats_.threads = 1;
        ++raster_stats_.serial_fallbacks;
        return false;
    }
    return true;
}

void Voodoo::merge_pixels(const PixelCounts& counts) const {
    pixel_counts_.in += counts.in;
    pixel_counts_.chroma_fail += counts.chroma_fail;
    pixel_counts_.z_fail += counts.z_fail;
    pixel_counts_.alpha_fail += counts.alpha_fail;
    pixel_counts_.out += counts.out;
}

void Voodoo::reap_raster() const {
    auto& workers = *raster_workers_;
    if (workers.active.empty()) return;
    workers.wait();
    for (unsigned row = 0; row < workers.count; ++row) {
        const auto& counts = workers.lanes[row].counts;
        merge_pixels(counts);
        raster_stats_.worker_pixels += counts.in;
    }
    ++raster_stats_.batches;
    workers.active.clear();
}

void Voodoo::dispatch_raster_if_ready() {
    auto& workers = *raster_workers_;
    if (!workers.full()) return;
    PerfScope scope(PerfNode::Voodoo);
    reap_raster();
    workers.dispatch();
}

void Voodoo::flush_raster() const {
    if (!raster_workers_ || raster_workers_->idle()) return;
    PerfScope scope(PerfNode::Voodoo);
    auto& workers = *raster_workers_;
    reap_raster();
    if (!workers.pending.empty()) {
        workers.dispatch();
        reap_raster();
    }
}

void Voodoo::clear_raster_queue() {
    raster_stats_ = {};
    if (raster_workers_) {
        // Reset invalidates the device state. Finish any readers and writers
        // first; commands still pending need not be executed before reset.
        raster_workers_->wait();
        raster_workers_->active.clear();
        raster_workers_->pending.clear();
        raster_workers_->texture_current = false;
        raster_stats_.threads = raster_workers_->count;
    }
}

Voodoo::RasterStats Voodoo::raster_stats() const {
    return raster_stats_;
}

Voodoo::Voodoo(Bus& bus, u32 memory_mb, TextureLodLayout lod_layout, unsigned raster_threads)
    : PciDevice(0x121a, 0x0001, 0x03, 0x80, 0x00, 0x02), bus_(bus),
      tlod_mask_(lod_layout == TextureLodLayout::Sst1 ? 0x00ffffffu : 0x0fffffffu),
      raster_threads_(std::clamp(raster_threads, 1u, max_raster_threads)) {
    if (memory_mb < 2) memory_mb = 2;
    if (memory_mb > 8) memory_mb = 8;
    // memory_mb describes the FBI frame buffer as well as the TREX texture
    // memory; both parts are independently sized in the real card.
    fbi_.assign(std::size_t(memory_mb) * megabyte, 0);
    tmu_.assign(std::size_t(memory_mb) * megabyte, 0);
    output_.assign(std::size_t(width_) * std::size_t(height_), 0xff000000u);

    set_name("3dfx Voodoo Graphics");
    set_bar(0, 16u * megabyte);
    set_interrupt_pin(1);
    cfg_[0x3c] = 0x05; // interrupt line (IRQ5 on the reference board)
    cfg_[0x3d] = 0x01; // INTA#
    reset();
}

Voodoo::~Voodoo() {
    raster_workers_.reset();
}

void Voodoo::reset() {
    clear_raster_queue();
    width_ = 640;
    height_ = 480;
    draw_buffer_ = 0;
    display_buffer_ = 0;
    output_enabled_ = false;
    passthrough_ = vga_pass_reset != 0;
    tick_acc_ = 0;
    triangles_ = 0;
    frames_ = 0;
    pixel_counts_ = {};
    params_ = Params{};
    for (auto& r : regs_) r = 0;
    fog_table_alpha_.fill(0);
    fog_table_delta_.fill(0);
    clut_.fill(0);
    ncc0_.fill(0);
    ncc1_.fill(0);
    dac_ = Ics5342{};
    dac_read_latch_ = 0;

    std::fill(fbi_.begin(), fbi_.end(), u8(0));
    std::fill(tmu_.begin(), tmu_.end(), u8(0));
    if (!texture_rom_.empty()) {
        const std::size_t n = std::min(texture_rom_.size(), tmu_.size());
        std::copy_n(texture_rom_.begin(), n, tmu_.begin());
    }
    output_.assign(std::size_t(width_) * std::size_t(height_), 0xff000000u);

    ++scanout_revision_;

    // Sensible reset state.  The specification leaves several of these
    // registers undefined at reset; enabling RGB writes and a full-screen
    // clip rectangle makes the card immediately usable while the register
    // bits stay exactly as documented.
    set_reg(reg_fbz_mode, 0x00000100); // RGB buffer writes enabled
    set_reg(reg_clip_lr, u32(width_));
    set_reg(reg_clip_y, u32(height_));
    set_reg(reg_fbi_init0, vga_pass_reset);
    set_reg(reg_fbi_init1, 0x00000100); // video timing held in reset
    set_reg(reg_tlod, 8u << 6);         // lodmax = 8.0, lodmin = 0
    set_reg(reg_stipple, 0xffffffffu);
}

// ---------------------------------------------------------------------------
// PCI / bus plumbing
// ---------------------------------------------------------------------------

void Voodoo::on_bar_written(u8 index, u32 value, u32 /*size*/) {
    if (index != 0) return;
    constexpr u32 window_size = 16u * megabyte;
    const u32 base = value & ~(window_size - 1);
    if (bar_base_ && bar_base_ != base) bus_.unmap_device(bar_base_, window_size, this);
    bar_base_ = base;
    if (base == 0) return;
    // The card owns one contiguous 16 MiB window.  Mapping it here keeps the
    // device usable even when the machine layer only programs the PCI BAR.
    for (const auto& region : bus_.regions()) {
        if (region.device == this && region.base == base && region.size == window_size) return;
    }
    bus_.map_mmio(base, window_size, this, "Voodoo");
}

u32 Voodoo::config_read32(u8 off) {
    // cfgStatus (0x4c) is an alias of the memory mapped status register.
    if ((off & 0xfcu) == 0x4cu) return status_value();
    return PciDevice::config_read32(off);
}

u32 Voodoo::status_value() const {
    u32 s = 0x3fu; // PCI FIFO empty
    const bool vretrace = tick_acc_ >= (cycles_per_frame * 15u) / 16u;
    if (!vretrace) s |= 1u << 6; // 0 = vertical retrace active
    // Host raster work is deferred only across independent accesses.
    // Bits 7, 8 and 9 still report the emulated engines idle.
    s |= u32(display_buffer_ & 0x3) << 10;
    s |= 0xffffu << 12; // memory FIFO empty
    // bits 30:28: no outstanding swap buffers
    return s;
}

u32 Voodoo::status() const { return status_value(); }

u8 Voodoo::read8(u32 offset) {
    if (offset < 0x400000u) return 0; // register space requires dword access
    if (offset < 0x800000u) {
        flush_raster();
        return lfb_read8(offset - 0x400000u);
    }
    return texture_read8(offset - 0x800000u);
}

u16 Voodoo::read16(u32 offset) {
    if (offset < 0x400000u) return 0;
    if (offset < 0x800000u) {
        flush_raster();
        return lfb_read16(offset - 0x400000u);
    }
    const u32 o = offset - 0x800000u;
    return u16(texture_read8(o)) | (u16(texture_read8(o + 1)) << 8);
}

u32 Voodoo::mmio_reg_index(u32 offset) const {
    // SST-1 section 5: wrap[21:14], chip[13:10], register[9:2], byte[1:0].
    const u32 index = offset & 0x3fcu;
    if ((offset & 0x200000u) && (reg(reg_fbi_init3) & 1u))
        return remap_triangle_reg(index);
    return index;
}

u32 Voodoo::read32(u32 offset) {
    if (offset < 0x400000u) {
        if (offset & 3u) return 0;
        return read_reg_internal(mmio_reg_index(offset));
    }
    if (offset < 0x800000u) {
        flush_raster();
        return lfb_read32(offset - 0x400000u);
    }
    const u32 o = offset - 0x800000u;
    return u32(texture_read8(o)) | (u32(texture_read8(o + 1)) << 8) |
           (u32(texture_read8(o + 2)) << 16) | (u32(texture_read8(o + 3)) << 24);
}

void Voodoo::write8(u32 offset, u8 value) {
    if (offset < 0x400000u) return; // register space requires dword access
    if (offset < 0x800000u) {
        flush_raster();
        lfb_write8(offset - 0x400000u, value);
    }
}

void Voodoo::write16(u32 offset, u16 value) {
    if (offset < 0x400000u) return;
    if (offset < 0x800000u) {
        flush_raster();
        lfb_write16(offset - 0x400000u, value);
    }
}

void Voodoo::write32(u32 offset, u32 value) {
    if (offset < 0x400000u) {
        if (offset & 3u) return;
        const u32 index = mmio_reg_index(offset);
        const u32 chips = (offset >> 10) & 0xfu;
        if (chips == 0 || (chips & register_write_targets(index)))
            write_reg_internal(index, value, false);
    } else if (offset < 0x800000u) {
        flush_raster();
        lfb_write32(offset - 0x400000u, value);
    } else {
        texture_write32(offset - 0x800000u, value);
    }
}

void Voodoo::tick(u64 cpu_cycles) {
    tick_acc_ += cpu_cycles;
    while (tick_acc_ >= cycles_per_frame) {
        tick_acc_ -= cycles_per_frame;
        if (output_enabled_) {
            update_output(true);
            ++frames_;
        }
    }
}

std::span<u8> Voodoo::texture_memory() {
    // A retained writable span can change texture bytes between any two draws.
    flush_raster();
    raster_workers_.reset();
    raster_threads_ = 1;
    raster_stats_.threads = 1;
    return tmu_;
}

void Voodoo::load_texture_rom(std::span<const u8> data) {
    flush_raster();
    if (raster_workers_) raster_workers_->texture_current = false;
    texture_rom_.assign(data.begin(), data.end());
    const std::size_t n = std::min(texture_rom_.size(), tmu_.size());
    std::copy_n(texture_rom_.begin(), n, tmu_.begin());
}

// ---------------------------------------------------------------------------
// Register file
// ---------------------------------------------------------------------------

u32 Voodoo::read_reg(u32 index) const { return read_reg_internal(index & 0x3ffcu); }
void Voodoo::write_reg(u32 index, u32 value) {
    write_reg_internal(index & 0x3ffcu, value, true);
}

void Voodoo::Ics5342::advance_pll() {
    if (pll_byte == 0 && pll_index != pll_control) {
        pll_byte = 1;
    } else {
        pll_byte = 0;
        pll_index = (pll_index + 1u) & 0x0fu;
    }
}

u8 Voodoo::Ics5342::read(u8 port) {
    switch (port) {
    case 4:
    case 7:
        return pll_index;
    case 5: {
        const u8 value = pll[pll_index][pll_byte];
        advance_pll();
        return value;
    }
    case 6:
        return command;
    default:
        return 0xff;
    }
}

void Voodoo::Ics5342::write(u8 port, u8 value) {
    switch (port) {
    case 4:
    case 7:
        pll_index = value & 0x0fu;
        pll_byte = 0;
        break;
    case 5:
        pll[pll_index][pll_byte] = value;
        advance_pll();
        break;
    case 6:
        command = value;
        break;
    }
}

u32 Voodoo::read_reg_internal(u32 index) const {
    index &= 0x3ffcu;
    if (index >= reg_pixels_in && index <= reg_pixels_out) flush_raster();
    switch (index) {
    case reg_status:
        return status_value();
    case reg_fbi_init2:
        if (cfg_[0x40] & 0x04u) return dac_read_latch_;
        return reg(index);
    case reg_fbi_init3:
        // Drive the strap bits on every read, including from old save states.
        return (reg(index) & ~fbi_strap_mask) | fbi_straps;
    case reg_tlod:
        return texture_lod();
    case reg_pixels_in:
        return pixel_counts_.in & 0xffffffu;
    case reg_chroma_fail:
        return pixel_counts_.chroma_fail & 0xffffffu;
    case reg_zfunc_fail:
        return pixel_counts_.z_fail & 0xffffffu;
    case reg_afunc_fail:
        return pixel_counts_.alpha_fail & 0xffffffu;
    case reg_pixels_out:
        return pixel_counts_.out & 0xffffffu;
    case reg_vretrace: {
        const u64 line = (tick_acc_ * u64(std::max(height_, 1))) / cycles_per_frame;
        return u32(std::max(0, height_ - int(line))) & 0xfffu;
    }
    default:
        break;
    }
    if (index >= reg_fog_table && index < reg_fog_table + 128u) {
        const unsigned n = (index - reg_fog_table) / 4u;
        return (u32(fog_table_alpha_[n * 2]) << 8) | u32(fog_table_delta_[n * 2]) |
               (u32(fog_table_alpha_[n * 2 + 1]) << 24) |
               (u32(fog_table_delta_[n * 2 + 1]) << 16);
    }
    if (index >= reg_ncc0 && index < reg_ncc0 + 48u) {
        return ncc0_[(index - reg_ncc0) / 4u];
    }
    if (index >= reg_ncc1 && index < reg_ncc1 + 48u) {
        return ncc1_[(index - reg_ncc1) / 4u];
    }
    return reg(index);
}

void Voodoo::write_reg_internal(u32 index, u32 value, bool force) {
    index &= 0x3ffcu;

    // The hardware initialisation registers are write protected until PCI
    // configuration initEnable bit 0 is set.  The public write_reg() helper
    // used by tests and firmware can bypass the protection.
    const bool init_reg = (index == reg_fbi_init4 || index == reg_fbi_init0 ||
                           index == reg_fbi_init1 || index == reg_fbi_init2 ||
                           index == reg_fbi_init3);
    if (init_reg && !force && !(cfg_[0x40] & 0x01u)) return;

    switch (index) {
    // ---- vertices -----------------------------------------------------
    case reg_vertex_ax: set_reg(index, value); params_.ax = fixed_vertex(value); return;
    case reg_vertex_ay: set_reg(index, value); params_.ay = fixed_vertex(value); return;
    case reg_vertex_bx: set_reg(index, value); params_.bx = fixed_vertex(value); return;
    case reg_vertex_by: set_reg(index, value); params_.by = fixed_vertex(value); return;
    case reg_vertex_cx: set_reg(index, value); params_.cx = fixed_vertex(value); return;
    case reg_vertex_cy: set_reg(index, value); params_.cy = fixed_vertex(value); return;

    case reg_fvertex_ax: set_reg(index, value); params_.ax = float_vertex(value); return;
    case reg_fvertex_ay: set_reg(index, value); params_.ay = float_vertex(value); return;
    case reg_fvertex_bx: set_reg(index, value); params_.bx = float_vertex(value); return;
    case reg_fvertex_by: set_reg(index, value); params_.by = float_vertex(value); return;
    case reg_fvertex_cx: set_reg(index, value); params_.cx = float_vertex(value); return;
    case reg_fvertex_cy: set_reg(index, value); params_.cy = float_vertex(value); return;

    // ---- colour / Z / texture starts ---------------------------------
    case reg_start_r: set_reg(index, value); params_.r = fixed_color(value); return;
    case reg_start_g: set_reg(index, value); params_.g = fixed_color(value); return;
    case reg_start_b: set_reg(index, value); params_.b = fixed_color(value); return;
    case reg_start_a: set_reg(index, value); params_.a = fixed_color(value); return;
    case reg_start_z: set_reg(index, value); params_.z = fixed_z(value); return;
    case reg_start_s: set_reg(index, value); params_.s = fixed_st(value); return;
    case reg_start_t: set_reg(index, value); params_.t = fixed_st(value); return;
    case reg_start_w: set_reg(index, value); params_.w = fixed_w(value); return;

    case reg_fstart_r: set_reg(index, value); params_.r = as_float(value); return;
    case reg_fstart_g: set_reg(index, value); params_.g = as_float(value); return;
    case reg_fstart_b: set_reg(index, value); params_.b = as_float(value); return;
    case reg_fstart_a: set_reg(index, value); params_.a = as_float(value); return;
    case reg_fstart_z: set_reg(index, value); params_.z = as_float(value); return;
    case reg_fstart_s: set_reg(index, value); params_.s = as_float(value); return;
    case reg_fstart_t: set_reg(index, value); params_.t = as_float(value); return;
    case reg_fstart_w: set_reg(index, value); params_.w = as_float(value); return;

    // ---- parameter deltas --------------------------------------------
    case reg_drdx: set_reg(index, value); params_.drdx = fixed_color(value); return;
    case reg_dgdx: set_reg(index, value); params_.dgdx = fixed_color(value); return;
    case reg_dbdx: set_reg(index, value); params_.dbdx = fixed_color(value); return;
    case reg_dadx: set_reg(index, value); params_.dadx = fixed_color(value); return;
    case reg_dzdx: set_reg(index, value); params_.dzdx = fixed_z(value); return;
    case reg_dsdx: set_reg(index, value); params_.dsdx = fixed_st(value); return;
    case reg_dtdx: set_reg(index, value); params_.dtdx = fixed_st(value); return;
    case reg_dwdx: set_reg(index, value); params_.dwdx = fixed_w(value); return;

    case reg_drdy: set_reg(index, value); params_.drdy = fixed_color(value); return;
    case reg_dgdy: set_reg(index, value); params_.dgdy = fixed_color(value); return;
    case reg_dbdy: set_reg(index, value); params_.dbdy = fixed_color(value); return;
    case reg_dady: set_reg(index, value); params_.dady = fixed_color(value); return;
    case reg_dzdy: set_reg(index, value); params_.dzdy = fixed_z(value); return;
    case reg_dsdy: set_reg(index, value); params_.dsdy = fixed_st(value); return;
    case reg_dtdy: set_reg(index, value); params_.dtdy = fixed_st(value); return;
    case reg_dwdy: set_reg(index, value); params_.dwdy = fixed_w(value); return;

    case reg_fdrdx: set_reg(index, value); params_.drdx = as_float(value); return;
    case reg_fdgdx: set_reg(index, value); params_.dgdx = as_float(value); return;
    case reg_fdbdx: set_reg(index, value); params_.dbdx = as_float(value); return;
    case reg_fdadx: set_reg(index, value); params_.dadx = as_float(value); return;
    case reg_fdzdx: set_reg(index, value); params_.dzdx = as_float(value); return;
    case reg_fdsdx: set_reg(index, value); params_.dsdx = as_float(value); return;
    case reg_fdtdx: set_reg(index, value); params_.dtdx = as_float(value); return;
    case reg_fdwdx: set_reg(index, value); params_.dwdx = as_float(value); return;

    case reg_fdrdy: set_reg(index, value); params_.drdy = as_float(value); return;
    case reg_fdgdy: set_reg(index, value); params_.dgdy = as_float(value); return;
    case reg_fdbdy: set_reg(index, value); params_.dbdy = as_float(value); return;
    case reg_fdady: set_reg(index, value); params_.dady = as_float(value); return;
    case reg_fdzdy: set_reg(index, value); params_.dzdy = as_float(value); return;
    case reg_fdsdy: set_reg(index, value); params_.dsdy = as_float(value); return;
    case reg_fdtdy: set_reg(index, value); params_.dtdy = as_float(value); return;
    case reg_fdwdy: set_reg(index, value); params_.dwdy = as_float(value); return;

    // ---- commands -----------------------------------------------------
    case reg_triangle_cmd:
    case reg_ftriangle_cmd:
        execute_triangle();
        return;
    case reg_nop_cmd:
        if (value & 1u) {
            flush_raster();
            pixel_counts_ = {};
        }
        return;
    case reg_fastfill_cmd:
        fast_fill();
        return;
    case reg_swapbuffer_cmd:
        swap_buffers();
        return;

    case reg_status:
        return; // writing status clears generated interrupts (not modelled)

    // ---- fog table ----------------------------------------------------
    case reg_fog_color:
    case reg_za_color:
    case reg_chroma_key:
    case reg_stipple:
    case reg_color0:
    case reg_color1:
    case reg_fog_mode:
    case reg_alpha_mode:
    case reg_fbz_color_path:
    case reg_fbz_mode:
    case reg_lfb_mode:
    case reg_clip_lr:
    case reg_clip_y:
        set_reg(index, value);
        return;

    case reg_fbi_init0:
        set_reg(index, value);
        passthrough_ = (value & 1u) != 0;
        if (passthrough_ && output_enabled_) {
            output_enabled_ = false;
            ++scanout_revision_;
        }
        return;
    case reg_fbi_init3:
        set_reg(index, value & ~fbi_strap_mask);
        return;
    case reg_fbi_init1:
    case reg_fbi_init2:
    case reg_video_dimensions:
        write_geometry_reg(index, value);
        return;
    case reg_fbi_init4:
    case reg_backporch:
    case reg_hsync:
    case reg_vsync:
    case reg_clut_data:
    case reg_max_rgb_delta:
        set_reg(index, value);
        return;
    case reg_dac_data: {
        const u8 port = u8((value >> 8) & 7u);
        if (value & 0x0800u) dac_read_latch_ = dac_.read(port);
        else dac_.write(port, u8(value));
        return;
    }

    // ---- texture registers -------------------------------------------
    case reg_tlod:
        set_reg(index, value & tlod_mask_);
        return;
    case reg_texture_mode:
    case reg_tdetail:
    case reg_tex_base0:
    case reg_tex_base1:
    case reg_tex_base2:
    case reg_tex_base38:
    case reg_trex_init0:
    case reg_trex_init1:
        set_reg(index, value);
        return;

    default:
        break;
    }

    if (index >= reg_fog_table && index < reg_fog_table + 128u) {
        flush_raster();
        const unsigned n = (index - reg_fog_table) / 4u;
        fog_table_delta_[n * 2] = u8(value);
        fog_table_alpha_[n * 2] = u8(value >> 8);
        fog_table_delta_[n * 2 + 1] = u8(value >> 16);
        fog_table_alpha_[n * 2 + 1] = u8(value >> 24);
        return;
    }

    if (index >= reg_ncc0 && index < reg_ncc0 + 48u) {
        const unsigned slot = (index - reg_ncc0) / 4u;
        if (value & 0x80000000u) {
            // Palette writes share the NCC table 0 I/Q register space.
            if (slot >= 4 && slot < 12) {
                flush_raster();
                const unsigned p0 = (slot - 4) & 1u;
                const unsigned pi = (((value >> 24) & 0x7fu) << 1) | p0;
                clut_[pi & 0xffu] = ((value >> 16) & 0xffu) << 16 |
                                    ((value >> 8) & 0xffu) << 8 | (value & 0xffu);
            }
            return;
        }
        flush_raster();
        ncc0_[slot] = value;
        return;
    }
    if (index >= reg_ncc1 && index < reg_ncc1 + 48u) {
        flush_raster();
        ncc1_[(index - reg_ncc1) / 4u] = value;
        return;
    }

    // Forced register writes can alias the physical fbiInit2 word even when
    // they do not reach the geometry switch above.
    if ((index & 0x3ffu) == reg_fbi_init2) flush_raster();
    set_reg(index, value);
}

// ---------------------------------------------------------------------------
// Framebuffer helpers
// ---------------------------------------------------------------------------

namespace {

struct VideoDimensions {
    int width, height;

    [[nodiscard]] bool valid() const {
        return width >= 16 && width <= 1024 && height >= 16 && height <= 1024;
    }
};

VideoDimensions video_dimensions(u32 value) {
    return {int(value & 0x3ffu), int((value >> 16) & 0x3ffu)};
}

u32 programmed_plane_stride(u32 init2) {
    return ((init2 >> 11) & 0x1ffu) * 0x1000u;
}

int effective_video_width(VideoDimensions dimensions, u32 init1, u32 init2) {
    // SST-1 §§5.41, 5.43 and 5.44: X extent, number of 64x16 tiles per
    // row, and explicit buffer offset in 4 KiB pages. Accept a last-column
    // value only when both layout registers corroborate the complete row.
    const int tile_width = int((init1 >> 4) & 0xfu) * 64;
    if (dimensions.width + 1 == tile_width &&
        programmed_plane_stride(init2) == u32(tile_width * dimensions.height * 2))
        return tile_width;
    return dimensions.width;
}

} // namespace

void Voodoo::write_geometry_reg(u32 index, u32 value) {
    const bool write_dimensions = index == reg_video_dimensions;
    const auto dimensions = video_dimensions(write_dimensions ? value : reg(reg_video_dimensions));
    const u32 old_init1 = reg(reg_fbi_init1);
    const u32 init1 = index == reg_fbi_init1 ? value : old_init1;
    const u32 old_init2 = reg(reg_fbi_init2);
    const u32 init2 = index == reg_fbi_init2 ? value : old_init2;
    const int width = effective_video_width(dimensions, init1, init2);
    const bool stride_changed = programmed_plane_stride(old_init2) != programmed_plane_stride(init2);
    const bool tiles_changed = ((old_init1 ^ init1) & (0xfu << 4)) != 0;
    const bool resize = width != width_ || dimensions.height != height_;
    const bool apply_mode = dimensions.valid() && (write_dimensions || (resize && (tiles_changed || stride_changed)));

    // Workers read the entire physical fbiInit2 word for buffer addresses.
    if (apply_mode || index == reg_fbi_init2) flush_raster();
    set_reg(index, value);
    if (!apply_mode) return;

    width_ = width;
    height_ = dimensions.height;
    output_.assign(std::size_t(width_) * std::size_t(height_), 0xff000000u);
    ++scanout_revision_;
    if (write_dimensions) {
        set_reg(reg_clip_lr, u32(width_));
        set_reg(reg_clip_y, u32(height_));
        draw_buffer_ = 0;
        display_buffer_ = 0;
    }
}

void Voodoo::restore_frame_geometry(int width, int height, std::vector<u32> output) {
    if (!VideoDimensions{width, height}.valid() ||
        output.size() != std::size_t(width) * std::size_t(height))
        throw Error("invalid Voodoo save-state scanout dimensions");

    const auto dimensions = video_dimensions(reg(reg_video_dimensions));
    const u32 init2 = reg(reg_fbi_init2);
    const int new_width = effective_video_width(dimensions, reg(reg_fbi_init1), init2);
    const std::size_t stride = programmed_plane_stride(init2);
    const std::size_t new_pitch = std::size_t(new_width) * 2;
    constexpr std::size_t planes = 3; // Two color planes and the depth plane.
    // The saved effective width distinguishes the old packed rows from a
    // snapshot already using the resolved width. Retain the narrow layout
    // if widening would overlap planes or lose samples past installed RAM.
    if (width == dimensions.width && height == dimensions.height && new_width > width &&
        new_pitch * std::size_t(height) == stride && stride <= fbi_.size() / planes) {
        const std::size_t old_pitch = std::size_t(width) * 2;

        // Scanout may predate the current contents of the displayed plane.
        std::vector<u32> widened_output(std::size_t(new_width) * std::size_t(height), 0xff000000u);
        for (std::size_t row = 0; row < std::size_t(height); ++row)
            std::copy_n(output.data() + row * std::size_t(width), width,
                        widened_output.data() + row * std::size_t(new_width));

        // Move rows from the end so expanding them in place keeps their input intact.
        for (std::size_t plane = 0; plane < planes; ++plane) {
            u8* const base = fbi_.data() + plane * stride;
            for (std::size_t row = std::size_t(height); row-- > 0;) {
                u8* const dst = base + row * new_pitch;
                std::memmove(dst, base + row * old_pitch, old_pitch);
                std::fill(dst + old_pitch, dst + new_pitch, u8(0));
            }
        }
        output = std::move(widened_output);
        width = new_width;
    }

    width_ = width;
    height_ = height;
    output_ = std::move(output);
    ++scanout_revision_;
}

u32 Voodoo::color_bytes() const {
    return u32(std::size_t(std::max(width_, 1)) * std::size_t(std::max(height_, 1)) * 2);
}

u32 Voodoo::buffer_stride() const {
    // fbiInit2(19:11) is the video buffer offset in 4K units (150 for
    // 640x480).  Fall back to the natural buffer size when it is zero.
    const u32 configured = programmed_plane_stride(reg(reg_fbi_init2));
    if (configured) return configured;
    return align_up(color_bytes(), 0x1000u);
}

int Voodoo::color_buffer(int relative) const {
    return (display_buffer_ ^ relative) & 1;
}

u32 Voodoo::color_base(int buffer) const {
    const u32 stride = buffer_stride();
    if (buffer == 1) return stride;
    if (buffer == 2) return stride * 2u; // auxiliary / alpha planes
    return 0;
}

u32 Voodoo::depth_base() const { return buffer_stride() * 2u; }

u16 Voodoo::read_color(int buffer, int x, int y) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return 0;
    const u32 off = color_base(buffer) + u32(std::size_t(y) * std::size_t(width_) + std::size_t(x)) * 2u;
    if (off + 1u >= fbi_.size()) return 0;
    return u16(fbi_[off]) | (u16(fbi_[off + 1]) << 8);
}

void Voodoo::write_color(int buffer, int x, int y, u16 value) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return;
    const u32 off = color_base(buffer) + u32(std::size_t(y) * std::size_t(width_) + std::size_t(x)) * 2u;
    if (off + 1u >= fbi_.size()) return;
    fbi_[off] = u8(value);
    fbi_[off + 1] = u8(value >> 8);
}

u16 Voodoo::read_depth(int x, int y) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return 0;
    const u32 off = depth_base() + u32(std::size_t(y) * std::size_t(width_) + std::size_t(x)) * 2u;
    if (off + 1u >= fbi_.size()) return 0;
    return u16(fbi_[off]) | (u16(fbi_[off + 1]) << 8);
}

void Voodoo::write_depth(int x, int y, u16 value) const {
    if (x < 0 || y < 0 || x >= width_ || y >= height_) return;
    const u32 off = depth_base() + u32(std::size_t(y) * std::size_t(width_) + std::size_t(x)) * 2u;
    if (off + 1u >= fbi_.size()) return;
    fbi_[off] = u8(value);
    fbi_[off + 1] = u8(value >> 8);
}

// ---------------------------------------------------------------------------
// Linear frame buffer window
// ---------------------------------------------------------------------------

namespace {
// SST-1 §7: PCI LFB addresses always use 1024 logical pixels per row.
constexpr u32 lfb_row_pixels = 1024;

inline bool format_32bit(int f) { return f == 4 || f == 5 || f == 12 || f == 13 || f == 14; }
inline bool format_depth(int f) { return f >= 12 && f <= 15; }
} // namespace

u8 Voodoo::lfb_read8(u32 offset) const {
    const u32 mode = reg(reg_lfb_mode);
    const int read_sel = int((mode >> 6) & 3u);
    const u32 index = offset / 2u;
    const int x = int(index % lfb_row_pixels);
    const int y = int(index / lfb_row_pixels);
    u16 v = read_sel == 2 ? read_depth(x, y) : read_color(color_buffer(read_sel), x, y);
    if (mode & (1u << 16)) v = u16((v >> 8) | (v << 8));
    return (offset & 1u) ? u8(v >> 8) : u8(v);
}

u16 Voodoo::lfb_read16(u32 offset) const {
    const u32 mode = reg(reg_lfb_mode);
    const int read_sel = int((mode >> 6) & 3u);
    const u32 index = offset / 2u;
    const int x = int(index % lfb_row_pixels);
    const int y = int(index / lfb_row_pixels);
    u16 v = read_sel == 2 ? read_depth(x, y) : read_color(color_buffer(read_sel), x, y);
    if (mode & (1u << 16)) v = u16((v >> 8) | (v << 8));
    return v;
}

u32 Voodoo::lfb_read32(u32 offset) const {
    const u32 mode = reg(reg_lfb_mode);
    const int read_sel = int((mode >> 6) & 3u);
    const u32 index = offset / 2u;
    const int x0 = int(index % lfb_row_pixels);
    const int y0 = int(index / lfb_row_pixels);
    const u32 index1 = index + 1u;
    const int x1 = int(index1 % lfb_row_pixels);
    const int y1 = int(index1 / lfb_row_pixels);
    u16 a = 0, b = 0;
    if (read_sel == 2) {
        a = read_depth(x0, y0);
        b = read_depth(x1, y1);
    } else {
        const int buffer = color_buffer(read_sel);
        a = read_color(buffer, x0, y0);
        b = read_color(buffer, x1, y1);
    }
    if (mode & (1u << 15)) std::swap(a, b);
    u32 result = u32(a) | (u32(b) << 16);
    if (mode & (1u << 16)) {
        result = ((result & 0x000000ffu) << 24) | ((result & 0x0000ff00u) << 8) |
                 ((result & 0x00ff0000u) >> 8) | ((result & 0xff000000u) >> 24);
    }
    return result;
}

void Voodoo::lfb_write8(u32 offset, u8 value) {
    const u32 mode = reg(reg_lfb_mode);
    const int format = int(mode & 0xfu);
    if (format_32bit(format) && format != 15) return;
    const int buffer = color_buffer(int((mode >> 4) & 3u));
    const u32 index = offset / 2u;
    const int x = int(index % lfb_row_pixels);
    const int y = int(index / lfb_row_pixels);
    if (format == 15) {
        u16 d = read_depth(x, y);
        if (offset & 1u) d = u16((d & 0x00ffu) | (u32(value) << 8));
        else d = u16((d & 0xff00u) | value);
        write_depth(x, y, d);
        return;
    }
    u16 v = read_color(buffer, x, y);
    if (offset & 1u) v = u16((v & 0x00ffu) | (u32(value) << 8));
    else v = u16((v & 0xff00u) | value);
    write_color(buffer, x, y, v);
}

void Voodoo::lfb_write16(u32 offset, u16 value) {
    const u32 mode = reg(reg_lfb_mode);
    if (mode & (1u << 12)) value = u16((value >> 8) | (value << 8));
    const int format = int(mode & 0xfu);
    const int lanes = int((mode >> 9) & 3u);
    const int buffer = color_buffer(int((mode >> 4) & 3u));
    const u32 index = offset / 2u;
    const int x = int(index % lfb_row_pixels);
    const int y = int(index / lfb_row_pixels);
    if (format >= 0 && format <= 2) {
        const Rgba8 c = decode_lfb16(value, format, lanes);
        write_color(buffer, x, y, pack_565(c));
    } else if (format == 15) {
        write_depth(x, y, value);
    }
}

void Voodoo::lfb_write32(u32 offset, u32 value) {
    const u32 mode = reg(reg_lfb_mode);
    if (mode & (1u << 12)) {
        value = ((value & 0x000000ffu) << 24) | ((value & 0x0000ff00u) << 8) |
                ((value & 0x00ff0000u) >> 8) | ((value & 0xff000000u) >> 24);
    }
    const int format = int(mode & 0xfu);
    const int lanes = int((mode >> 9) & 3u);
    const bool swap16 = (mode & (1u << 11)) != 0;
    const int buffer = color_buffer(int((mode >> 4) & 3u));

    if (format >= 0 && format <= 2) {
        const u16 lo = u16(value);
        const u16 hi = u16(value >> 16);
        const u16 left = swap16 ? hi : lo;
        const u16 right = swap16 ? lo : hi;
        const u32 index = offset / 2u;
        const int x0 = int(index % lfb_row_pixels);
        const int y0 = int(index / lfb_row_pixels);
        const u32 index1 = index + 1u;
        const int x1 = int(index1 % lfb_row_pixels);
        const int y1 = int(index1 / lfb_row_pixels);
        write_color(buffer, x0, y0, pack_565(decode_lfb16(left, format, lanes)));
        write_color(buffer, x1, y1, pack_565(decode_lfb16(right, format, lanes)));
        return;
    }
    if (format == 4 || format == 5) {
        const u32 index = offset / 4u;
        const int x = int(index % lfb_row_pixels);
        const int y = int(index / lfb_row_pixels);
        write_color(buffer, x, y, pack_565(decode_lfb32(value, format, lanes)));
        return;
    }
    if (format >= 12 && format <= 14) {
        const u32 index = offset / 4u;
        const int x = int(index % lfb_row_pixels);
        const int y = int(index / lfb_row_pixels);
        const u16 z = swap16 ? u16(value) : u16(value >> 16);
        const u16 color = swap16 ? u16(value >> 16) : u16(value);
        write_color(buffer, x, y, pack_565(decode_lfb16(color, format == 12 ? 0 : format == 13 ? 1 : 2, lanes)));
        write_depth(x, y, z);
        return;
    }
    if (format == 15) {
        const u32 index = offset / 2u;
        const int x0 = int(index % lfb_row_pixels);
        const int y0 = int(index / lfb_row_pixels);
        const u32 index1 = index + 1u;
        const u16 lo = u16(value), hi = u16(value >> 16);
        write_depth(x0, y0, swap16 ? hi : lo);
        write_depth(int(index1 % lfb_row_pixels), int(index1 / lfb_row_pixels), swap16 ? lo : hi);
    }
}

// ---------------------------------------------------------------------------
// Texture memory window
// ---------------------------------------------------------------------------

u8 Voodoo::texture_read8(u32 offset) const {
    if (tmu_.empty()) return 0;
    return tmu_[std::size_t(offset) % tmu_.size()];
}

void Voodoo::texture_write32(u32 offset, u32 value) {
    // SST-1 section 8: only aligned DWORD writes.
    if (tmu_.empty() || (offset & 3u)) return;

    const u32 tlod = texture_lod();
    const bool sequential = (reg(reg_texture_mode) & (1u << 31)) != 0;
    std::size_t address = offset;
    unsigned count = 4;
    if (tlod & (1u << 27)) { // Direct writes use a raw byte address.
        if (sequential || address + count > tmu_.size()) return;
    } else {
        if (offset >= (1u << 21)) return; // Only TREX0 is installed.
        const int level = int((offset >> 17) & 0xfu);
        if (level > 8 || !level_present(level)) return;

        const unsigned bytes = texel_bytes();
        const int t = int((offset >> 9) & 0xffu);
        const u32 word = (offset >> 2) & 0x7fu;
        if (bytes == 1 && sequential && (word & 0x40u)) return;
        const int s = int(bytes == 2 ? word * 2 : sequential ? word * 4 : (word & ~1u) * 2);
        int width = 0, height = 0;
        level_size(level, width, height);
        if (s >= width || t >= height) return;

        address = texture_address(level, s, t);
        count = std::min(4u, unsigned(width - s) * bytes);
    }
    if (tlod & (1u << 25)) { // tdata_swizzle: reverse byte order
        value = ((value & 0x000000ffu) << 24) | ((value & 0x0000ff00u) << 8) |
                ((value & 0x00ff0000u) >> 8) | ((value & 0xff000000u) >> 24);
    }
    if (tlod & (1u << 26)) { // tdata_swap: swap 16-bit shorts
        value = (value >> 16) | (value << 16);
    }
    const TextureUpload upload{address, value, count};
    upload.apply(tmu_);
    if (raster_workers_ && raster_workers_->texture_current) {
        if (raster_workers_->idle()) raster_workers_->broadcast(upload);
        else {
            raster_workers_->pending.emplace_back(upload);
            dispatch_raster_if_ready();
        }
    }
}

// ---------------------------------------------------------------------------
// Texture sampling
// ---------------------------------------------------------------------------

namespace {
int texture_format(u32 mode) {
    return int((mode >> 8) & 0xfu);
}

unsigned texel_size(int format) {
    return format <= 5 ? 1u : 2u;
}

u32 packed_level_bytes(int width, int height, unsigned bytes) {
    // Section 8 packs each level into at least four texels.
    return std::max(4u, u32(width) * u32(height)) * bytes;
}
} // namespace

u32 Voodoo::texture_lod() const {
    // The SST-1 register table gives bits 23:0. The detailed tables also
    // describe bits 27:24, available with the extended register layout.
    // Apply the layout to register values restored from older snapshots.
    return reg(reg_tlod) & tlod_mask_;
}

unsigned Voodoo::texel_bytes() const {
    return texel_size(texture_format(reg(reg_texture_mode)));
}

void Voodoo::level_size(int level, int& width, int& height) const {
    level = clamp_int(level, 0, 8);
    const int base = std::max(1, 256 >> level);
    const u32 tlod = texture_lod();
    const int aspect = int((tlod >> 21) & 3u);
    const bool s_wider = (tlod & (1u << 20)) != 0;
    if (aspect == 0) {
        width = base;
        height = base;
    } else if (s_wider) {
        width = base;
        height = std::max(1, base >> aspect);
    } else {
        width = std::max(1, base >> aspect);
        height = base;
    }
}

bool Voodoo::level_present(int level) const {
    return level_present(texture_lod(), level);
}

bool Voodoo::level_present(u32 tlod, int level) {
    const bool split = (tlod & (1u << 19)) != 0;
    const int parity = int((tlod >> 18) & 1u);
    return !split || (level & 1) == parity;
}

u32 Voodoo::level_offset(int first, int level) const {
    const unsigned bytes = texel_bytes();
    u32 offset = 0;
    for (int i = first; i < level; ++i) {
        if (!level_present(i)) continue;
        int w = 0, h = 0;
        level_size(i, w, h);
        offset += packed_level_bytes(w, h, bytes);
    }
    return offset;
}

u32 Voodoo::texture_base(int first) const {
    return (reg(reg_tex_base0 + 4u * u32(first)) & 0x7ffffu) << 3;
}

std::size_t Voodoo::texture_address(int level, int s, int t) const {
    int w = 0, h = 0;
    level_size(level, w, h);
    const bool multibase = (texture_lod() & (1u << 24)) != 0;
    const int first = multibase ? std::min(level, 3) : 0;
    const u32 offset = level_offset(first, level);
    const std::size_t linear = std::size_t(t) * std::size_t(w) + std::size_t(s);
    const u64 address = u64(texture_base(first)) + u64(offset) + u64(linear) * texel_bytes();
    if (tmu_.empty()) return 0;
    return std::size_t(address % tmu_.size());
}

Voodoo::TextureSampler Voodoo::make_texture_sampler() const {
    TextureSampler sampler;
    sampler.mode = reg(reg_texture_mode);
    sampler.tlod = texture_lod();
    sampler.format = texture_format(sampler.mode);
    sampler.bytes = texel_size(sampler.format);
    sampler.size = tmu_.size();
    sampler.mask = std::has_single_bit(sampler.size) ? sampler.size - 1 : 0;

    const bool multibase = (sampler.tlod & (1u << 24)) != 0;
    u32 base = texture_base(0);
    float scale = 1.0f;
    for (int level = 0; level <= 8; ++level) {
        if (multibase && level > 0 && level <= 3) base = texture_base(level);
        TextureLevel& mip = sampler.levels[level];
        level_size(level, mip.width, mip.height);
        mip.base = base;
        mip.row_bytes = unsigned(mip.width) * sampler.bytes;
        mip.scale = scale;
        if (level_present(level)) base += packed_level_bytes(mip.width, mip.height, sampler.bytes);
        scale *= 0.5f;
    }
    return sampler;
}

namespace {
u8 ncc_y(const std::array<u32, 12>& table, unsigned index) {
    if (index >= 16) index = 15;
    return u8(table[index / 4] >> ((index % 4) * 8));
}

} // namespace

Voodoo::Texel Voodoo::decode_texture_rgb565(u16 value) {
    const Rgba8 color = expand_565(value);
    return {color.r, color.g, color.b, color.a};
}

Voodoo::Texel Voodoo::decode_texture_argb4444(u16 value) {
    return {expand4((value >> 8) & 0xfu), expand4((value >> 4) & 0xfu),
            expand4(value & 0xfu), expand4(value >> 12)};
}

Voodoo::Texel Voodoo::RasterContext::fetch_palette_texel(u8 index, u8 alpha) const {
    const u32 color = device.clut_[index];
    return {u8(color >> 16), u8(color >> 8), u8(color), alpha};
}

Voodoo::Texel Voodoo::RasterContext::fetch_texel(const TextureSampler& sampler, std::size_t address) const {
    Texel out;
    const int format = sampler.format;
    const bool ncc1 = (sampler.mode & (1u << 5)) != 0;
    address = sampler.mask ? address & sampler.mask : address % sampler.size;
    if (sampler.bytes == 1) {
        const u8 v = texture[address];
        switch (format) {
        case 0: // 8-bit RGB 3-3-2
            out.r = expand3((v >> 5) & 7u);
            out.g = expand3((v >> 2) & 7u);
            out.b = expand2(v & 3u);
            break;
        case 1: { // 8-bit narrow channel YIQ
            const unsigned y = v >> 4;
            const u8 yy = ncc_y(ncc1 ? device.ncc1_ : device.ncc0_, y);
            out.r = out.g = out.b = yy;
            break;
        }
        case 2: // 8-bit alpha
            out.a = v;
            out.r = out.g = out.b = v;
            break;
        case 3: // 8-bit intensity
            out.r = out.g = out.b = v;
            break;
        case 4: { // 8-bit alpha/intensity 4-4
            const u8 a = expand4((v >> 4) & 0xfu);
            const u8 i = expand4(v & 0xfu);
            out.a = a;
            out.r = out.g = out.b = i;
            break;
        }
        case 5: // 8-bit palette
            return fetch_palette_texel(v);
        default:
            break;
        }
    } else {
        const std::size_t next = address + 1 < sampler.size ? address + 1 : 0;
        const u16 v = u16(texture[address]) | (u16(texture[next]) << 8);
        switch (format) {
        case 8: // ARGB 8-3-3-2
            out.a = u8(v >> 8);
            out.r = expand3((v >> 5) & 7u);
            out.g = expand3((v >> 2) & 7u);
            out.b = expand2(v & 3u);
            break;
        case 9: { // AYIQ 8-4-2-2
            out.a = u8(v >> 8);
            const unsigned y = (v >> 4) & 0xfu;
            const u8 yy = ncc_y(ncc1 ? device.ncc1_ : device.ncc0_, y);
            out.r = out.g = out.b = yy;
            break;
        }
        case 10: // RGB 5-6-5
            return decode_texture_rgb565(v);
        case 11: // ARGB 1-5-5-5
            out.a = (v & 0x8000u) ? 255 : 0;
            out.r = expand5((v >> 10) & 31u);
            out.g = expand5((v >> 5) & 31u);
            out.b = expand5(v & 31u);
            break;
        case 12: // ARGB 4-4-4-4
            return decode_texture_argb4444(v);
        case 13: // alpha/intensity 8-8
            out.a = u8(v >> 8);
            out.r = out.g = out.b = u8(v);
            break;
        case 14: // alpha/palette 8-8
            return fetch_palette_texel(u8(v), u8(v >> 8));
        default:
            break;
        }
    }
    return out;
}

Voodoo::Texel Voodoo::RasterContext::sample_level(const TextureSampler& sampler, int level,
                                  float s, float t, bool bilinear) const {
    const TextureLevel& mip = sampler.levels[level];
    const bool clamp_s = (sampler.mode & (1u << 6)) != 0;
    const bool clamp_t = (sampler.mode & (1u << 7)) != 0;

    const auto wrap_coord = [](int i, int size, bool clamp_mode) -> unsigned {
        if (clamp_mode) return unsigned(clamp_int(i, 0, size - 1));
        // Each mip dimension is a power of two, including for non-square textures.
        return unsigned(i) & unsigned(size - 1);
    };
    const auto column = [&](int i) {
        return wrap_coord(i, mip.width, clamp_s) * sampler.bytes;
    };
    const auto row = [&](int j) {
        return mip.base + wrap_coord(j, mip.height, clamp_t) * mip.row_bytes;
    };

    // The iterators count level-0 texels on both axes. Mipmapping scales
    // both by the level; the aspect ratio controls the wrap/clamp bounds.
    constexpr int max_coord = 1'000'000;
    const float u = std::clamp(s * mip.scale - 0.5f, -float(max_coord), float(max_coord));
    const float v = std::clamp(t * mip.scale - 0.5f, -float(max_coord), float(max_coord));
    const int i0 = int(std::floor(u));
    const int j0 = int(std::floor(v));
    const auto col0 = column(i0);
    const auto row0 = row(j0);
    if (!bilinear) {
        return fetch_texel(sampler, row0 + col0);
    }

    const float fu = u - float(i0);
    const float fv = v - float(j0);

    const auto col1 = column(std::min(i0 + 1, max_coord));
    const auto row1 = row(std::min(j0 + 1, max_coord));
    const auto gather = [&](auto fetch) {
        return std::array{fetch(row0 + col0), fetch(row0 + col1),
                          fetch(row1 + col0), fetch(row1 + col1)};
    };
#if !defined(OLDBOX_VOODOO_SCALAR) && (defined(OLDBOX_VOODOO_NEON) || defined(OLDBOX_VOODOO_SSE2))
    using namespace voodoo_texture_filter;
    if (const std::size_t mask = sampler.mask) {
        const u8* memory = texture.data();
        if (sampler.format == 5) {
            // Palette entries already have the required B, G, R byte order.
            const auto taps = gather([&](std::size_t address) {
                return device.clut_[memory[address & mask]];
            });
            const u32 bgra = bilinear_bgra(load_bgra_taps(taps), fu, fv);
            return {u8(bgra >> 16), u8(bgra >> 8), u8(bgra), 255};
        }
        if (sampler.format >= 10 && sampler.format <= 12) {
            const auto taps = gather([&](std::size_t address) {
                // The mask preserves the even 16-bit texel address, including
                // the last texel in RAM. Both SIMD paths are little-endian.
                u16 value;
                std::memcpy(&value, memory + (address & mask), sizeof(value));
                return value;
            });
            const bool opaque = sampler.format == 10;
            const auto channels = opaque ? expand_rgb565_taps(taps)
                                : sampler.format == 11 ? expand_argb1555_taps(taps)
                                                       : expand_argb4444_taps(taps);
            const u32 bgra = bilinear_bgra(channels, fu, fv);
            return {u8(bgra >> 16), u8(bgra >> 8), u8(bgra), opaque ? u8(255) : u8(bgra >> 24)};
        }
    }
    const auto [c00, c10, c01, c11] = gather([&](std::size_t address) { return fetch_texel(sampler, address); });
#else
    const auto [c00, c10, c01, c11] = [&] {
        const std::size_t mask = sampler.mask;
        if (mask) {
            const u8* memory = texture.data();
            const auto read16 = [&](std::size_t address) {
                // Mip bases, row strides and 16-bit columns are even.
                // The power-of-two mask preserves alignment at the RAM boundary.
                address &= mask;
                return u16(u16(memory[address]) | (u16(memory[address + 1]) << 8));
            };
            switch (sampler.format) {
            case 5:
                return gather([&](std::size_t address) {
                    return fetch_palette_texel(memory[address & mask]);
                });
            case 10:
                return gather([&](std::size_t address) {
                    return decode_texture_rgb565(read16(address));
                });
            case 12:
                return gather([&](std::size_t address) {
                    return decode_texture_argb4444(read16(address));
                });
            }
        }
        return gather([&](std::size_t address) { return fetch_texel(sampler, address); });
    }();
#endif
    const auto lerp = [&](u8 a, u8 b, u8 c, u8 d) {
        return voodoo_texture_filter::bilinear_scalar_channel(a, b, c, d, fu, fv);
    };
    Texel out;
    out.r = lerp(c00.r, c10.r, c01.r, c11.r);
    out.g = lerp(c00.g, c10.g, c01.g, c11.g);
    out.b = lerp(c00.b, c10.b, c01.b, c11.b);
    out.a = lerp(c00.a, c10.a, c01.a, c11.a);
    return out;
}

Voodoo::Texel Voodoo::RasterContext::sample_texture(const TextureSampler& sampler, float s, float t, float lod,
                                    float lodmin, float lodmax, bool bilinear) const {
    if (!sampler.size || !finite(s) || !finite(t)) return {};
    const float clamped_lod = std::clamp(lod, 0.0f, 8.0f);
    if (sampler.tlod & (1u << 19)) {
        const bool valid_range = lodmin <= lodmax;
        const int first = valid_range ? int(std::floor(lodmin + 0.5f)) : 0;
        const int last = valid_range ? int(std::floor(lodmax + 0.5f)) : 8;
        const int first_resident = first + int(!level_present(sampler.tlod, first));
        const int last_resident = last - int(!level_present(sampler.tlod, last));
        if (first_resident > last_resident) return {};

        // Split packing stores every other level. Use the closest resident
        // level, rounding ties toward the coarser mip. Section 3.1 requires
        // two passes for trilinear filtering on a single TREX.
        const float resident_index = (clamped_lod - float(first_resident)) * 0.5f;
        const int nearest = first_resident + 2 * int(std::floor(resident_index + 0.5f));
        const int level = std::clamp(nearest, first_resident, last_resident);
        return sample_level(sampler, level, s, t, bilinear);
    }
    const bool trilinear = (sampler.mode & (1u << 30)) != 0;
    if (trilinear && bilinear) {
        const int level = clamp_int(int(std::floor(clamped_lod)), 0, 8);
        const float frac = clamped_lod - float(level);
        const Texel a = sample_level(sampler, level, s, t, true);
        const Texel b = sample_level(sampler, std::min(level + 1, 8), s, t, true);
        const auto mix = [&](u8 x, u8 y) {
            return clamp_u8(int(std::lround(float(x) + (float(y) - float(x)) * frac)));
        };
        Texel out;
        out.r = mix(a.r, b.r);
        out.g = mix(a.g, b.g);
        out.b = mix(a.b, b.b);
        out.a = mix(a.a, b.a);
        return out;
    }
    const int level = clamp_int(int(std::floor(clamped_lod + 0.5f)), 0, 8);
    return sample_level(sampler, level, s, t, bilinear);
}

// ---------------------------------------------------------------------------
// Alpha / fog / combine units
// ---------------------------------------------------------------------------

namespace {

u8 scale_texel(u8 texel, u8 iterated) {
    return u8((u32(texel) * (u32(iterated) + 1u)) >> 8);
}

// Both FBI combiners use the same control layout relative to zero_other.
// In SST-1 §5.16 the factor enters an XOR with inverted reverse_blend,
// then a +1 stage. The signed product drops eight fractional bits.
u8 combine_channel(u32 control, u8 other, u8 local, u8 local_alpha, int selected_factor) {
    int input = (control & 1u) ? 0 : int(other);
    if (control & (1u << 1)) input -= local;
    const int factor = (control & (1u << 5)) ? selected_factor + 1 : 256 - selected_factor;
    int result = (input * factor) >> 8;
    switch ((control >> 6) & 3u) {
    case 1: result += local; break;
    case 2: result += local_alpha; break;
    default: break;
    }
    const u8 clamped = clamp_u8(result);
    return (control & (1u << 8)) ? u8(clamped ^ 0xffu) : clamped;
}

} // namespace

u32 Voodoo::RasterContext::combine(const Triangle& draw, u32 iterated_rgb, u8 iterated_alpha,
                                   u32 tex_rgb, u8 tex_alpha, u8 other_alpha, u8 z) {
    const u32 cp = draw.color_path;
    const u32 c0 = draw.color0;
    const u32 c1 = draw.color1;
    const auto channel = [](u32 color, unsigned shift) { return u8(color >> shift); };

    u32 other_rgb = 0;
    switch (cp & 3u) {
    case 0: other_rgb = iterated_rgb; break;
    case 1: other_rgb = tex_rgb; break;
    case 2: other_rgb = c1; break;
    }

    const bool select_color0 = (cp & (1u << 7)) ? (tex_alpha & 0x80u) != 0
                                                : (cp & (1u << 4)) != 0;
    const u32 local_rgb = select_color0 ? c0 : iterated_rgb;
    u8 local_alpha = iterated_alpha;
    switch ((cp >> 5) & 3u) {
    case 1: local_alpha = channel(c0, 24); break;
    case 2: local_alpha = z; break;
    }

    const auto select_factor = [&](u32 selector, u8 local) -> int {
        switch (selector) {
        case 1: return local;
        case 2: return other_alpha;
        case 3: return local_alpha;
        case 4: return tex_alpha;
        default: return 0;
        }
    };
    const auto rgb = [&](unsigned shift) {
        const u8 local = channel(local_rgb, shift);
        return combine_channel(cp >> 8, channel(other_rgb, shift), local, local_alpha,
                               select_factor((cp >> 10) & 7u, local));
    };
    const u8 alpha = combine_channel(cp >> 17, other_alpha, local_alpha, local_alpha,
                                     select_factor((cp >> 19) & 7u, local_alpha));
    return (u32(alpha) << 24) | pack_rgb(rgb(16), rgb(8), rgb(0));
}

u8 Voodoo::RasterContext::fog_alpha(u32 fm, float w, u8 iterated_alpha, u8 z) const {
    if (fm & (1u << 4)) return z;
    if (fm & (1u << 3)) return iterated_alpha;
    float f = std::clamp(w, 0.0f, 1.0f);
    int index = int(f * 64.0f);
    if (index < 0) index = 0;
    if (index > 63) index = 63;
    const float frac = f * 64.0f - float(index);
    const float alpha = float(device.fog_table_alpha_[index]) +
                        frac * (float(device.fog_table_delta_[index]) / 4.0f);
    return clamp_u8(int(std::lround(alpha)));
}

u32 Voodoo::RasterContext::apply_fog(const Triangle& draw, u32 rgb, u8 iterated_alpha, u8 z, float w) const {
    const u32 fm = draw.fog_mode;
    if (!(fm & 1u)) return rgb;
    const u32 fog_color = draw.fog_color;
    const u8 fr = u8(fog_color >> 16);
    const u8 fg = u8(fog_color >> 8);
    const u8 fb = u8(fog_color);
    const bool mult = (fm & (1u << 2)) == 0;
    if (fm & (1u << 5)) {
        // The constant mux bypasses the fog multiplier and its fogadd input.
        const u32 source = mult ? rgb : 0;
        return pack_rgb(clamp_u8(int(u8(source >> 16)) + fr),
                        clamp_u8(int(u8(source >> 8)) + fg),
                        clamp_u8(int(u8(source)) + fb));
    }

    const u8 af = fog_alpha(fm, w, iterated_alpha, z);
    const bool add = (fm & (1u << 1)) == 0;

    const auto mix = [&](u8 src, u8 fog_c) -> int {
        int v = 0;
        if (mult) v += (int(src) * (255 - int(af)) + 127) / 255;
        if (add) v += (int(fog_c) * int(af) + 127) / 255;
        return clamp_int(v, 0, 255);
    };
    const u8 r = u8(mix(u8(rgb >> 16), fr));
    const u8 g = u8(mix(u8(rgb >> 8), fg));
    const u8 b = u8(mix(u8(rgb), fb));
    return pack_rgb(r, g, b);
}

u32 Voodoo::RasterContext::blend(u32 am, u32 src, u32 dst, u8 src_alpha,
                                 u8 dst_alpha, u32 src_before_fog) {
    if (!(am & (1u << 4))) return src;

    const auto factor = [&](unsigned code, bool source, u8 src_c, u8 dst_c,
                            u8 src_a, u8 dst_a, u8 before_fog_c) -> int {
        switch (code & 0xfu) {
        case 0x0: return 0;
        case 0x1: return src_a;
        case 0x2: return source ? dst_c : src_c;
        case 0x3: return dst_a;
        case 0x4: return 255;
        case 0x5: return 255 - src_a;
        case 0x6: return source ? 255 - dst_c : 255 - src_c;
        case 0x7: return 255 - dst_a;
        case 0xf:
            return source ? std::min<int>(src_a, 255 - dst_a) : before_fog_c;
        default:
            return 0;
        }
    };
    const unsigned sf = (am >> 8) & 0xfu;
    const unsigned df = (am >> 12) & 0xfu;
    const unsigned asf = (am >> 16) & 0xfu;
    const unsigned adf = (am >> 20) & 0xfu;

    const auto mix_channel = [&](u8 s, u8 d, u8 before) -> u8 {
        const int fa = factor(sf, true, s, d, src_alpha, dst_alpha, before);
        const int fb = factor(df, false, s, d, src_alpha, dst_alpha, before);
        return clamp_u8((int(s) * fa + int(d) * fb + 127) / 255);
    };
    const u8 sr = u8(src >> 16), sg = u8(src >> 8), sb = u8(src);
    const u8 dr = u8(dst >> 16), dg = u8(dst >> 8), db = u8(dst);
    const u8 br = u8(src_before_fog >> 16), bg = u8(src_before_fog >> 8), bb = u8(src_before_fog);
    const u8 r = mix_channel(sr, dr, br);
    const u8 g = mix_channel(sg, dg, bg);
    const u8 b = mix_channel(sb, db, bb);
    (void)asf;
    (void)adf;
    return pack_rgb(r, g, b);
}

// ---------------------------------------------------------------------------
// Triangle rasterizer
// ---------------------------------------------------------------------------

bool Voodoo::RasterContext::test_and_write_depth(int x, int screen_y, const Triangle& draw,
                                                int z, float winv) {
    const u32 fbz = draw.fbz;
    // ---- depth test ----------------------------------------------------
    const u32 za = draw.za_color;
    int depth_src = z;
    if (fbz & (1u << 3)) {
        depth_src = clamp_int(int(std::lround((1.0f - std::clamp(winv, 0.0f, 1.0f)) * 65535.0f)),
                              0, 65535);
    }
    if (fbz & (1u << 16)) depth_src = clamp_int(depth_src + int(za & 0xffffu), 0, 65535);
    const int depth_cmp = (fbz & (1u << 20)) ? int(za & 0xffffu) : depth_src;

    if (fbz & (1u << 4)) {
        const int dst = int(device.read_depth(x, screen_y));
        bool pass = false;
        switch ((fbz >> 5) & 7u) {
        case 0: pass = false; break;
        case 1: pass = depth_cmp < dst; break;
        case 2: pass = depth_cmp == dst; break;
        case 3: pass = depth_cmp <= dst; break;
        case 4: pass = depth_cmp > dst; break;
        case 5: pass = depth_cmp != dst; break;
        case 6: pass = depth_cmp >= dst; break;
        case 7: pass = true; break;
        }
        if (!pass) {
            ++counts.z_fail;
            return false;
        }
        if (fbz & (1u << 10)) device.write_depth(x, screen_y, u16(depth_src));
    }

    return true;
}

template<ColorPipeline Pipeline>
void Voodoo::RasterContext::shade_pixel(int x, int y, int screen_y, const Triangle& draw,
                                       u32& stipple, const TextureSampler* sampler) {
    constexpr bool texture_times_iterated = Pipeline == ColorPipeline::TextureTimesIterated;
    constexpr bool direct_texture = Pipeline == ColorPipeline::DirectTexture ||
                                    Pipeline == ColorPipeline::ModulatedTexture;
    const Params& p = draw.params;
    const bool subpixel = (draw.color_path & (1u << 26)) != 0;
    const u32 fbz = draw.fbz;
    const float px = float(x) + (subpixel ? 0.5f : 0.0f);
    const float py = float(y) + (subpixel ? 0.5f : 0.0f);
    const float ox = px - p.ax;
    const float oy = py - p.ay;

    float r = p.r + ox * p.drdx + oy * p.drdy;
    float g = p.g + ox * p.dgdx + oy * p.dgdy;
    float b = p.b + ox * p.dbdx + oy * p.dbdy;
    float a = p.a + ox * p.dadx + oy * p.dady;
    float zf = p.z + ox * p.dzdx + oy * p.dzdy;
    float sw = p.s + ox * p.dsdx + oy * p.dsdy;
    float tw = p.t + ox * p.dtdx + oy * p.dtdy;
    float winv = p.w + ox * p.dwdx + oy * p.dwdy;
    if (!finite(r) || !finite(g) || !finite(b) || !finite(a) || !finite(zf) ||
        !finite(sw) || !finite(tw) || !finite(winv)) {
        return;
    }

    ++counts.in;

    // ---- stipple masking ----------------------------------------------
    if (fbz & (1u << 2)) {
        if (fbz & (1u << 12)) {
            // 4x8 spatial pattern: Y[1:0] selects the byte, X[2:0] the bit.
            const u32 row = u32(screen_y & 3);
            const u8 bits = u8(stipple >> (row * 8));
            const unsigned sel = 7u - unsigned(x & 7);
            if ((bits & (1u << sel)) == 0) return;
        } else {
            // Rotate mode: bit 31 masks the pixel and the register is
            // rotated right-to-left for every processed pixel.
            const bool enabled = (stipple & 0x80000000u) != 0;
            stipple = std::rotl(stipple, 1);
            if (!enabled) return;
        }
    }

    u8 iter_a = 0;
    u32 iter_rgb = 0;
    if constexpr (Pipeline == ColorPipeline::General) {
        iter_rgb = pack_rgb(color_to_u8(r), color_to_u8(g), color_to_u8(b));
        iter_a = color_to_u8(a);
    }
    const int z_int = clamp_int(int(std::floor(std::clamp(zf, -1.0e6f, 1.0e6f))), 0, 65535);
    const u8 z8 = u8(z_int >> 8);

    if constexpr (direct_texture) {
        // Chroma and alpha rejection are disabled by the draw dispatch.
        // A depth failure can therefore finish the pixel before the
        // side-effect-free TREX lookup, preserving the failure counters.
        if (!test_and_write_depth(x, screen_y, draw, z_int, winv)) return;
    }

    // ---- texture lookup ------------------------------------------------
    u32 tex_rgb = 0x00ffffffu;
    u8 tex_a = 255;
    const u32 cp = draw.color_path;
    const bool textured = Pipeline != ColorPipeline::General || sampler;
    if (textured) {
        const u32 tmode = sampler->mode;
        float s = sw, t = tw;
        const bool perspective = (tmode & 1u) != 0;
        if (perspective) {
            if (std::abs(winv) > 1e-9f) {
                s = sw / winv;
                t = tw / winv;
            } else {
                s = 0.0f;
                t = 0.0f;
            }
        }
        if ((tmode & (1u << 3)) && winv < 0.0f) {
            s = 0.0f;
            t = 0.0f;
        }

        const u32 tlod = sampler->tlod;
        const float lodmin = float(tlod & 0x3fu) / 4.0f;
        const float lodmax = std::min(8.0f, float((tlod >> 6) & 0x3fu) / 4.0f);
        float lod = lodmin;
        if (lodmin != lodmax) {
            float dsdx = p.dsdx, dtdx = p.dtdx, dsdy = p.dsdy, dtdy = p.dtdy;
            if (perspective && std::abs(winv) > 1e-9f) {
                const float w2 = winv * winv;
                dsdx = (p.dsdx * winv - sw * p.dwdx) / w2;
                dtdx = (p.dtdx * winv - tw * p.dwdx) / w2;
                dsdy = (p.dsdy * winv - sw * p.dwdy) / w2;
                dtdy = (p.dtdy * winv - tw * p.dwdy) / w2;
            }
            const float gx = std::hypot(dsdx, dtdx);
            const float gy = std::hypot(dsdy, dtdy);
            const float texels = std::max(gx, gy);
            lod = texels > 1e-9f ? std::log2(texels) : 0.0f;
            const float lodbias = float(sign_extend<i32>((tlod >> 12) & 0x3fu, 6)) / 4.0f;
            lod += lodbias;
            if (tmode & (1u << 4)) lod += 0.375f;
            lod = std::clamp(lod, 0.0f, 8.0f);
            if (lodmin <= lodmax) lod = std::clamp(lod, lodmin, lodmax);
        }
        if (tlod & (1u << 23)) lod = std::floor(lod);

        const bool minification = lod > lodmin;
        const bool bilinear = minification ? (tmode & (1u << 1)) != 0
                                           : (tmode & (1u << 2)) != 0;
        const Texel texel = sample_texture(*sampler, s, t, lod, lodmin, lodmax, bilinear);
        tex_rgb = pack_rgb(texel.r, texel.g, texel.b);
        tex_a = texel.a;
    }

    const u32 am = draw.alpha_mode;
    u8 src_a = 0;
    u32 before_fog = tex_rgb;
    u32 shaded = tex_rgb;
    if constexpr (!direct_texture) {
        // ---- chroma key ----------------------------------------------------
        // The comparison happens immediately after texture lookup, before the
        // colour combine unit and the fog unit.
        const u32 chroma = draw.chroma_key;
        const u32 chroma_rgb = textured ? tex_rgb : iter_rgb;
        if ((fbz & (1u << 1)) &&
            ((chroma_rgb >> 16) & 0xffu) == ((chroma >> 16) & 0xffu) &&
            ((chroma_rgb >> 8) & 0xffu) == ((chroma >> 8) & 0xffu) &&
            (chroma_rgb & 0xffu) == (chroma & 0xffu)) {
            ++counts.chroma_fail;
            return;
        }

        // ---- alpha mask and colour / alpha combine ------------------------
        u8 other_alpha = 0;
        if constexpr (texture_times_iterated) {
            other_alpha = tex_a;
        } else {
            switch ((cp >> 2) & 3u) {
            case 0: other_alpha = iter_a; break;
            case 1: other_alpha = tex_a; break;
            case 2: other_alpha = u8(draw.color1 >> 24); break;
            }
        }
        // The mask checks the a_other selector output before the ACU arithmetic.
        if ((fbz & (1u << 13)) && (other_alpha & 1u) == 0) {
            ++counts.alpha_fail;
            return;
        }
        if constexpr (texture_times_iterated) {
            // No RGB dependency in the ACU. Defer RGB conversion and
            // multiplication until the pixel has passed the alpha test.
            iter_a = color_to_u8(a);
            src_a = scale_texel(tex_a, iter_a);
        } else {
            const u32 argb = combine(draw, iter_rgb, iter_a, tex_rgb, tex_a, other_alpha, z8);
            before_fog = argb & 0x00ffffffu;
            src_a = u8(argb >> 24);
        }

        // ---- alpha test ----------------------------------------------------
        if (am & 1u) {
            const int ref = int((am >> 24) & 0xffu);
            const int val = int(src_a);
            bool pass = false;
            switch ((am >> 1) & 7u) {
            case 0: pass = false; break;
            case 1: pass = val < ref; break;
            case 2: pass = val == ref; break;
            case 3: pass = val <= ref; break;
            case 4: pass = val > ref; break;
            case 5: pass = val != ref; break;
            case 6: pass = val >= ref; break;
            case 7: pass = true; break;
            }
            if (!pass) {
                ++counts.alpha_fail;
                return;
            }
        }

        if constexpr (texture_times_iterated) {
            before_fog = pack_rgb(scale_texel(u8(tex_rgb >> 16), color_to_u8(r)),
                                  scale_texel(u8(tex_rgb >> 8), color_to_u8(g)),
                                  scale_texel(u8(tex_rgb), color_to_u8(b)));
        }
        // ---- fog -----------------------------------------------------------
        shaded = apply_fog(draw, before_fog, iter_a, z8, winv);
    }

    if constexpr (!direct_texture) {
        if (!test_and_write_depth(x, screen_y, draw, z_int, winv)) return;
    }

    // ---- alpha blending ------------------------------------------------
    if constexpr (Pipeline == ColorPipeline::ModulatedTexture) {
        const Rgba8 dst = expand_565(device.read_color(draw.buffer, x, screen_y));
        // Both (zero, source color) and (destination color, zero) reduce
        // to one product per channel, with the same rounding as blend().
        const auto modulate = [](u8 s, u8 d) { return u8((int(s) * int(d) + 127) / 255); };
        shaded = pack_rgb(modulate(u8(shaded >> 16), dst.r),
                          modulate(u8(shaded >> 8), dst.g), modulate(u8(shaded), dst.b));
    } else if (am & (1u << 4)) {
        const Rgba8 dst = expand_565(device.read_color(draw.buffer, x, screen_y));
        const u32 dst_rgb = pack_rgb(dst.r, dst.g, dst.b);
        const u8 dst_alpha = 255;
        shaded = blend(am, shaded, dst_rgb, src_a, dst_alpha, before_fog);
    }

    // ---- write back ----------------------------------------------------
    if (!(fbz & (1u << 9))) {
        // The colour mask disables the memory write but the pixel still
        // counts as processed by the pipeline.
        ++counts.out;
        return;
    }
    const bool dither = (fbz & (1u << 8)) != 0;
    const bool mode2x2 = (fbz & (1u << 11)) != 0;
    const u16 out = dither_565(u8(shaded >> 16), u8(shaded >> 8), u8(shaded), x, screen_y, dither, mode2x2);
    device.write_color(draw.buffer, x, screen_y, out);
    ++counts.out;
}

void Voodoo::execute_triangle() {
    ++triangles_;
    perf().add_event(PerfNode::Voodoo);
    const Params& p = params_;

    // Interpolate in the programmed vertex coordinates. The framebuffer
    // address and the scissor window use screen coordinates.
    const u32 fbz = reg(reg_fbz_mode);
    const bool bottom_up = (fbz & (1u << 17)) != 0;
    const int y_origin = int(reg(reg_fbi_init3) >> 22);

    if (!finite(p.ax) || !finite(p.ay) || !finite(p.bx) || !finite(p.by) ||
        !finite(p.cx) || !finite(p.cy)) {
        return;
    }

    const float min_y = std::min({p.ay, p.by, p.cy});
    const float max_y = std::max({p.ay, p.by, p.cy});
    if (!(max_y > min_y)) return; // degenerate

    // A zero-area (collinear) triangle has no interior.
    const float area = (p.bx - p.ax) * (p.cy - p.ay) - (p.by - p.ay) * (p.cx - p.ax);
    if (std::abs(area) < 1e-6f) return;

    int y0 = int(std::ceil(std::clamp(min_y, -1.0e6f, 1.0e6f) - 0.5f));
    int y1 = int(std::floor(std::clamp(max_y, -1.0e6f, 1.0e6f) - 0.5f));
    int clip_left = 0, clip_right = width_ - 1, clip_low = 0, clip_high = height_ - 1;
    const bool clipping = (fbz & 1u) != 0;
    if (clipping) {
        const u32 lr = reg(reg_clip_lr);
        const u32 ly = reg(reg_clip_y);
        clip_left = std::max(clip_left, int((lr >> 16) & 0x3ffu));
        clip_right = std::min(clip_right, int(lr & 0x3ffu) - 1);
        clip_low = std::max(clip_low, int((ly >> 16) & 0x3ffu));
        clip_high = std::min(clip_high, int(ly & 0x3ffu) - 1);
    }
    y0 = std::max(y0, bottom_up ? y_origin - clip_high : clip_low);
    y1 = std::min(y1, bottom_up ? y_origin - clip_low : clip_high);
    if (y0 > y1) return;

    const u32 cp = reg(reg_fbz_color_path);
    const bool textured = (cp & (1u << 27)) != 0 && (reg(reg_fbi_init3) & (1u << 6)) == 0;
    const int buffer = color_buffer(int((fbz >> 14) & 3u));
    const u32 am = reg(reg_alpha_mode);
    const u32 fog = reg(reg_fog_mode);
    Triangle draw{params_, textured ? make_texture_sampler() : TextureSampler{},
                  fbz, cp, am, fog, reg(reg_fog_color),
                  reg(reg_za_color), reg(reg_chroma_key), reg(reg_color0), reg(reg_color1),
                  reg(reg_stipple), y0, y1, clip_left, clip_right, y_origin, buffer, textured,
                  select_color_pipeline(textured, cp, fbz, am, fog)};

    const bool rotating_stipple = (fbz & (1u << 2)) && !(fbz & (1u << 12));
    if (prepare_raster_workers(rotating_stipple)) {
        raster_workers_->pending.emplace_back(draw);
        dispatch_raster_if_ready();
        return;
    }

    PerfScope scope(PerfNode::Voodoo);
    RasterContext raster{*this, tmu_};
    raster.render(draw, 0, 1, draw.stipple);
    merge_pixels(raster.counts);
    if (rotating_stipple) set_reg(reg_stipple, draw.stipple);
}

void Voodoo::RasterContext::render(const Triangle& draw, int row, int step, u32& stipple) {
    switch (draw.color_pipeline) {
    case ColorPipeline::General:
        return render_triangle<ColorPipeline::General>(draw, row, step, stipple);
    case ColorPipeline::DirectTexture:
        return render_triangle<ColorPipeline::DirectTexture>(draw, row, step, stipple);
    case ColorPipeline::ModulatedTexture:
        return render_triangle<ColorPipeline::ModulatedTexture>(draw, row, step, stipple);
    case ColorPipeline::TextureTimesIterated:
        return render_triangle<ColorPipeline::TextureTimesIterated>(draw, row, step, stipple);
    }
}

template<ColorPipeline Pipeline>
void Voodoo::RasterContext::render_triangle(const Triangle& draw, int row, int step, u32& stipple) {
    const Params& p = draw.params;
    const bool bottom_up = (draw.fbz & (1u << 17)) != 0;
    const bool clipping = (draw.fbz & 1u) != 0;
    const TextureSampler* sampler = draw.textured ? &draw.sampler : nullptr;
    const float vx[3] = {p.ax, p.bx, p.cx};
    const float vy[3] = {p.ay, p.by, p.cy};

    for (int y = first_owned_row(draw.y0, draw.y_origin, bottom_up, row, step);
         y <= draw.y1; y += step) {
        const int screen_y = bottom_up ? draw.y_origin - y : y;
        const float yc = float(y) + 0.5f;
        float crossings[4];
        int count = 0;
        for (int e = 0; e < 3; ++e) {
            const int n = (e + 1) % 3;
            const float ax = vx[e], ay = vy[e];
            const float bx = vx[n], by = vy[n];
            if (std::abs(by - ay) < 1e-9f) continue;
            const float lo = std::min(ay, by);
            const float hi = std::max(ay, by);
            if (yc < lo || yc > hi) continue;
            const float x = ax + (yc - ay) * (bx - ax) / (by - ay);
            if (count < 4) crossings[count++] = x;
        }
        if (count < 2) continue;
        // Only three edges can cross a scanline, so a tiny insertion sort is
        // both simpler and cheaper than a general sort.
        for (int i = 1; i < count; ++i) {
            const float value = crossings[i];
            int j = i - 1;
            while (j >= 0 && crossings[j] > value) {
                crossings[j + 1] = crossings[j];
                --j;
            }
            crossings[j + 1] = value;
        }
        const float left = crossings[0];
        const float right = crossings[count - 1];
        int x0 = int(std::ceil(std::clamp(left, -1.0e6f, 1.0e6f) - 0.5f));
        int x1 = int(std::floor(std::clamp(right, -1.0e6f, 1.0e6f) - 0.5f));
        if (clipping) {
            x0 = std::max(x0, draw.clip_left);
            x1 = std::min(x1, draw.clip_right);
        }
        x0 = std::max(x0, 0);
        x1 = std::min(x1, device.width_ - 1);
        for (int x = x0; x <= x1; ++x)
            shade_pixel<Pipeline>(x, y, screen_y, draw, stipple, sampler);
    }
}

void Voodoo::fast_fill() {
    const u32 lr = reg(reg_clip_lr);
    const u32 ly = reg(reg_clip_y);
    const u32 fbz = reg(reg_fbz_mode);
    const bool bottom_up = (fbz & (1u << 17)) != 0;
    const int y_origin = int(reg(reg_fbi_init3) >> 22);
    const int left = int((lr >> 16) & 0x3ffu);
    const int right = std::min(int(lr & 0x3ffu), width_);
    const int low = std::max(int((ly >> 16) & 0x3ffu), bottom_up ? y_origin - height_ + 1 : 0);
    const int high = std::min(int(ly & 0x3ffu), bottom_up ? y_origin + 1 : height_);
    if (right <= left || high <= low) return;

    const Fill fill{left, right, low, high, y_origin, color_buffer(int((fbz >> 14) & 3u)),
                    fbz, reg(reg_color1), u16(reg(reg_za_color))};
    if (prepare_raster_workers()) {
        raster_workers_->pending.emplace_back(fill);
        dispatch_raster_if_ready();
        return;
    }

    PerfScope scope(PerfNode::Voodoo);
    RasterContext raster{*this, tmu_};
    raster.render(fill, 0, 1);
    merge_pixels(raster.counts);
}

void Voodoo::RasterContext::render(const Fill& fill, int row, int step) {
    const u8 r = u8(fill.color >> 16), g = u8(fill.color >> 8), b = u8(fill.color);
    const u32 fbz = fill.fbz;
    const bool dither = (fbz & (1u << 8)) != 0;
    const bool mode2x2 = (fbz & (1u << 11)) != 0;
    const bool bottom_up = (fbz & (1u << 17)) != 0;
    for (int y = first_owned_row(fill.low, fill.y_origin, bottom_up, row, step);
         y < fill.high; y += step) {
        const int sy = bottom_up ? fill.y_origin - y : y;
        for (int x = fill.left; x < fill.right; ++x) {
            if (fbz & (1u << 9)) {
                const u16 color = dither_565(r, g, b, x, sy, dither, mode2x2);
                device.write_color(fill.buffer, x, sy, color);
                ++counts.out;
            }
            if (fbz & (1u << 10)) device.write_depth(x, sy, fill.depth);
        }
    }
}

void Voodoo::swap_buffers() {
    // Double buffering exchanges the two physical buffers independently
    // of the relative draw selection in fbzMode.
    display_buffer_ = color_buffer(1);
    draw_buffer_ = display_buffer_;
    if (!passthrough_) {
        output_enabled_ = true;
        ++display_swap_generation_;
    }
    update_output();
    ++frames_;
    if (!passthrough_ && output_enabled_ && display_consumer_)
        (*display_consumer_)(frame(), scanout_revision_);
}

void Voodoo::update_output(bool refresh) {
    if (!refresh || (raster_workers_ && raster_workers_->may_write_scanout()))
        flush_raster();
    // 565 framebuffer -> host XRGB surface.  It runs from tick() once per
    // frame and from the guest's swapbuffer command; both are Voodoo work.
    PerfScope scope(PerfNode::Voodoo);
    const std::size_t n = std::size_t(width_) * std::size_t(height_);
    const bool resized = output_.size() != n;
    if (resized) output_.assign(n, 0xff000000u);
    // A refresh of the same plane may contain direct front-buffer writes.
    // Compare all pixels, including small changes that a sample could miss.
    u32 delta = 0;

    // Plane spacing locates the start of the displayed buffer; its pixels
    // are contiguous even if the programmed spacing overlaps another plane.
    const std::size_t base = color_base(display_buffer_ & 1);
    const std::size_t available = base < fbi_.size() ? std::min(n, (fbi_.size() - base) / 2) : 0;
    if (available != 0) {
        const u8* src = fbi_.data() + base;
        u32* dst = output_.data();
        for (std::size_t i = 0; i < available; ++i) {
            const u16 v = u16(src[i * 2]) | (u16(src[i * 2 + 1]) << 8);
            const Rgba8 c = expand_565(v);
            const u32 pixel = 0xff000000u | pack_rgb(c.r, c.g, c.b);
            if (refresh) delta |= dst[i] ^ pixel;
            dst[i] = pixel;
        }
    }
    // Unbacked pixels (including any incomplete last word) read as zero.
    if (refresh) {
        for (std::size_t i = available; i < n; ++i)
            delta |= output_[i] ^ 0xff000000u;
    }
    std::fill(output_.begin() + available, output_.end(), 0xff000000u);
    if (!refresh || resized || delta != 0) ++scanout_revision_;
}

VideoFrame Voodoo::frame() const {
    VideoFrame f;
    f.pixels = output_.empty() ? nullptr : output_.data();
    f.width = width_;
    f.height = height_;
    f.stride = width_;
    f.serial = frames_;
    return f;
}

} // namespace oldbox
