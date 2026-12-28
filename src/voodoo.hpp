#pragma once
#include "pci.hpp"
#include "video.hpp"

namespace oldbox {

// 3dfx Voodoo Graphics (SST-1): one FBI and one TREX.  The rasterizer below
// is a from-scratch implementation of the register-level pipeline documented
// in the Voodoo Graphics Specification: triangle setup, edge walking,
// perspective-correct texture coordinate division, mip levels, bilinear
// filtering, chroma key, alpha test/blend, fog, depth test and the FBI/TREX
// command FIFO semantics.
class Voodoo : public PciDevice, public MemoryDevice, public VideoSource {
    friend class StateCodec;
public:
    enum class TextureLodLayout { Sst1, Extended28 };

    static constexpr unsigned default_raster_threads = 4;
    static constexpr unsigned max_raster_threads = 8;

    struct RasterStats {
        unsigned threads = 1;
        u64 batches = 0;
        u64 worker_pixels = 0;
        u64 serial_fallbacks = 0;
    };

    Voodoo(Bus& bus, u32 memory_mb, TextureLodLayout lod_layout = TextureLodLayout::Sst1,
           unsigned raster_threads = default_raster_threads);
    ~Voodoo() override;

    void reset();
    void tick(u64 cpu_cycles);
    void load_texture_rom(std::span<const u8> data);
    [[nodiscard]] VideoFrame frame() const override;
    [[nodiscard]] bool output_active() const override { return output_enabled_; }
    [[nodiscard]] bool passthrough() const { return passthrough_; }
    [[nodiscard]] u64 frames() const { return frames_; }
    [[nodiscard]] u64 display_swap_generation() const { return display_swap_generation_; }
    [[nodiscard]] u64 scanout_revision() const { return scanout_revision_; }

    // Host-only observer. Called synchronously on the thread executing a
    // visible SWAPBUFFER, after the raster work and scanout conversion.
    // Pixels may be overwritten as soon as the consumer returns. It must not
    // reenter emulation or retain the borrowed frame.
    using DisplayConsumer = std::function<void(const VideoFrame&, u64 revision)>;
    class ScopedDisplayConsumer {
    public:
        ScopedDisplayConsumer(Voodoo* device, DisplayConsumer consumer)
            : device_(device), consumer_(std::move(consumer)) {
            if (device_) {
                previous_ = device_->display_consumer_;
                device_->display_consumer_ = &consumer_;
            }
        }
        ~ScopedDisplayConsumer() {
            if (device_) device_->display_consumer_ = previous_;
        }
        ScopedDisplayConsumer(const ScopedDisplayConsumer&) = delete;
        ScopedDisplayConsumer& operator=(const ScopedDisplayConsumer&) = delete;
    private:
        Voodoo* device_;
        DisplayConsumer consumer_;
        const DisplayConsumer* previous_ = nullptr;
    };
    [[nodiscard]] u64 triangles() const { return triangles_; }
    [[nodiscard]] u32 status() const;
    [[nodiscard]] RasterStats raster_stats() const;
    // index is the documented register byte address (e.g. 0x104 for
    // fbzColorPath), not a dword index.
    [[nodiscard]] u32 read_reg(u32 index) const;
    void write_reg(u32 index, u32 value);
    [[nodiscard]] std::span<const u8> texture_memory() const { return tmu_; }
    [[nodiscard]] std::span<u8> texture_memory();

    void on_bar_written(u8 index, u32 value, u32 size) override;
    u32 config_read32(u8 off) override;
    void pci_reset() override { reset(); }

    u8 read8(u32 offset) override;
    void write8(u32 offset, u8 value) override;
    u16 read16(u32 offset) override;
    void write16(u32 offset, u16 value) override;
    u32 read32(u32 offset) override;
    void write32(u32 offset, u32 value) override;

private:
    struct Params {
        float ax = 0, ay = 0, bx = 0, by = 0, cx = 0, cy = 0;
        float r = 0, g = 0, b = 0, a = 0, z = 0, s = 0, t = 0, w = 1;
        float drdx = 0, dgdx = 0, dbdx = 0, dadx = 0, dzdx = 0, dsdx = 0, dtdx = 0, dwdx = 0;
        float drdy = 0, dgdy = 0, dbdy = 0, dady = 0, dzdy = 0, dsdy = 0, dtdy = 0, dwdy = 0;
    };
    struct Texel {
        u8 r = 0, g = 0, b = 0, a = 255;
    };
    struct TextureLevel {
        u32 base;
        int width, height;
        unsigned row_bytes;
        float scale;
    };
    struct TextureSampler {
        std::array<TextureLevel, 9> levels;
        u32 mode, tlod;
        int format;
        unsigned bytes;
        std::size_t size, mask;
    };
    struct Triangle;
    struct Fill;
    struct TextureUpload;
    struct RasterContext;
    struct RasterWorkers;

    struct PixelCounts {
        u32 in = 0, chroma_fail = 0, z_fail = 0, alpha_fail = 0, out = 0;
    };

    struct Ics5342 {
        static constexpr u8 pll_control = 0x0e;
        // Power-on M/N pairs from the CLK0 and CLK1 frequency tables.
        std::array<std::array<u8, 2>, 16> pll{{
            {0x7d, 0x50}, {0x55, 0x49}, {0x2a, 0x43}, {0x77, 0x4a},
            {0x79, 0x49}, {0x6f, 0x47}, {0x74, 0x2b}, {0x71, 0x29},
            {}, {}, {0x4f, 0x2b}, {0x79, 0x2e},
        }};
        u8 pll_index = 0;
        u8 pll_byte = 0;
        u8 command = 0;

        [[nodiscard]] u8 read(u8 port);
        void write(u8 port, u8 value);
        void advance_pll();
    };

    // ---- register file -------------------------------------------------
    [[nodiscard]] u32 reg(u32 address) const { return regs_[(address & 0x3ffu) >> 2]; }
    void set_reg(u32 address, u32 value) { regs_[(address & 0x3ffu) >> 2] = value; }
    [[nodiscard]] u32 mmio_reg_index(u32 offset) const;
    [[nodiscard]] u32 read_reg_internal(u32 index) const;
    void write_reg_internal(u32 index, u32 value, bool force);
    [[nodiscard]] u32 status_value() const;

    // ---- frame buffer geometry ----------------------------------------
    void write_geometry_reg(u32 index, u32 value);
    void restore_frame_geometry(int width, int height, std::vector<u32> output);
    [[nodiscard]] u32 color_bytes() const;
    [[nodiscard]] u32 buffer_stride() const;
    [[nodiscard]] int color_buffer(int relative) const;
    [[nodiscard]] u32 color_base(int buffer) const;
    [[nodiscard]] u32 depth_base() const;
    [[nodiscard]] u16 read_color(int buffer, int x, int y) const;
    void write_color(int buffer, int x, int y, u16 value) const;
    [[nodiscard]] u16 read_depth(int x, int y) const;
    void write_depth(int x, int y, u16 value) const;

    // ---- rendering -----------------------------------------------------
    void execute_triangle();
    void fast_fill();
    void swap_buffers();
    void update_output(bool refresh = false);
    void reap_raster() const;
    void dispatch_raster_if_ready();
    void flush_raster() const;
    void clear_raster_queue();
    [[nodiscard]] bool prepare_raster_workers(bool ordered = false);
    void merge_pixels(const PixelCounts& counts) const;

    // ---- texture -------------------------------------------------------
    [[nodiscard]] u32 texture_lod() const;
    [[nodiscard]] unsigned texel_bytes() const;
    void level_size(int level, int& width, int& height) const;
    [[nodiscard]] bool level_present(int level) const;
    [[nodiscard]] static bool level_present(u32 tlod, int level);
    [[nodiscard]] u32 level_offset(int first, int level) const;
    [[nodiscard]] u32 texture_base(int first) const;
    [[nodiscard]] std::size_t texture_address(int level, int s, int t) const;
    [[nodiscard]] TextureSampler make_texture_sampler() const;
    [[nodiscard]] static Texel decode_texture_rgb565(u16 value);
    [[nodiscard]] static Texel decode_texture_argb4444(u16 value);
    // ---- linear frame buffer / texture windows ------------------------
    [[nodiscard]] u8 lfb_read8(u32 offset) const;
    [[nodiscard]] u16 lfb_read16(u32 offset) const;
    [[nodiscard]] u32 lfb_read32(u32 offset) const;
    void lfb_write8(u32 offset, u8 value);
    void lfb_write16(u32 offset, u16 value);
    void lfb_write32(u32 offset, u32 value);
    [[nodiscard]] u8 texture_read8(u32 offset) const;
    void texture_write32(u32 offset, u32 value);

    Bus& bus_;
    const u32 tlod_mask_;
    // Const device reads can commit preceding raster work before observing it.
    mutable std::vector<u8> fbi_;
    std::vector<u8> tmu_;
    std::vector<u8> texture_rom_;
    std::vector<u32> output_;
    std::array<u32, 1024> regs_{};
    std::array<u8, 64> fog_table_alpha_{};
    std::array<u8, 64> fog_table_delta_{};
    std::array<u32, 256> clut_{};
    std::array<u32, 12> ncc0_{};
    std::array<u32, 12> ncc1_{};
    Params params_{};
    mutable PixelCounts pixel_counts_;
    u64 triangles_ = 0;
    u64 frames_ = 0;
    // Host presentation marker. It survives guest resets and snapshot loads.
    u64 display_swap_generation_ = 0;
    // Host-only scanout identity, including refreshes that change pixels,
    // geometry changes and restored/reset surfaces. Neither marker nor
    // consumer is part of the guest snapshot.
    u64 scanout_revision_ = 0;
    const DisplayConsumer* display_consumer_ = nullptr;
    u64 tick_acc_ = 0;
    bool output_enabled_ = false;
    bool passthrough_ = true;
    int width_ = 640;
    int height_ = 480;
    int draw_buffer_ = 0; // Physical index recorded in the existing save format.
    int display_buffer_ = 0;
    u32 bar_base_ = 0;
    Ics5342 dac_;
    u8 dac_read_latch_ = 0;

    unsigned raster_threads_;
    std::unique_ptr<RasterWorkers> raster_workers_;
    mutable RasterStats raster_stats_;
};

} // namespace oldbox
