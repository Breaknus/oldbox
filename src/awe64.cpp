// Sound Blaster 16 / AWE64 card front end: DSP, mixer, MPU-401 and FM.
//
// References: Creative "Sound Blaster Series Hardware Programming Guide"
// (reset sequence, DSP command set, CT1745 mixer, MPU-401 UART mode) and the
// "AWE32/EMU8000 Programmer's Guide" for the wavetable block.  The AWE64
// Gold has no Yamaha YM3812/YMF262: its FM block is Creative CQM, a digital
// OPL3-compatible emulator.  The model below is a small original 2-operator
// FM approximation of that register interface, not a CQM or YMF262 clone; it
// is intentionally limited to what DOS AdLib games need.

#include "audio.hpp"
#include "dma.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace oldbox {
namespace {

constexpr float kInternalRate = 44100.0f;
constexpr float kTwoPi = 6.283185307179586f;

[[nodiscard]] float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

[[nodiscard]] i16 clamp_i16(float v) {
    return i16(std::lround(clampf(v, -32768.0f, 32767.0f)));
}

[[nodiscard]] u32 adpcm_frame_count(u32 bytes, u8 bits, bool reference) {
    if (bytes == 0 || bits == 0) return 0;
    const u32 data_bytes = bytes - (reference ? 1u : 0u);
    return (reference ? 1u : 0u) + (data_bytes * 8u) / bits;
}

// 64-tap windowed-sinc low-pass for the 88.2 kHz -> 44.1 kHz FM decimation.
// Cutoff 16.5 kHz: synthesis harmonics above the 44.1 kHz Nyquist are
// attenuated before they can fold, and the 16-22 kHz range rolls off like
// the real chip through the card's analog output stage.
const std::array<float, 64>& fm_decim_fir() {
    static const std::array<float, 64> table = [] {
        std::array<float, 64> t{};
        constexpr u32 kTaps = 64;
        constexpr double kFc = 16500.0 / 88200.0;  // normalized cutoff
        double sum = 0.0;
        for (u32 i = 0; i < kTaps; ++i) {
            const double x = double(i) - double(kTaps - 1) / 2.0;
            const double sinc = x == 0.0 ? 2.0 * kFc
                : std::sin(2.0 * kTwoPi * kFc * x) / (kTwoPi * x);
            const double w = 0.54 - 0.46 *
                std::cos(kTwoPi * double(i) / double(kTaps - 1));
            t[i] = float(sinc * w);
            sum += t[i];
        }
        for (float& v : t) v = float(v / sum);
        return t;
    }();
    return table;
}

// Mixer level to linear gain.  The CT1745 uses 2 dB steps over 62 dB for
// the 5-bit controls, 4 dB steps over 60 dB for the compatibility controls
// and 6 dB steps over 18 dB for the PC-speaker control.
[[nodiscard]] float level_gain(u8 value, u8 maximum, float range_db) {
    if (maximum == 0 || value == 0) return 0.0f;
    if (value >= maximum) return 1.0f;
    return std::pow(10.0f, -range_db * (1.0f - float(value) / float(maximum)) / 20.0f);
}

} // namespace

Awe64::Awe64(Bus& bus, Dma& dma, const AudioConfig& cfg, u32 cpu_mhz, IrqFn irq)
    : bus_(bus), dma_(dma), cfg_(cfg), cpu_mhz_(cpu_mhz ? cpu_mhz : 233), irq_(std::move(irq)) {
    bus_.map_io(cfg_.sb_base, 0x10, this, "Sound Blaster 16");
    bus_.map_io(u16(cfg_.sb_base + 0x400), 4, this, "EMU8000 Data0");
    bus_.map_io(u16(cfg_.sb_base + 0x800), 4, this, "EMU8000 Data1/2");
    bus_.map_io(u16(cfg_.sb_base + 0xc00), 4, this, "EMU8000 Data3/Pointer");
    bus_.map_io(cfg_.mpu_base, 2, this, "MPU-401");
    bus_.map_io(0x388, 4, this, "OPL3");
    opl3_.set_cpu_mhz(cpu_mhz_);
    // FM synthesizes at twice the internal rate and is decimated by an FIR
    // low-pass in render_fm_block(); see the fm_os_* members in audio.hpp.
    opl3_.set_sample_rate(u32(kInternalRate) * 2);
    reset_mixer();
    reset();
    // The AWE64 Gold ROM dump is not available; use the 1 MiB E-mu GM
    // SoundFont shipped with the project.  A relative path is enough for
    // the normal run-from-the-repository layout, and the parent fallbacks
    // cover starting the binary from build/ or a preset directory.
    const std::array<std::string, 4> candidates = {
        cfg_.wavetable, "assets/audio/1mgm.sf2",
        "../assets/audio/1mgm.sf2", "../../assets/audio/1mgm.sf2"};
    for (const std::string& path : candidates) {
        if (!path.empty() && emu_.load_sf2_file(path)) break;
    }
}

Awe64::~Awe64() {
    bus_.unmap_io(cfg_.sb_base, 0x10);
    bus_.unmap_io(u16(cfg_.sb_base + 0x400), 4);
    bus_.unmap_io(u16(cfg_.sb_base + 0x800), 4);
    bus_.unmap_io(u16(cfg_.sb_base + 0xc00), 4);
    bus_.unmap_io(cfg_.mpu_base, 2);
    bus_.unmap_io(0x388, 4);
}

void Awe64::reset_mixer() {
    mixer_.fill(0);
    // CT1745 compatibility registers.
    mixer_[0x04] = 0xcc;
    mixer_[0x0a] = 0x00;
    mixer_[0x22] = 0xcc;
    mixer_[0x26] = 0xcc;
    // CD audio is an analog input from the drive's 4-pin cable.  Boot it at
    // 0 dB as well: DOS games often start a CD track without programming the
    // mixer, and a real installation leaves the Creative mixer at full scale.
    mixer_[0x28] = 0xcc;
    mixer_[0x2e] = 0x00;
    // Fine-grained 5-bit controls.  The CT1745 reset value is 24/31
    // (-14 dB) for the main paths, but DOS software (Megafortress predates
    // the SB16) never programs the mixer and real installations normally
    // leave it at 0 dB via the Creative mixer utility.  Boot at full scale
    // so OPL3 music is audible without a separate mixer setup.
    mixer_[0x30] = 0x1f;
    mixer_[0x31] = 0x1f;
    mixer_[0x32] = 0x1f;
    mixer_[0x33] = 0x1f;
    mixer_[0x34] = 0x1f;
    mixer_[0x35] = 0x1f;
    mixer_[0x36] = 0x1f; // CD input L
    mixer_[0x37] = 0x1f; // CD input R
    mixer_[0x38] = 0x00;
    mixer_[0x39] = 0x00;
    mixer_[0x3a] = 0x00;
    mixer_[0x3b] = 0x00;
    mixer_[0x3c] = 0x1f; // output switches: Line.L/R, CD.L/R, Mic
    mixer_[0x3d] = 0x15; // input L: Line.L, CD.L, Mic
    mixer_[0x3e] = 0x0b; // input R: Line.R, CD.R, Mic
    mixer_[0x3f] = 0x00;
    mixer_[0x40] = 0x00;
    mixer_[0x41] = 0x00;
    mixer_[0x42] = 0x00;
    mixer_[0x43] = 0x00;
    mixer_[0x44] = 0x08;
    mixer_[0x45] = 0x08;
    mixer_[0x46] = 0x08;
    mixer_[0x47] = 0x08;

    u8 irq_bits = 0;
    switch (cfg_.irq) {
    case 2: irq_bits = 0x01; break;
    case 5: irq_bits = 0x02; break;
    case 7: irq_bits = 0x04; break;
    case 10: irq_bits = 0x08; break;
    default: irq_bits = 0x02; break;
    }
    const auto dma_bit = [](u8 ch) -> u8 {
        switch (ch) {
        case 0: return 0x01;
        case 1: return 0x02;
        case 3: return 0x08;
        case 5: return 0x20;
        case 6: return 0x40;
        case 7: return 0x80;
        default: return 0x02;
        }
    };
    mixer_[0x80] = irq_bits;
    mixer_[0x81] = u8(dma_bit(cfg_.dma8) | dma_bit(cfg_.dma16));
    mixer_[0x82] = 0;
    refresh_mixer_gains();
}

void Awe64::reset() {
    stop_dma();
    reset_mixer();
    mixer_index_ = 0;
    if (irq_pending_) {
        irq_pending_ = false;
        if (irq_) irq_(cfg_.irq, false);
    }
    irq_source_ = 0;
    dsp_reset();
    emu_.reset();
    sample_rate_ = 22050;
    sample_counter_ = 0;
    dma16_ = false;
    dma_auto_ = false;
    dma_paused_ = false;
    dma_running_ = false;
    dma_record_ = false;
    dma_stereo_ = false;
    dma_signed_ = false;
    dma_block_frames_ = 0;
    dma_frames_left_ = 0;
    dsp_block_size_ = 0;
    dma_addr_ = 0;
    dma_len_ = 0;
    dma_pos_ = 0;
    dma_phase_ = 0.0;
    dma_adpcm_bits_ = 0;
    dma_adpcm_ref_ = false;
    dma_adpcm_first_ = true;
    dma_adpcm_half_ = 0;
    dma_adpcm_byte_ = 0;
    dma_adpcm_acc_ = 0;
    dma_adpcm_bits_left_ = 0;
    direct_l_ = direct_r_ = 0;
    dma_prev_l_ = dma_prev_r_ = 0;
    dma_cur_l_ = dma_cur_r_ = 0;
    dac_lp1_l_ = dac_lp2_l_ = 0.0f;
    dac_lp1_r_ = dac_lp2_r_ = 0.0f;
    // Two cascaded one-pole sections at ~16 kHz (SB16 DSP analog output
    // stage) over the internal 44.1 kHz DAC stream.
    dac_lp_a_ = 1.0f - std::exp(-kTwoPi * 16000.0f / kInternalRate);
    direct_active_ = false;
    speaker_on_ = false;
    sb_uart_ = false;
    sb_midi_in_ = false;
    dsp_high_speed_ = false;
    midi_out_pending_ = false;
    dsp_time_constant_ = 0;
    rate_from_tc_ = false;
    dma_word_channel_ = false;
    silence_samples_ = 0;
    silence_irq_ = false;
    mpu_uart_ = false;
    mpu_rx_.clear();
    mpu_rx_pos_ = 0;
    mpu_tx_.clear();
    mpu_cmd_ = 0;
    midi_status_ = 0;
    midi_running_ = 0;
    midi_count_ = 0;
    midi_sysex_ = false;
    opl3_.reset();
    fm_os_hist_.fill(0);
    fm_os_pos_ = 0;
    fm_os_count_ = 0;
    mix_ring_.fill(0);
    mix_generated_ = 0;
    mix_pos_ = 0.0;
    dac_ring_.fill(0);
    dac_written_ = 0;
    dac_read_ = 0;
    fm_ring_.fill(0);
    fm_written_ = 0;
    fm_read_ = 0;
    tick_acc_ = 0;
    dma_tick_clocked_ = false;
}

void Awe64::dsp_reset() {
    stop_dma();
    reset_state_ = 0;
    dsp_ready_ = true;
    dsp_command_ = 0;
    dsp_params_needed_ = 0;
    dsp_params_.clear();
    dsp_clear_output();
    dsp_queue(0xaa);
    sample_rate_ = 22050;
    speaker_on_ = false;
    sb_uart_ = false;
    sb_midi_in_ = false;
    dsp_high_speed_ = false;
    midi_out_pending_ = false;
    rate_from_tc_ = false;
    silence_samples_ = 0;
    silence_irq_ = false;
    clear_irq(0x01);
    clear_irq(0x02);
}

void Awe64::dsp_clear_output() {
    dsp_out_.clear();
    dsp_out_pos_ = 0;
}

void Awe64::dsp_queue(u8 value) {
    if (dsp_out_.size() >= 1024) dsp_clear_output();
    dsp_out_.push_back(value);
}

u8 Awe64::dsp_read() {
    if (dsp_out_pos_ >= dsp_out_.size()) return 0xff;
    const u8 v = dsp_out_[dsp_out_pos_++];
    if (dsp_out_pos_ >= dsp_out_.size()) dsp_clear_output();
    return v;
}

void Awe64::dsp_write(u8 value) {
    // In high-speed DMA mode the DSP accepts no commands (a reset is
    // performed through port 2x6h instead).
    if (dsp_high_speed_) return;
    if (midi_out_pending_) {
        midi_out_pending_ = false;
        midi_feed(value);
        return;
    }
    if (sb_uart_) {
        midi_feed(value);
        return;
    }
    if (dsp_command_ == 0) {
        dsp_command_ = value;
        dsp_params_.clear();
        u8 need = 0;
        if (value == 0x10 || value == 0x40) {
            need = 1;
        } else if (value == 0x14 || value == 0x16 || value == 0x17 || value == 0x24 ||
                   value == 0x74 || value == 0x75 || value == 0x76 || value == 0x77 ||
                   value == 0x41 || value == 0x42 || value == 0x48 || value == 0x80) {
            need = 2;
        } else if (value >= 0xb0 && value <= 0xcf) {
            // Bxh/Cxh: bMode, wLength.LowByte, wLength.HighByte.
            need = 3;
        }
        dsp_params_needed_ = need;
        if (need == 0) dsp_execute();
    } else {
        dsp_params_.push_back(value);
        if (u8(dsp_params_.size()) >= dsp_params_needed_) dsp_execute();
    }
}

void Awe64::dsp_execute() {
    const u8 cmd = dsp_command_;
    const auto p = [&](std::size_t i) -> u8 { return i < dsp_params_.size() ? dsp_params_[i] : 0; };

    switch (cmd) {
    case 0x10: // direct 8-bit DAC
        direct_l_ = i16((int(p(0)) - 128) << 8);
        direct_r_ = direct_l_;
        direct_active_ = true;
        break;
    case 0x14: { // 8-bit single-cycle output
        const u32 frames = (u32(p(0)) | (u32(p(1)) << 8)) + 1;
        start_dma(0, frames, 0x00);
        break;
    }
    case 0x1c: { // 8-bit auto-init output
        const u32 frames = u32(dsp_block_size_) + 1;
        start_dma(0, frames, 0x01);
        break;
    }
    case 0x24: { // 8-bit single-cycle input (record silence)
        const u32 frames = (u32(p(0)) | (u32(p(1)) << 8)) + 1;
        start_dma(0, frames, 0x80);
        break;
    }
    case 0x2c: { // 8-bit auto-init input
        const u32 frames = u32(dsp_block_size_) + 1;
        start_dma(0, frames, 0x81);
        break;
    }
    case 0x20: // direct 8-bit ADC, no analog input modelled
        dsp_queue(0x80);
        break;
    case 0x40: { // time constant (re-applied when the DMA mode is known)
        dsp_time_constant_ = p(0);
        rate_from_tc_ = true;
        const u32 divisor = 65536u - (u32(dsp_time_constant_) << 8);
        const u32 channels = dma_stereo_ ? 2u : 1u;
        if (divisor > 0) {
            const u32 rate = 256000000u / (divisor * channels);
            sample_rate_ = std::clamp(rate, 5000u, 45000u);
        }
        break;
    }
    case 0x41: // output sample rate
    case 0x42: { // input sample rate
        const u32 rate = (u32(p(0)) << 8) | p(1);
        sample_rate_ = std::clamp(rate, 5000u, 45000u);
        rate_from_tc_ = false;
        break;
    }
    case 0x48:
        dsp_block_size_ = u16(p(0)) | (u16(p(1)) << 8);
        break;
    case 0x80:
        silence_samples_ = (u32(p(0)) | (u32(p(1)) << 8)) + 1;
        silence_irq_ = true;
        break;
    case 0x90: // high speed 8-bit auto-init output
        dsp_high_speed_ = true;
        start_dma(0, u32(dsp_block_size_) + 1, 0x01);
        break;
    case 0x91: // high speed 8-bit single-cycle output
        dsp_high_speed_ = true;
        start_dma(0, u32(dsp_block_size_) + 1, 0x00);
        break;
    case 0x98: // high speed 8-bit auto-init input
        dsp_high_speed_ = true;
        start_dma(0, u32(dsp_block_size_) + 1, 0x81);
        break;
    case 0x99: // high speed 8-bit single-cycle input
        dsp_high_speed_ = true;
        start_dma(0, u32(dsp_block_size_) + 1, 0x80);
        break;
    case 0xd0:
        if (!dma16_) {
            dma_paused_ = true;
            dma_.set_dreq(dma_channel_, false);
        }
        break;
    case 0xd1:
        speaker_on_ = true;
        break;
    case 0xd3:
        speaker_on_ = false;
        break;
    case 0xd4:
        if (!dma16_) {
            dma_paused_ = false;
            if (dma_running_) dma_.set_dreq(dma_channel_, true);
        }
        break;
    case 0xd5:
        if (dma16_) {
            dma_paused_ = true;
            dma_.set_dreq(dma_channel_, false);
        }
        break;
    case 0xd6:
        if (dma16_) {
            dma_paused_ = false;
            if (dma_running_) dma_.set_dreq(dma_channel_, true);
        }
        break;
    case 0xd8:
        dsp_queue(speaker_on_ ? 0xff : 0x00);
        break;
    case 0xd9:
        if (dma16_) dma_exit_auto_ = true;
        break;
    case 0xda:
        if (!dma16_) dma_exit_auto_ = true;
        break;
    case 0xe0: // DSP test
    case 0xe2: // identify (SB16/AWE compatibility helper)
        dsp_queue(0xaa);
        break;
    case 0xe1: // version
        dsp_queue(dsp_version_major_);
        dsp_queue(dsp_version_minor_);
        break;
    case 0x30: // MIDI input, polling
        sb_midi_in_ = true;
        break;
    case 0x31: // MIDI input, interrupt
        sb_midi_in_ = true;
        break;
    case 0x32: // MIDI output (polling/interrupt variants)
    case 0x33:
    case 0x38:
        midi_out_pending_ = true;
        break;
    case 0x34: // UART MIDI, polling
    case 0x36: // UART MIDI, polling with time stamp
        sb_uart_ = true;
        sb_midi_in_ = true;
        break;
    case 0x35: // UART MIDI, interrupt
    case 0x37: // UART MIDI, interrupt with time stamp
        sb_uart_ = true;
        sb_midi_in_ = true;
        break;
    case 0x16:
    case 0x17:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x77: {
        const u32 bytes = (u32(p(0)) | (u32(p(1)) << 8)) + 1;
        const u8 bits = (cmd == 0x16 || cmd == 0x17)
                            ? 2
                            : ((cmd == 0x74 || cmd == 0x75) ? 4 : 3);
        const bool reference = (cmd == 0x17 || cmd == 0x75 || cmd == 0x77);
        dma_adpcm_bits_ = bits;
        dma_adpcm_ref_ = reference;
        dma_adpcm_first_ = true;
        dma_adpcm_half_ = 0;
        dma_adpcm_byte_ = 0;
        dma_adpcm_acc_ = 0;
        dma_adpcm_bits_left_ = 0;
        dma_adpcm_step_ = 16;
        dma_adpcm_sample_ = 0;
        start_dma(0, adpcm_frame_count(bytes, bits, reference), 0x40);
        break;
    }
    case 0x1f:
    case 0x7d:
    case 0x7f: {
        const u32 bytes = u32(dsp_block_size_) + 1;
        const u8 bits = cmd == 0x1f ? 2 : (cmd == 0x7d ? 4 : 3);
        dma_adpcm_bits_ = bits;
        dma_adpcm_ref_ = true;
        dma_adpcm_first_ = true;
        dma_adpcm_half_ = 0;
        dma_adpcm_byte_ = 0;
        dma_adpcm_acc_ = 0;
        dma_adpcm_bits_left_ = 0;
        dma_adpcm_step_ = 16;
        dma_adpcm_sample_ = 0;
        start_dma(0, adpcm_frame_count(bytes, bits, true), 0x41);
        break;
    }
    default:
        if (cmd >= 0xb0 && cmd <= 0xcf) {
            const bool is16 = cmd < 0xc0;
            const bool input = (cmd & 0x08) != 0;   // D3: A/D
            const bool auto_init = (cmd & 0x04) != 0; // D2: auto-init
            const u8 mode = p(0);
            const u32 count = (u32(p(1)) | (u32(p(2)) << 8)) + 1;
            // The transfer count is expressed in single-sample units: bytes
            // for 8-bit, words for 16-bit, in total (not per channel), so a
            // stereo block holds count/2 frames.  DMX (DOOM) programs 8-bit
            // stereo with count 256 and refills 256 bytes per interrupt;
            // counting frames made our interrupt fire every 512 bytes and the
            // mixer permanently under-ran, replaying half the ring as stale
            // init silence (audible as a garbled reverb on every effect).
            const u32 frames = count / ((mode & 0x20) ? 2u : 1u);
            u8 flags = is16 ? 0x02 : 0x00;
            if (auto_init) flags |= 0x01;
            if (mode & 0x20) flags |= 0x04; // stereo
            if (mode & 0x10) flags |= 0x08; // signed
            if (input) flags |= 0x80;
            start_dma(0, frames, flags);
        }
        break;
    }

    dsp_command_ = 0;
    dsp_params_needed_ = 0;
    dsp_params_.clear();
}

void Awe64::start_dma(u32 addr, u32 len, u8 mode) {
    direct_active_ = false;
    silence_samples_ = 0;
    if ((mode & 0x40) == 0) dma_adpcm_bits_ = 0;
    dma16_ = (mode & 0x02) != 0;
    dma_auto_ = (mode & 0x01) != 0;
    dma_record_ = (mode & 0x80) != 0;
    dma_stereo_ = (mode & 0x04) != 0;
    dma_signed_ = (mode & 0x08) != 0;
    dma_channel_ = dma16_ ? cfg_.dma16 : cfg_.dma8;
    dma_word_channel_ = dma16_ && dma_channel_ >= 4;
    if (rate_from_tc_) {
        const u32 divisor = 65536u - (u32(dsp_time_constant_) << 8);
        const u32 channels = dma_stereo_ ? 2u : 1u;
        if (divisor > 0) {
            const u32 rate = 256000000u / (divisor * channels);
            sample_rate_ = std::clamp(rate, 5000u, 45000u);
        }
    }
    dma_block_frames_ = len ? len : 1;
    dma_frames_left_ = dma_block_frames_;
    dma_addr_ = addr;
    dma_len_ = len;
    dma_pos_ = 0;
    dma_phase_ = 0.0;
    dma_prev_l_ = dma_prev_r_ = 0;
    dma_cur_l_ = dma_cur_r_ = 0;
    dma_paused_ = false;
    dma_running_ = true;
    dma_exit_auto_ = false;
    dma_.acknowledge(dma_channel_);
    dma_.set_dreq(dma_channel_, true);
}

void Awe64::stop_dma() {
    if (dma_running_) dma_.set_dreq(dma_channel_, false);
    dma_running_ = false;
    dma_paused_ = false;
    dma_frames_left_ = 0;
}

void Awe64::dma_block_end() {
    dma_.acknowledge(dma_channel_);
    raise_irq(dma16_ ? 0x02 : 0x01);
    if (dma_auto_ && !dma_exit_auto_) {
        dma_frames_left_ = dma_block_frames_;
        dma_pos_ = 0;
        if (dma_adpcm_bits_ != 0) {
            dma_adpcm_first_ = true;
            dma_adpcm_half_ = 0;
            dma_adpcm_byte_ = 0;
            dma_adpcm_acc_ = 0;
            dma_adpcm_bits_left_ = 0;
            dma_adpcm_step_ = 16;
            dma_adpcm_sample_ = 0;
        }
        dma_.set_dreq(dma_channel_, true);
    } else {
        dma_running_ = false;
        dma_paused_ = false;
        dsp_high_speed_ = false;
        dma_.set_dreq(dma_channel_, false);
    }
}

std::optional<u16> Awe64::fetch_dma_word() {
    if (auto w = dma_.read_word16(dma_channel_)) {
        dma_pos_ += 2;
        return w;
    }
    if (dma_addr_ != 0) {
        const u16 v = bus_.read16(dma_addr_);
        dma_addr_ += 2;
        dma_pos_ += 2;
        return v;
    }
    return std::nullopt;
}

std::optional<u8> Awe64::fetch_dma_byte() {
    if (auto b = dma_.read_byte(dma_channel_)) {
        ++dma_pos_;
        return b;
    }
    // Fallback for configurations where the DMA controller has not been
    // programmed (unit tests, or a driver that only set up the DSP block).
    if (dma_addr_ != 0) {
        const u8 v = bus_.read8(dma_addr_);
        ++dma_addr_;
        ++dma_pos_;
        return v;
    }
    return std::nullopt;
}

void Awe64::read_dma_frame(i16& l, i16& r) {
    l = 0;
    r = 0;
    if (silence_samples_ > 0) {
        --silence_samples_;
        l = r = 0;
        if (silence_samples_ == 0 && silence_irq_) {
            silence_irq_ = false;
            raise_irq(0x01);
        }
    } else if (!dma_running_ || dma_paused_) {
        l = direct_l_;
        r = direct_r_;
    } else {
        dma_phase_ += double(sample_rate_) / double(kInternalRate);
        if (dma_phase_ > 64.0) dma_phase_ = 64.0;

        while (dma_phase_ >= 1.0) {
            dma_phase_ -= 1.0;
            // Advance the interpolation window: the previously newest guest frame
            // becomes the reference for the linear ramp (see the tail of this
            // function).
            dma_prev_l_ = dma_cur_l_;
            dma_prev_r_ = dma_cur_r_;

            if (dma_record_) {
                // No analog input is modelled; consume the programmed byte count
                // and feed the PCM midpoint back to the DMA controller.
                const u8 channels = dma_stereo_ ? 2 : 1;
                if (dma16_) {
                    const u16 silence = dma_signed_ ? 0x0000u : 0x8000u;
                    for (u8 i = 0; i < channels; ++i) {
                        if (dma_word_channel_) {
                            dma_.write_word16(dma_channel_, silence);
                        } else {
                            dma_.write_byte(dma_channel_, u8(silence & 0xff));
                            dma_.write_byte(dma_channel_, u8(silence >> 8));
                        }
                    }
                } else {
                    const u8 silence = dma_signed_ ? 0x00 : 0x80;
                    for (u8 i = 0; i < channels; ++i)
                        dma_.write_byte(dma_channel_, silence);
                }
            } else if (dma_adpcm_bits_ != 0) {
                const u8 bits = dma_adpcm_bits_;
                bool have = true;
                if (dma_adpcm_first_ && dma_adpcm_ref_) {
                    const auto byte = fetch_dma_byte();
                    if (!byte) {
                        have = false;
                    } else {
                        dma_adpcm_first_ = false;
                        dma_adpcm_sample_ = (int(*byte) - 128) << 8;
                        dma_adpcm_half_ = 0;
                        dma_adpcm_acc_ = 0;
                        dma_adpcm_bits_left_ = 0;
                    }
                } else {
                    int nibble = 0;
                    if (bits == 4) {
                        if (dma_adpcm_half_ == 0) {
                            const auto byte = fetch_dma_byte();
                            if (!byte) {
                                have = false;
                            } else {
                                dma_adpcm_byte_ = *byte;
                                nibble = dma_adpcm_byte_ & 0x0f;
                                dma_adpcm_half_ = 1;
                            }
                        } else {
                            nibble = (dma_adpcm_byte_ >> 4) & 0x0f;
                            dma_adpcm_half_ = 0;
                        }
                    } else {
                        // 2/3-bit Creative ADPCM packs samples LSB-first into a
                        // continuous bit stream: 4 samples per byte for 2-bit and
                        // 8 samples per 3 bytes for 3-bit data.
                        while (dma_adpcm_bits_left_ < bits) {
                            const auto byte = fetch_dma_byte();
                            if (!byte) {
                                have = false;
                                break;
                            }
                            dma_adpcm_acc_ |= u32(*byte) << dma_adpcm_bits_left_;
                            dma_adpcm_bits_left_ += 8;
                        }
                        if (have) {
                            const u32 mask = (1u << bits) - 1u;
                            nibble = int(dma_adpcm_acc_ & mask);
                            dma_adpcm_acc_ >>= bits;
                            dma_adpcm_bits_left_ -= bits;
                        }
                    }
                    if (have) {
                        const int sign = nibble & (1 << (bits - 1));
                        const int mag = nibble & ((1 << (bits - 1)) - 1);
                        const int delta = mag * int(dma_adpcm_step_);
                        dma_adpcm_sample_ += sign ? -delta : delta;
                        dma_adpcm_sample_ = std::clamp(dma_adpcm_sample_, -32768, 32767);
                        if (mag >= ((1 << (bits - 1)) - 1))
                            dma_adpcm_step_ = u8(std::min(4096, int(dma_adpcm_step_) + int(dma_adpcm_step_) / 4));
                        else
                            dma_adpcm_step_ = u8(std::max(8, int(dma_adpcm_step_) - int(dma_adpcm_step_) / 8));
                    }
                }
                dma_cur_l_ = dma_cur_r_ = have ? clamp_i16(float(dma_adpcm_sample_)) : i16(0);
            } else if (dma16_) {
                i16 left = 0, right = 0;
                auto get16 = [&](i16& out) {
                    std::optional<u16> raw;
                    if (dma_word_channel_) {
                        raw = fetch_dma_word();
                    } else {
                        const auto lo = fetch_dma_byte();
                        const auto hi = fetch_dma_byte();
                        if (lo && hi) raw = u16(u16(*lo) | (u16(*hi) << 8));
                    }
                    if (!raw) {
                        out = 0;
                        return;
                    }
                    if (dma_signed_) out = i16(*raw);
                    else out = i16(int(*raw) - 32768);
                };
                get16(left);
                if (dma_stereo_) get16(right);
                else right = left;
                dma_cur_l_ = left;
                dma_cur_r_ = right;
            } else {
                i16 left = 0, right = 0;
                auto get8 = [&](i16& out) {
                    const auto b = fetch_dma_byte();
                    if (!b) {
                        out = 0;
                        return;
                    }
                    if (dma_signed_) out = i16(int(i8(*b)) << 8);
                    else out = i16((int(*b) - 128) << 8);
                };
                get8(left);
                if (dma_stereo_) get8(right);
                else right = left;
                dma_cur_l_ = left;
                dma_cur_r_ = right;
            }

            // The 8237 terminal count and the DSP block boundary normally
            // coincide; honour the DMA controller if it finishes first.
            if (!dma_record_ && dma_adpcm_bits_ == 0 &&
                dma_.terminal_count(dma_channel_) && dma_frames_left_ > 1) {
                // ADPCM packs several output samples into one DMA byte, so its
                // DSP block ends on the decoded frame count, not on the byte TC.
                dma_frames_left_ = 1;
            }
            if (dma_frames_left_ > 0) {
                --dma_frames_left_;
                if (dma_frames_left_ == 0) {
                    dma_block_end();
                    break;
                }
            }
        }
        // DAC output: linear interpolation between the two latest guest frames
        // at the fractional clock position.  The old zero-order hold repeated
        // each guest frame 44100/sample_rate times, which mirrors every guest
        // band around its own Nyquist (an 11 kHz effect reappears at ~11 kHz)
        // and reads as a harsh metallic ring.  Only the output values change:
        // the number of DMA bytes consumed and the block/IRQ timing stay exact.
        const float frac = float(dma_phase_);
        l = clamp_i16(float(dma_prev_l_) +
                      (float(dma_cur_l_) - float(dma_prev_l_)) * frac);
        r = clamp_i16(float(dma_prev_r_) +
                      (float(dma_cur_r_) - float(dma_prev_r_)) * frac);
        // Optional raw stereo PCM capture of the DAC stream before the output
        // low-pass, for audio debugging/regression comparisons:
        // OLDBOX_DAC_DUMP=/path/to/capture.pcm (44100 Hz, S16LE, interlaced).
        static std::FILE* dac_dump = [] {
            if (const char* p = std::getenv("OLDBOX_DAC_DUMP")) return std::fopen(p, "wb");
            return static_cast<std::FILE*>(nullptr);
        }();
        if (dac_dump) {
            const i16 pair[2] = {l, r};
            std::fwrite(pair, 2, 2, dac_dump);
        }
        // SB16 DSP analog output stage: a gentle ~16 kHz rolloff on the DMA
        // playback stream.  Filtering lives on the frame-production path
        // (this function runs from emulated time), so it cannot smear audio
        // past the frames the sources actually produced.  The direct-DAC and
        // silence-command paths stay exact per-sample.
        dac_lp1_l_ += dac_lp_a_ * (float(l) - dac_lp1_l_);
        dac_lp2_l_ += dac_lp_a_ * (dac_lp1_l_ - dac_lp2_l_);
        dac_lp1_r_ += dac_lp_a_ * (float(r) - dac_lp1_r_);
        dac_lp2_r_ += dac_lp_a_ * (dac_lp1_r_ - dac_lp2_r_);
        l = clamp_i16(dac_lp2_l_);
        r = clamp_i16(dac_lp2_r_);
    }
}

void Awe64::raise_irq(u8 source) {
    irq_source_ |= source;
    mixer_[0x82] = irq_source_;
    update_irq();
}

void Awe64::clear_irq(u8 source) {
    irq_source_ &= u8(~source);
    mixer_[0x82] = irq_source_;
    update_irq();
}

void Awe64::update_irq() {
    const bool pending = irq_source_ != 0;
    if (pending != irq_pending_) {
        irq_pending_ = pending;
        if (irq_) irq_(cfg_.irq, pending);
    }
}

u8 Awe64::mixer_read(u8 reg) const {
    if (reg == 0x82) return irq_source_;
    // 0x04/0x22/0x26/0x28/0x2E and 0x0A are compatibility views of the
    // fine 5-bit controls, not independent registers.
    switch (reg) {
    case 0x04: return u8(((mixer_[0x32] >> 1) << 4) | (mixer_[0x33] >> 1));
    case 0x22: return u8(((mixer_[0x30] >> 1) << 4) | (mixer_[0x31] >> 1));
    case 0x26: return u8(((mixer_[0x34] >> 1) << 4) | (mixer_[0x35] >> 1));
    case 0x28: return u8(((mixer_[0x36] >> 1) << 4) | (mixer_[0x37] >> 1));
    case 0x2E: return u8(((mixer_[0x38] >> 1) << 4) | (mixer_[0x39] >> 1));
    case 0x0A: return u8((u32(mixer_[0x3A]) * 7u + 15u) / 31u);
    default: return mixer_[reg];
    }
}

void Awe64::mixer_write(u8 reg, u8 value) {
    switch (reg) {
    case 0x00:
        reset_mixer();
        break;
    case 0x80:
    case 0x81:
        break; // AWE64 is a PnP board: IRQ/DMA setup is read-only
    case 0x82:
        break; // interrupt status is read-only
    case 0x04:
        mixer_[0x04] = value & 0xff;
        mixer_[0x32] = (value >> 4) & 0x0f;
        mixer_[0x33] = value & 0x0f;
        mixer_[0x32] = u8(mixer_[0x32] << 1);
        mixer_[0x33] = u8(mixer_[0x33] << 1);
        break;
    case 0x22:
        mixer_[0x22] = value & 0xff;
        mixer_[0x30] = u8(((value >> 4) & 0x0f) << 1);
        mixer_[0x31] = u8((value & 0x0f) << 1);
        break;
    case 0x26:
        mixer_[0x26] = value & 0xff;
        mixer_[0x34] = u8(((value >> 4) & 0x0f) << 1);
        mixer_[0x35] = u8((value & 0x0f) << 1);
        break;
    case 0x28:
        mixer_[0x28] = value & 0xff;
        mixer_[0x36] = u8(((value >> 4) & 0x0f) << 1);
        mixer_[0x37] = u8((value & 0x0f) << 1);
        break;
    case 0x2E:
        mixer_[0x2E] = value & 0xff;
        mixer_[0x38] = u8(((value >> 4) & 0x0f) << 1);
        mixer_[0x39] = u8((value & 0x0f) << 1);
        break;
    case 0x0A:
        mixer_[0x0A] = value & 0x07;
        mixer_[0x3A] = u8((u32(value & 0x07) * 31u + 3u) / 7u);
        break;
    case 0x30: case 0x31:
        mixer_[reg] = value & 0x1f;
        mixer_[0x22] = u8(((mixer_[0x30] >> 1) << 4) | (mixer_[0x31] >> 1));
        break;
    case 0x32: case 0x33:
        mixer_[reg] = value & 0x1f;
        mixer_[0x04] = u8(((mixer_[0x32] >> 1) << 4) | (mixer_[0x33] >> 1));
        break;
    case 0x34: case 0x35:
        mixer_[reg] = value & 0x1f;
        mixer_[0x26] = u8(((mixer_[0x34] >> 1) << 4) | (mixer_[0x35] >> 1));
        break;
    case 0x36: case 0x37:
        mixer_[reg] = value & 0x1f;
        mixer_[0x28] = u8(((mixer_[0x36] >> 1) << 4) | (mixer_[0x37] >> 1));
        break;
    case 0x38: case 0x39:
        mixer_[reg] = value & 0x1f;
        mixer_[0x2E] = u8(((mixer_[0x38] >> 1) << 4) | (mixer_[0x39] >> 1));
        break;
    case 0x3A:
        mixer_[0x3A] = value & 0x1f;
        mixer_[0x0A] = u8((u32(mixer_[0x3A]) * 7u + 15u) / 31u);
        break;
    case 0x3B: mixer_[reg] = value & 0x03; break;
    case 0x3C: case 0x3D: case 0x3E: mixer_[reg] = value & 0x7f; break;
    case 0x3F: case 0x40: case 0x41: case 0x42: mixer_[reg] = value & 0x03; break;
    case 0x43: mixer_[reg] = value & 0x01; break;
    case 0x44: case 0x45: case 0x46: case 0x47: mixer_[reg] = value & 0x0f; break;
    default: mixer_[reg] = value; break;
    }
    refresh_mixer_gains();
}

float Awe64::mixer_gain(u8 value, u8 maximum) const {
    const float range = maximum == 31 ? 62.0f : (maximum == 15 ? 60.0f : 18.0f);
    return level_gain(value, maximum, range);
}

void Awe64::refresh_mixer_gains() {
    // The CT1745 paths are static between mixer writes.  Caching them keeps
    // the per-sample mixer to one multiply/add per source instead of six
    // pow() calls, which is what made the audio thread miss its deadline.
    master_l_ = mixer_gain(mixer_[0x30], 31);
    master_r_ = mixer_gain(mixer_[0x31], 31);
    voice_l_ = mixer_gain(mixer_[0x32], 31);
    voice_r_ = mixer_gain(mixer_[0x33], 31);
    music_l_ = mixer_gain(mixer_[0x34], 31);
    music_r_ = mixer_gain(mixer_[0x35], 31);
    out_gain_l_ = std::pow(10.0f, 6.0f * float(mixer_[0x41] & 3) / 20.0f);
    out_gain_r_ = std::pow(10.0f, 6.0f * float(mixer_[0x42] & 3) / 20.0f);
}

void Awe64::midi_feed(u8 byte) {
    if (byte >= 0xf8) return; // real-time messages are ignored
    if (byte & 0x80) {
        if (byte == 0xf0) {
            midi_sysex_ = true;
            midi_status_ = 0;
            midi_running_ = 0;
            midi_count_ = 0;
            return;
        }
        if (byte == 0xf7) {
            midi_sysex_ = false;
            return;
        }
        if (byte < 0xf0) {
            midi_status_ = byte;
            midi_running_ = byte;
            midi_count_ = 0;
        } else {
            midi_status_ = 0;
        }
        return;
    }
    if (midi_sysex_) return;

    const u8 status = midi_status_ ? midi_status_ : midi_running_;
    if (status == 0) return;
    if (midi_count_ < 2) midi_data_[midi_count_++] = byte;
    const u8 type = status & 0xf0;
    const u8 need = (type == 0xc0 || type == 0xd0) ? 1 : 2;
    if (midi_count_ >= need) {
        midi_message(status, midi_data_[0], need > 1 ? midi_data_[1] : 0);
        midi_count_ = 0;
    }
}

void Awe64::midi_message(u8 status, u8 d1, u8 d2) {
    const u32 ch = status & 0x0f;
    switch (status & 0xf0) {
    case 0x80:
        emu_.note_off(ch, d1);
        break;
    case 0x90:
        if (d2 == 0) emu_.note_off(ch, d1);
        else emu_.note_on(ch, d1, d2);
        break;
    case 0xa0:
        break;
    case 0xb0:
        if (d1 == 123 || d1 == 120) emu_.all_notes_off(ch);
        else emu_.control_change(ch, d1, d2);
        break;
    case 0xc0:
        emu_.program_change(ch, d1);
        break;
    case 0xd0:
        break;
    case 0xe0: {
        const int bend = (int(d2) << 7 | int(d1)) - 8192;
        emu_.pitch_bend(ch, bend);
        break;
    }
    default:
        break;
    }
}

void Awe64::advance_dma(u32 frames) {
    while (frames--) {
        i16 l = 0, r = 0;
        read_dma_frame(l, r);
        const u32 idx = u32(dac_written_ & (mix_ring_size - 1));
        dac_ring_[size_t(idx) * 2] = l;
        dac_ring_[size_t(idx) * 2 + 1] = r;
        ++dac_written_;
        // Headless runs never drain this queue; keep the newest samples and
        // let the old ones go instead of growing without bound.  DMA position,
        // block completion and IRQs still advance with emulated time.
        if (dac_written_ - dac_read_ > mix_ring_size)
            dac_read_ = dac_written_ - mix_ring_size;
    }
}

void Awe64::render_fm_block(u32 frames, i16* out) {
    // Synthesize at twice the internal rate, then decimate through the FIR.
    // On a real card the YMF262 is clocked near 49.7 kHz and its output
    // passes the analog low-pass of the SB chain; synthesizing directly at
    // 44.1 kHz folded every harmonic above 22.05 kHz back into the audible
    // band, which read as a harsh fizz over FM music (worst with the high
    // feedback voices DOS drivers use).
    opl3_.render(fm_os_scratch_.data(), frames * 2);
    const std::array<float, 64>& taps = fm_decim_fir();
    for (u32 i = 0; i < frames * 2; ++i) {
        const u32 p = fm_os_pos_;
        fm_os_hist_[size_t(p) * 2] = fm_os_scratch_[size_t(i) * 2];
        fm_os_hist_[size_t(p) * 2 + 1] = fm_os_scratch_[size_t(i) * 2 + 1];
        fm_os_pos_ = p + 1 == fm_fir_taps ? 0 : p + 1;
        ++fm_os_count_;
        // One output frame per two oversampled frames; the FIR window is
        // consumed oldest-first with h[0] on the newest sample.
        if ((fm_os_count_ & 1u) != 0) continue;
        float l = 0.0f, r = 0.0f;
        u32 idx = fm_os_pos_;
        for (u32 t = 0; t < fm_fir_taps; ++t) {
            const float w = taps[fm_fir_taps - 1u - t];
            l += float(fm_os_hist_[size_t(idx) * 2]) * w;
            r += float(fm_os_hist_[size_t(idx) * 2 + 1]) * w;
            idx = idx + 1 == fm_fir_taps ? 0 : idx + 1;
        }
        out[size_t(i / 2) * 2] = clamp_i16(l);
        out[size_t(i / 2) * 2 + 1] = clamp_i16(r);
    }
}

void Awe64::advance_fm(u64 frames) {
    // Discard old queued audio when headless, but synthesize every elapsed
    // frame so envelopes, oscillators and LFOs never stop at the queue limit.
    while (frames) {
        const u32 n = u32(std::min<u64>(frames, mix_block));
        render_fm_block(n, fm_scratch_.data());
        for (u32 i = 0; i < n; ++i) {
            const u32 idx = u32(fm_written_ & (mix_ring_size - 1));
            fm_ring_[size_t(idx) * 2] = fm_scratch_[size_t(i) * 2];
            fm_ring_[size_t(idx) * 2 + 1] = fm_scratch_[size_t(i) * 2 + 1];
            ++fm_written_;
            if (fm_written_ - fm_read_ > mix_ring_size)
                fm_read_ = fm_written_ - mix_ring_size;
        }
        frames -= n;
    }
}

void Awe64::pop_dac(i16& l, i16& r) {
    if (dac_read_ < dac_written_) {
        const u32 idx = u32(dac_read_ & (mix_ring_size - 1));
        l = dac_ring_[size_t(idx) * 2];
        r = dac_ring_[size_t(idx) * 2 + 1];
        ++dac_read_;
        return;
    }
    if (dma_tick_clocked_) {
        // The engine is advanced by tick().  If the host top-up asks for
        // more samples than emulated time has produced, output silence
        // rather than double-advancing DMA and firing block IRQs early.
        l = 0;
        r = 0;
        return;
    }
    // render() called without a preceding tick() (unit tests do this):
    // generate the DAC sample on demand.
    l = 0;
    r = 0;
    read_dma_frame(l, r);
}

void Awe64::mix_internal(u32 frames) {
    // Block synthesis: EMU8000 renders here; tick-clocked FM drains its queue.
    // The CT1745 mixer and the DSP DAC are then applied per sample.
    // Previously render_internal_frame() called both synthesizers one sample
    // at a time and recomputed every mixer gain (and a tanh) per sample,
    // which could not keep up with the audio device.
    // Mixer maximum is unity.  An additional fixed boost clips normal PCM
    // and loud FM/voice combinations before they reach the host volume control.
    while (frames) {
        const u32 n = std::min(frames, mix_block);
        emu_.render(emu_scratch_.data(), n, 44100);
        if (!dma_tick_clocked_) render_fm_block(n, fm_scratch_.data());
        for (u32 i = 0; i < n; ++i) {
            i16 fm_l = fm_scratch_[size_t(i) * 2];
            i16 fm_r = fm_scratch_[size_t(i) * 2 + 1];
            if (dma_tick_clocked_) {
                fm_l = fm_r = 0;
                if (fm_read_ < fm_written_) {
                    const u32 fi = u32(fm_read_ & (mix_ring_size - 1));
                    fm_l = fm_ring_[size_t(fi) * 2];
                    fm_r = fm_ring_[size_t(fi) * 2 + 1];
                    ++fm_read_;
                }
            }
            i16 dac_l = 0, dac_r = 0;
            pop_dac(dac_l, dac_r);
            float l = float(emu_scratch_[size_t(i) * 2]) * music_l_ +
                      float(fm_l) * music_l_ +
                      float(dac_l) * voice_l_;
            float r = float(emu_scratch_[size_t(i) * 2 + 1]) * music_r_ +
                      float(fm_r) * music_r_ +
                      float(dac_r) * voice_r_;
            l *= master_l_ * out_gain_l_;
            r *= master_r_ * out_gain_r_;
            const u32 idx = u32(mix_generated_ & (mix_ring_size - 1));
            mix_ring_[size_t(idx) * 2] = clamp_i16(l);
            mix_ring_[size_t(idx) * 2 + 1] = clamp_i16(r);
            ++mix_generated_;
            ++sample_counter_;
        }
        frames -= n;
    }
}

void Awe64::tick(u64 cpu_cycles) {
    // OPL3 timers, FM synthesis and DSP DMA run from emulated CPU time, even
    // headless.  Register changes therefore cannot erase an unrendered note.
    opl3_.tick(cpu_cycles);
    dma_tick_clocked_ = true;
    const u64 cycles_per_second = u64(cpu_mhz_) * 1'000'000ull;
    if (cycles_per_second == 0) return;
    // Fractional sample clock: tick_acc_ is in (cycles * 44100), so FM and DMA
    // run at exactly 44.1 kHz instead of a truncated integer divisor
    // (which would slowly overrun the audio ring on a long session).
    tick_acc_ += cpu_cycles * 44100ull;
    const u64 samples = tick_acc_ / cycles_per_second;
    tick_acc_ %= cycles_per_second;
    if (samples) {
        advance_fm(samples);
        advance_dma(u32(std::min<u64>(samples, 65536ull)));
    }
}

void Awe64::set_cpu_mhz(u32 mhz) {
    mhz = mhz ? mhz : 1;
    if (mhz == cpu_mhz_) return;
    tick_acc_ = tick_acc_ * u64(mhz) / u64(cpu_mhz_);
    cpu_mhz_ = mhz;
    opl3_.set_cpu_mhz(mhz);
}

void Awe64::render(std::span<i16> out, u32 host_rate, std::span<const i16> cd_in) {
    if (out.size() < 2) return;
    const u32 frames = u32(out.size() / 2);
    const u32 rate = host_rate ? host_rate : output_rate_;
    const double ratio = double(kInternalRate) / double(rate);
    const bool have_cd = cd_in.size() >= size_t(frames) * 2;
    // CT1745 output mixer switches 0x3C: bit 2 = CD.L, bit 3 = CD.R.
    const float cd_gain_l = (mixer_[0x3c] & 0x04 ? 1.0f : 0.0f) *
                            mixer_gain(mixer_[0x36], 31) * master_l_ * out_gain_l_;
    const float cd_gain_r = (mixer_[0x3c] & 0x08 ? 1.0f : 0.0f) *
                            mixer_gain(mixer_[0x37], 31) * master_r_ * out_gain_r_;

    // Generate the internal 44.1 kHz stream in chunks that fit the ring.
    // In tick-clocked mode, never synthesize beyond the FM frames produced by
    // emulated time just to satisfy the resampler's one-sample lookahead.
    u32 done = 0;
    while (done < frames) {
        const u32 chunk = std::min(frames - done, mix_block);
        const double last_pos = mix_pos_ + ratio * double(chunk - 1);
        const u64 last_idx = u64(std::floor(last_pos));
        const u64 target = last_idx + 1 +
            (!dma_tick_clocked_ || mix_generated_ + (fm_written_ - fm_read_) > last_idx + 1);
        if (target > mix_generated_) {
            u64 need = target - mix_generated_;
            need = std::min<u64>(need, mix_ring_size / 2);
            if (need) mix_internal(u32(need));
        }

        for (u32 f = 0; f < chunk; ++f) {
            if (mix_pos_ < 0.0) mix_pos_ = 0.0;
            const u64 idx = u64(std::floor(mix_pos_));
            const float frac = float(mix_pos_ - double(idx));
            if (idx + 1 >= mix_generated_) {
                const u64 sample_target = idx + 1 +
                    (!dma_tick_clocked_ || mix_generated_ + (fm_written_ - fm_read_) > idx + 1);
                if (sample_target > mix_generated_) mix_internal(u32(sample_target - mix_generated_));
            }
            const u32 i0 = u32(idx & (mix_ring_size - 1));
            // Hold only for missing interpolation lookahead.  Do not cache a
            // zero at idx+1: it would displace real FM audio on the next tick.
            const u32 i1 = u32((idx + (idx + 1 < mix_generated_)) & (mix_ring_size - 1));
            float l = float(mix_ring_[size_t(i0) * 2]) * (1.0f - frac) +
                      float(mix_ring_[size_t(i1) * 2]) * frac;
            float r = float(mix_ring_[size_t(i0) * 2 + 1]) * (1.0f - frac) +
                      float(mix_ring_[size_t(i1) * 2 + 1]) * frac;
            if (have_cd) {
                const size_t cf = size_t(done + f);
                l += float(cd_in[cf * 2]) * cd_gain_l;
                r += float(cd_in[cf * 2 + 1]) * cd_gain_r;
            }
            out[size_t(done + f) * 2] = clamp_i16(l);
            out[size_t(done + f) * 2 + 1] = clamp_i16(r);
            mix_pos_ += ratio;
        }
        done += chunk;
    }
}

u8 Awe64::io_read8(u16 port) {
    const u16 sb = cfg_.sb_base;
    const u16 emu_base = u16(sb + 0x400);
    if (port >= emu_base && port < u16(emu_base + 0x803)) {
        // The EMU8000 accepts only word/doubleword transactions.
        return 0xff;
    }
    if (port_in_range(port, sb, 0x10)) {
        switch (port - sb) {
        case 0x0: return opl3_.read_status();  // FM status (IRQ/FT1/FT2)
        case 0x1: return 0xff;                 // FM data is write-only
        case 0x2: return 0x00;                 // secondary index (write-only)
        case 0x3: return 0xff;
        case 0x4: return 0x00;                 // mixer index, write-only
        case 0x5: return mixer_read(mixer_index_);
        case 0x6: return 0x00;                 // reset, write-only
        case 0x8: return opl3_.read_status();  // FM status alias
        case 0x9: return 0xff;
        case 0xa: return dsp_read();
        case 0xc: return (dsp_high_speed_ || reset_state_) ? 0xff : 0x7f;
        case 0xe: {
            const bool had = dsp_out_pos_ < dsp_out_.size();
            clear_irq(0x01);
            return had ? 0xff : 0x7f;
        }
        case 0xf:
            clear_irq(0x02);
            return 0x00;
        default:
            return 0xff;
        }
    }
    if (port_in_range(port, cfg_.mpu_base, 2)) {
        if (port == cfg_.mpu_base) {
            if (mpu_rx_pos_ >= mpu_rx_.size()) return 0xff;
            const u8 v = mpu_rx_[mpu_rx_pos_++];
            if (mpu_rx_pos_ >= mpu_rx_.size()) {
                mpu_rx_.clear();
                mpu_rx_pos_ = 0;
            }
            clear_irq(0x04);
            return v;
        }
        // SB16 documentation defines bit 7 as 0 = data available, 1 = none.
        return mpu_rx_pos_ < mpu_rx_.size() ? 0x00 : 0x80;
    }
    if (port_in_range(port, 0x388, 4)) {
        return (port == 0x388 || port == 0x38a) ? opl3_.read_status() : 0xff;
    }
    return 0xff;
}

void Awe64::io_write8(u16 port, u8 value) {
    const u16 sb = cfg_.sb_base;
    const u16 emu_base = u16(sb + 0x400);
    if (port >= emu_base && port < u16(emu_base + 0x803)) {
        return; // byte transactions are not defined for the EMU8000
    }
    if (port_in_range(port, sb, 0x10)) {
        switch (port - sb) {
        case 0x0: opl3_.write_index(false, value); break;
        case 0x1: opl3_.write_data(false, value); break;
        case 0x2: opl3_.write_index(true, value); break;
        case 0x3: opl3_.write_data(true, value); break;
        case 0x4: mixer_index_ = value; break;
        case 0x5: mixer_write(mixer_index_, value); break;
        case 0x6:
            if (value & 0x01) {
                reset_state_ = 1;
            } else if (reset_state_ != 0) {
                reset_state_ = 0;
                dsp_reset();
            }
            break;
        case 0x8: opl3_.write_index(false, value); break;
        case 0x9: opl3_.write_data(false, value); break;
        case 0xa: break;
        case 0xc: dsp_write(value); break;
        case 0xe: break;
        case 0xf: break;
        default: break;
        }
        return;
    }
    if (port_in_range(port, cfg_.mpu_base, 2)) {
        if (port == cfg_.mpu_base) {
            if (mpu_uart_) midi_feed(value);
            else mpu_tx_.push_back(value);
            return;
        }
        if (value == 0xff) {
            // Reset: leave UART mode and acknowledge with 0FEh.
            mpu_uart_ = false;
            mpu_cmd_ = 0;
            mpu_rx_.clear();
            mpu_rx_pos_ = 0;
            mpu_rx_.push_back(0xfe);
            clear_irq(0x04);
        } else if (value == 0x3f) {
            mpu_uart_ = true;
            mpu_rx_.clear();
            mpu_rx_pos_ = 0;
            mpu_rx_.push_back(0xfe);
            raise_irq(0x04);
        } else if (!mpu_uart_) {
            mpu_cmd_ = value;
        }
        return;
    }
    if (port_in_range(port, 0x388, 4)) {
        if (port == 0x388) opl3_.write_index(false, value);
        else if (port == 0x389) opl3_.write_data(false, value);
        else if (port == 0x38a) opl3_.write_index(true, value);
        else opl3_.write_data(true, value);
    }
}

u16 Awe64::io_read16(u16 port) {
    const u16 emu_base = u16(cfg_.sb_base + 0x400);
    if (port >= emu_base && port < u16(emu_base + 0x803)) {
        const u16 off = u16(port - emu_base);
        if (off == 0x000 || off == 0x002 || off == 0x400 || off == 0x402 ||
            off == 0x800 || off == 0x802)
            return emu_.io_read16(off);
        return 0xffff;
    }
    return u16(io_read8(port)) | (u16(io_read8(u16(port + 1))) << 8);
}

void Awe64::io_write16(u16 port, u16 value) {
    const u16 emu_base = u16(cfg_.sb_base + 0x400);
    if (port >= emu_base && port < u16(emu_base + 0x803)) {
        const u16 off = u16(port - emu_base);
        if (off == 0x000 || off == 0x002 || off == 0x400 || off == 0x402 ||
            off == 0x800 || off == 0x802) {
            emu_.io_write16(off, value);
            return;
        }
        return;
    }
    io_write8(port, u8(value));
    io_write8(u16(port + 1), u8(value >> 8));
}

u32 Awe64::io_read32(u16 port) {
    const u16 emu_base = u16(cfg_.sb_base + 0x400);
    const u16 off = u16(port - emu_base);
    if (port >= emu_base && port < u16(emu_base + 0x803) && (off == 0x000 || off == 0x400))
        return emu_.io_read32(off);
    return u32(io_read16(port)) | (u32(io_read16(u16(port + 2))) << 16);
}

void Awe64::io_write32(u16 port, u32 value) {
    const u16 emu_base = u16(cfg_.sb_base + 0x400);
    const u16 off = u16(port - emu_base);
    if (port >= emu_base && port < u16(emu_base + 0x803) && (off == 0x000 || off == 0x400)) {
        emu_.io_write32(off, value);
        return;
    }
    io_write16(port, u16(value));
    io_write16(u16(port + 2), u16(value >> 16));
}

std::string Awe64::status() const {
    return std::format(
        "AWE64 Gold SB={:03X} MPU={:03X} IRQ={} DMA8={} DMA16={} DSP {}.{:02} "
        "rate={}Hz mixer(master={}/{},voice={}/{},midi={}/{}) voices={} rom={}KiB "
        "dma={}{} irq={}",
        cfg_.sb_base, cfg_.mpu_base, unsigned(cfg_.irq), unsigned(cfg_.dma8),
        unsigned(cfg_.dma16), unsigned(dsp_version_major_),
        unsigned(dsp_version_minor_), sample_rate_,
        unsigned(mixer_[0x30]), unsigned(mixer_[0x31]),
        unsigned(mixer_[0x32]), unsigned(mixer_[0x33]),
        unsigned(mixer_[0x34]), unsigned(mixer_[0x35]), emu_.active_voices(),
        emu_.rom().size() / 1024,
        dma_running_ ? (dma16_ ? "16" : "8") : "idle",
        dma_paused_ ? " paused" : "",
        irq_pending_ ? 1 : 0);
}

} // namespace oldbox
