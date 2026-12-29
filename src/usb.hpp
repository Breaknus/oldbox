#pragma once
#include "bus.hpp"
#include <array>
#include <functional>
#include <vector>

namespace oldbox {

// Minimal USB device interface used by the PIIX4 UHCI host controller.  A
// device is attached to one of the two root-hub ports.  Endpoint zero carries
// control transfers (setup/data/status); endpoints 1..15 are used by the
// device class (interrupt/bulk).
class UsbDevice {
public:
    virtual ~UsbDevice() = default;
    // SETUP stage.  May fill `data` with the response for the following IN
    // stage (e.g. GET_DESCRIPTOR).  Return false to stall the endpoint.
    virtual bool control_setup(u8 address, const std::array<u8, 8>& setup,
                               std::vector<u8>& data) = 0;
    // IN token.  `max_len` is the transfer descriptor's maximum packet size.
    virtual bool in(u8 address, u8 endpoint, int max_len, std::vector<u8>& data) = 0;
    // OUT token.
    virtual bool out(u8 address, u8 endpoint, const std::vector<u8>& data) = 0;
    // Optional SET_ADDRESS notification.
    virtual void set_address(u8) {}
    [[nodiscard]] virtual bool low_speed() const { return false; }
};

// Intel PIIX4 UHCI host controller (datasheet 6.2/10.0).  The register file
// is exposed through the function-2 I/O BAR; the frame list, queue heads and
// transfer descriptors live in guest memory.
class Uhci : public IoDevice {
    friend class StateCodec;
public:
    using IrqFn = std::function<void(bool level)>;
    using SmiFn = std::function<void()>;
    using ResumeFn = std::function<void()>;

    explicit Uhci(Bus& bus, u32 cpu_mhz = 48);
    void reset();
    void tick(u64 cpu_cycles);
    void set_cpu_mhz(u32 mhz);

    void set_irq_callback(IrqFn fn) { irq_ = std::move(fn); update_irq(); }
    void set_smi_callback(SmiFn fn) { smi_ = std::move(fn); }
    void set_resume_callback(ResumeFn fn) { resume_ = std::move(fn); }
    // LEGSUP[USBPIRQDEN] and LEGSUP[USBSMIEN].
    void set_legacy_routing(bool pirq_enable, bool smi_enable);
    [[nodiscard]] bool usb_irq_status() const {
        return (status_ & interrupt_ & 0x000fu) != 0;
    }
    [[nodiscard]] bool irq_asserted() const { return irq_level_; }

    // Root hub (datasheet 6.2.7).  Port 0/1.
    void attach(int port, UsbDevice* device);
    void detach(int port);
    [[nodiscard]] bool port_connected(int port) const;

    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;
    u16 io_read16(u16 port) override;
    void io_write16(u16 port, u16 value) override;
    u32 io_read32(u16 port) override;
    void io_write32(u16 port, u32 value) override;

private:
    struct Port {
        bool present = false;
        bool low_speed = false;
        bool enabled = false;
        bool suspend = false;
        bool reset = false;
        bool resume = false;
        bool connect_change = false;
        bool enable_change = false;
        bool overcurrent = false;
        bool overcurrent_change = false;
        UsbDevice* device = nullptr;
        u8 address = 0;
        std::vector<u8> ep0_in;
        std::size_t ep0_pos = 0;
    };

    // Transfer descriptor status bits (UHCI 1.1).
    static constexpr u32 kTdActive = 1u << 23;
    static constexpr u32 kTdStalled = 1u << 22;
    static constexpr u32 kTdDataBufErr = 1u << 21;
    static constexpr u32 kTdBabble = 1u << 20;
    static constexpr u32 kTdNak = 1u << 19;
    static constexpr u32 kTdCrc = 1u << 18;
    static constexpr u32 kTdBitStuff = 1u << 17;
    static constexpr u32 kTdIoc = 1u << 16;

    static constexpr u16 kStsUi = 1u << 0;
    static constexpr u16 kStsUei = 1u << 1;
    static constexpr u16 kStsRd = 1u << 2;
    static constexpr u16 kStsHse = 1u << 3;
    static constexpr u16 kStsHcpe = 1u << 4;
    static constexpr u16 kStsHalted = 1u << 5;

    Bus& bus_;
    u32 cpu_mhz_ = 48;
    u64 ns_rem_ = 0;
    u16 command_ = 0;
    u16 status_ = kStsHalted;
    u16 interrupt_ = 0;
    u16 frame_number_ = 0;
    u32 frame_list_ = 0;
    u8 sof_mod_ = 64;
    std::array<Port, 2> ports_;
    bool pirq_enable_ = true;
    bool smi_enable_ = false;
    bool irq_level_ = false;
    bool smi_level_ = false;
    u64 frame_acc_ns_ = 0;
    bool running_ = false;

    IrqFn irq_;
    SmiFn smi_;
    ResumeFn resume_;

    void update_irq();
    void schedule_frame();
    void process_entry(u32 entry, int depth);
    void process_qh(u32 address, int depth);
    void process_td(u32 address, int depth, bool& stop);
    u32 read32(u32 addr) { return bus_.read32_raw(addr); }
    void write32(u32 addr, u32 value) { bus_.write32_raw(addr, value); }
    [[nodiscard]] Port* find_device(u8 address);
    [[nodiscard]] std::vector<u8> token_data(u8 pid, Port& p, u8 addr, u8 endpoint,
                                             int max_len, bool& ok, u32& error);
    void signal_sof();
    void reset_root_hub();
    void set_port_reset(int port, bool asserted);
    [[nodiscard]] u16 port_status(int port) const;
    void write_port_status(int port, u16 value);
    void update_port_lines();
};

} // namespace oldbox
