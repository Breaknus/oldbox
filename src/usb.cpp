#include "usb.hpp"
#include <algorithm>

namespace oldbox {
namespace {
constexpr u8 kPidIn = 0x69;
constexpr u8 kPidOut = 0xe1;
constexpr u8 kPidSetup = 0x2d;

u16 le16_at(const std::vector<u8>& d, std::size_t off) {
    return u16(d[off]) | (u16(d[off + 1]) << 8);
}
} // namespace

Uhci::Uhci(Bus& bus, u32 cpu_mhz) : bus_(bus), cpu_mhz_(cpu_mhz ? cpu_mhz : 1) { reset(); }

void Uhci::set_cpu_mhz(u32 mhz) {
    mhz = mhz ? mhz : 1;
    if (mhz == cpu_mhz_) return;
    ns_rem_ = rescale_clock_remainder(ns_rem_, cpu_mhz_, mhz);
    cpu_mhz_ = mhz;
}

void Uhci::reset() {
    command_ = 0;
    status_ = kStsHalted;
    interrupt_ = 0;
    frame_number_ = 0;
    frame_list_ = 0;
    sof_mod_ = 64;
    running_ = false;
    frame_acc_ns_ = 0;
    irq_level_ = false;
    smi_level_ = false;
    reset_root_hub();
    if (irq_) irq_(false);
}

void Uhci::reset_root_hub() {
    for (int i = 0; i < 2; ++i) {
        Port& p = ports_[std::size_t(i)];
        if (p.present) p.connect_change = true;
        if (p.enabled) p.enable_change = true;
        p.enabled = false;
        p.suspend = false;
        p.reset = false;
        p.resume = false;
        p.overcurrent = false;
        p.overcurrent_change = false;
        p.ep0_in.clear();
        p.ep0_pos = 0;
    }
    update_port_lines();
}

void Uhci::set_legacy_routing(bool pirq_enable, bool smi_enable) {
    pirq_enable_ = pirq_enable;
    smi_enable_ = smi_enable;
    update_irq();
}

void Uhci::attach(int port, UsbDevice* device) {
    if (port < 0 || port > 1) return;
    Port& p = ports_[std::size_t(port)];
    p.present = true;
    p.device = device;
    p.low_speed = device && device->low_speed();
    p.address = 0;
    p.enabled = false;
    p.connect_change = true;
    p.ep0_in.clear();
    p.ep0_pos = 0;
    update_port_lines();
    // If the controller is globally suspended, a connect is a resume event.
    if (command_ & 0x0008) {
        status_ |= kStsRd;
        if (resume_) resume_();
        update_irq();
    }
}

void Uhci::detach(int port) {
    if (port < 0 || port > 1) return;
    Port& p = ports_[std::size_t(port)];
    if (!p.present) return;
    p.present = false;
    p.device = nullptr;
    p.enabled = false;
    p.enable_change = true;
    p.connect_change = true;
    p.ep0_in.clear();
    p.ep0_pos = 0;
    update_port_lines();
}

bool Uhci::port_connected(int port) const {
    return port >= 0 && port <= 1 && ports_[std::size_t(port)].present;
}

void Uhci::update_port_lines() {
    for (auto& p : ports_) {
        if (!p.present) continue;
        // Full-speed devices pull D+ high, low-speed devices pull D- high.
    }
}

void Uhci::update_irq() {
    const bool active = (status_ & interrupt_ & 0x000fu) != 0;
    const bool irq = active && pirq_enable_;
    if (irq != irq_level_) {
        irq_level_ = irq;
        if (irq_) irq_(irq);
    }
    if (smi_enable_ && active && !smi_level_) {
        smi_level_ = true;
        if (smi_) smi_();
    } else if (!active) {
        smi_level_ = false;
    }
}

void Uhci::tick(u64 cpu_cycles) {
    // 1 ms frame = 12000 12-MHz SOF clocks; SOFMOD adjusts the period.
    const u64 period_ns = u64(11936u + sof_mod_) * 1'000'000ull / 12000ull;
    const u64 scaled = cpu_cycles * 1000ull + ns_rem_;
    frame_acc_ns_ += scaled / cpu_mhz_;
    ns_rem_ = scaled % cpu_mhz_;
    if (!running_) {
        frame_acc_ns_ = 0;
        return;
    }
    int frames = 0;
    while (frame_acc_ns_ >= period_ns && frames < 8) {
        frame_acc_ns_ -= period_ns;
        ++frames;
        if ((command_ & 0x0008) == 0) schedule_frame();
        frame_number_ = u16((frame_number_ + 1) & 0x07ffu);
    }
}

void Uhci::schedule_frame() {
    if (frame_list_ == 0) return;
    const u32 entry_addr = frame_list_ + ((frame_number_ & 0x03ffu) * 4u);
    const u32 entry = read32(entry_addr);
    process_entry(entry, 0);
    update_irq();
}

void Uhci::process_entry(u32 entry, int depth) {
    if (depth > 8 || (entry & 0x00000001u)) return;
    const u32 addr = entry & ~0x0fu;
    if (entry & 0x00000002u) {
        process_qh(addr, depth + 1);
    } else {
        bool stop = false;
        process_td(addr, depth + 1, stop);
    }
}

void Uhci::process_qh(u32 address, int depth) {
    if (depth > 8) return;
    u32 qh = address;
    for (int hops = 0; hops < 64; ++hops) {
        const u32 head = read32(qh);
        u32 element = read32(qh + 4);
        for (int n = 0; n < 256; ++n) {
            if (element & 0x00000001u) break;
            if (element & 0x00000002u) {
                process_qh(element & ~0x0fu, depth + 1);
                break;
            }
            const u32 td = element & ~0x0fu;
            bool stop = false;
            process_td(td, depth + 1, stop);
            if (stop) return;
            element = read32(td);
        }
        if (head & 0x00000001u) return;
        qh = head & ~0x0fu;
        if ((head & 0x00000002u) == 0) {
            bool stop = false;
            process_td(qh, depth + 1, stop);
            return;
        }
    }
}

void Uhci::process_td(u32 address, int depth, bool& stop) {
    if (depth > 8) return;
    u32 st = read32(address + 4);
    const u32 token = read32(address + 8);
    const u32 buffer = read32(address + 12);
    if ((st & kTdActive) == 0) return;

    // Maximum Length lives in the TD Token (dword 2), encoded as n-1; the
    // status dword's low eleven bits carry the actual length, also n-1.
    const u32 max_len = (((token >> 21) & 0x07ffu) + 1u) & 0x07ffu;
    const u8 pid = u8(token & 0xffu);
    const u8 dev_addr = u8((token >> 8) & 0x7fu);
    const u8 endpoint = u8((token >> 15) & 0x0fu);

    Port* p = find_device(dev_addr);
    bool ok = true;
    u32 error = 0;
    u32 actual = 0;

    if (!p || !p->present || !p->enabled) {
        ok = false;
        error = kTdCrc; // no response: timeout/CRC
    } else if (pid == kPidSetup) {
        std::array<u8, 8> setup{};
        for (int i = 0; i < 8; ++i) setup[std::size_t(i)] = bus_.read8_raw(buffer + u32(i));
        std::vector<u8> data;
        if (p->device && p->device->control_setup(dev_addr, setup, data)) {
            p->ep0_in = std::move(data);
            p->ep0_pos = 0;
            actual = 8;
            // Standard SET_ADDRESS request (bmRequestType 00h, bRequest 05h).
            if (setup[0] == 0x00 && setup[1] == 0x05) {
                p->address = setup[2] & 0x7f;
                if (p->device) p->device->set_address(p->address);
            }
        } else {
            ok = false;
            error = kTdStalled;
        }
    } else if (pid == kPidIn) {
        std::vector<u8> data;
        if (endpoint == 0 && p->ep0_pos < p->ep0_in.size()) {
            const std::size_t avail = p->ep0_in.size() - p->ep0_pos;
            const std::size_t n = std::min<std::size_t>(std::size_t(max_len), avail);
            data.assign(p->ep0_in.begin() + std::ptrdiff_t(p->ep0_pos),
                        p->ep0_in.begin() + std::ptrdiff_t(p->ep0_pos + n));
            p->ep0_pos += n;
        } else if (p->device) {
            if (!p->device->in(dev_addr, endpoint, int(max_len), data)) {
                ok = false;
                error = kTdStalled;
            }
        } else {
            ok = false;
            error = kTdCrc;
        }
        if (ok) {
            actual = u32(std::min<std::size_t>(data.size(), std::size_t(max_len)));
            for (u32 i = 0; i < actual; ++i) bus_.write8_raw(buffer + i, data[std::size_t(i)]);
            if (actual < max_len) {
                // Short packet: completion interrupt.
                status_ |= kStsUi;
            }
        }
    } else if (pid == kPidOut) {
        std::vector<u8> data(max_len);
        for (u32 i = 0; i < max_len; ++i) data[std::size_t(i)] = bus_.read8_raw(buffer + i);
        if (endpoint == 0) {
            // Control OUT data stage: accepted and discarded.
            actual = max_len;
        } else if (p->device) {
            if (!p->device->out(dev_addr, endpoint, data)) {
                ok = false;
                error = kTdStalled;
            } else {
                actual = max_len;
            }
        } else {
            ok = false;
            error = kTdCrc;
        }
    } else {
        ok = false;
        error = kTdStalled;
    }

    st = (st & ~0x07ffu) | ((actual ? actual - 1u : 0u) & 0x07ffu);
    st &= ~kTdActive;
    if (!ok) st |= error;
    write32(address + 4, st);
    if (st & kTdIoc) status_ |= kStsUi;
    if (!ok) status_ |= kStsUei;
    update_irq();
    if (!ok || (st & (kTdNak | kTdStalled))) stop = true;
}

Uhci::Port* Uhci::find_device(u8 address) {
    // Address 0 is the default address; a device keeps it until SET_ADDRESS.
    for (auto& p : ports_) {
        if (!p.present) continue;
        if (p.address == address) return &p;
        if (address == 0 && p.address == 0) return &p;
    }
    return nullptr;
}

void Uhci::set_port_reset(int port, bool asserted) {
    Port& p = ports_[std::size_t(port)];
    if (asserted) {
        p.reset = true;
        p.enabled = false;
    } else if (p.reset) {
        p.reset = false;
        if (p.present) p.enabled = true;
        p.enable_change = p.present;
        p.address = 0;
        p.ep0_in.clear();
        p.ep0_pos = 0;
    }
}

u16 Uhci::port_status(int port) const {
    const Port& p = ports_[std::size_t(port)];
    u16 v = 0;
    if (p.present) v |= 0x0001;
    if (p.connect_change) v |= 0x0002;
    if (p.enabled) v |= 0x0004;
    if (p.enable_change) v |= 0x0008;
    if (p.present && !p.low_speed) v |= 0x0010; // D+ high: full speed
    if (p.present && p.low_speed) v |= 0x0020;  // D- high: low speed
    if (p.resume) v |= 0x0040;
    v |= 0x0080; // bit 7 always reads 1
    if (p.low_speed) v |= 0x0100;
    if (p.reset) v |= 0x0200;
    if (p.overcurrent) v |= 0x0400;
    if (p.overcurrent_change) v |= 0x0800;
    if (p.suspend) v |= 0x1000;
    return v;
}

void Uhci::write_port_status(int port, u16 value) {
    Port& p = ports_[std::size_t(port)];
    if (value & 0x0002) p.connect_change = false;
    if (value & 0x0008) p.enable_change = false;
    if (value & 0x0800) p.overcurrent_change = false;
    if (value & 0x0004) p.enabled = true;
    else if ((value & 0x0004) == 0 && (value & 0x0200) == 0) {
        // Bit 2 is read/write; only clear when explicitly written as part of
        // a new value (Windows UHCI drivers write the whole register).
        p.enabled = false;
    }
    if (value & 0x0040) p.resume = true;
    if (value & 0x1000) p.suspend = true;
    else p.suspend = false;
    if (value & 0x0200) {
        set_port_reset(port, true);
    } else {
        set_port_reset(port, false);
    }
    update_port_lines();
}

u8 Uhci::io_read8(u16 port) {
    const u8 low = u8(io_read16(u16(port & ~1u)) >> ((port & 1u) * 8));
    return low;
}

u16 Uhci::io_read16(u16 port) {
    switch (port) {
    case 0x00: return u16(command_ & 0x00ffu);
    case 0x02: return status_;
    case 0x04: return u16(interrupt_ & 0x000fu);
    case 0x06: return frame_number_;
    case 0x08: case 0x0a: return u16(frame_list_ >> ((port - 0x08) * 8));
    case 0x0c: return sof_mod_;
    case 0x10: return port_status(0);
    case 0x12: return port_status(1);
    default: return 0;
    }
}

u32 Uhci::io_read32(u16 port) {
    switch (port) {
    case 0x00: return u32(command_) | (u32(status_) << 16);
    case 0x04: return u32(interrupt_) | (u32(frame_number_) << 16);
    case 0x08: return frame_list_;
    case 0x0c: return u32(sof_mod_) | (u32(port_status(0)) << 16);
    case 0x10: return u32(port_status(0)) | (u32(port_status(1)) << 16);
    default: return 0;
    }
}

void Uhci::io_write8(u16 port, u8 value) {
    const u16 word_port = u16(port & ~1u);
    const unsigned shift = (port & 1u) * 8;
    if (port == 0x0c) {
        sof_mod_ = u8(value & 0x7fu);
        return;
    }
    if (word_port == 0x08) {
        const u32 old = frame_list_;
        const unsigned b = (port - 0x08);
        frame_list_ = (old & ~(0xffu << (8 * b))) | (u32(value) << (8 * b));
        frame_list_ &= 0xfffff000u;
        return;
    }
    if (word_port == 0x10 || word_port == 0x12 || word_port == 0x00 ||
        word_port == 0x02 || word_port == 0x04 || word_port == 0x06) {
        u16 old = io_read16(word_port);
        const u16 v = u16((old & ~(0xffu << shift)) | (u16(value) << shift));
        io_write16(word_port, v);
    }
}

void Uhci::io_write16(u16 port, u16 value) {
    switch (port) {
    case 0x00: {
        // HCRESET self-clears.  GRESET resets the root hub.  RS controls the
        // schedule engine (datasheet 6.2.1).
        const bool hcreset = (value & 0x0002u) != 0;
        const bool greset = (value & 0x0004u) != 0;
        command_ = u16(value & 0x00fdu); // bits 15:8 reserved, HCRESET self-clears
        if (hcreset) {
            reset();
            command_ = 0;
            return;
        }
        if (greset) {
            reset_root_hub();
            command_ &= u16(~u16(0x0004));
        }
        running_ = (command_ & 0x0001u) != 0;
        if (running_) status_ &= u16(~kStsHalted);
        else status_ |= kStsHalted;
        update_irq();
        return;
    }
    case 0x02:
        status_ &= u16(~(value & 0x001fu));
        if (!running_) status_ |= kStsHalted;
        update_irq();
        return;
    case 0x04:
        interrupt_ = u16(value & 0x000fu);
        update_irq();
        return;
    case 0x06:
        if (status_ & kStsHalted) frame_number_ = u16(value & 0x07ffu);
        return;
    case 0x0c:
        sof_mod_ = u8(value & 0x007fu);
        return;
    case 0x10:
        write_port_status(0, value);
        return;
    case 0x12:
        write_port_status(1, value);
        return;
    default:
        return;
    }
}

void Uhci::io_write32(u16 port, u32 value) {
    switch (port) {
    case 0x00:
        io_write16(0x00, u16(value));
        io_write16(0x02, u16(value >> 16));
        return;
    case 0x04:
        io_write16(0x04, u16(value));
        io_write16(0x06, u16(value >> 16));
        return;
    case 0x08:
        frame_list_ = value & 0xfffff000u;
        return;
    case 0x0c:
        sof_mod_ = u8(value & 0x7fu);
        write_port_status(0, u16(value >> 16));
        return;
    case 0x10:
        write_port_status(0, u16(value));
        write_port_status(1, u16(value >> 16));
        return;
    default:
        return;
    }
}

} // namespace oldbox
