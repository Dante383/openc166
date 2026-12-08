// SPDX-License-Identifier: MIT
// The on-chip CAN controllers of the C167CR and C167CS: full-CAN modules in
// the style of the Intel 82527, on the X-bus. Each has 15 message objects,
// global and last-message acceptance masks, and one interrupt node (XP0 for
// CAN1, XP1 for CAN2 on the C167CS).
//
// What is modelled:
// - Transmission of data frames from objects with DIR = 1 and of remote
//   frames from objects with DIR = 0, one at a time, lowest object number
//   first, each taking its frame time at the rate BTR gives. Something on
//   the bus always acknowledges: there are no ACK or bus errors, and EWRN
//   and BOFF stay clear.
// - Reception through the acceptance filter: objects 1..14 under the global
//   masks (GMS, UGML/LGML), object 15 under those and the last-message
//   mask. The received identifier, DLC and data go to the object; NEWDAT,
//   MSGLST and INTPND as the 82527 sets them. A remote frame sets TXRQ (and
//   RMTPND) of a matching transmit object, which then answers.
// - INTID and the interrupt request: status change (TXOK, RXOK with SIE),
//   then object 15, then objects 1..14.
//
// Not modelled: bit stuffing in the frame time, error counters and error
// frames, the double buffer of object 15, the port selection (PCIR.IPC) and
// test modes.
#pragma once

#include "sim/machine.hpp"

#include <array>
#include <vector>

namespace oc166::sim {

struct CanFrame {
    std::uint32_t id = 0;  // 11 or 29 bits
    bool extended = false;
    bool remote = false;
    std::uint8_t dlc = 0;  // 0..15; at most 8 data bytes follow
    std::array<std::uint8_t, 8> data{};
    bool operator==(const CanFrame& o) const {
        return id == o.id && extended == o.extended && remote == o.remote && dlc == o.dlc && data == o.data;
    }
};

class Can final : public Device {
public:
    // 'base' is the module's first address (0EF00H for CAN1), 'ic' the
    // address of its interrupt control register (XP0IC, 0F186H).
    Can(std::string name, Addr base, Addr ic) : name_(std::move(name)), base_(base), ic_(ic) {}
    std::string name() const override { return name_; }
    std::uint8_t read8(Addr a) override;
    void write8(Addr a, std::uint8_t v) override;
    std::uint8_t peek8(Addr a) override;
    void poke8(Addr a, std::uint8_t v) override { mem_[a & 0xFF] = v; }
    void attach(Machine& m) override { m_ = &m; }
    void reset(bool power_on) override;
    void save(StateWriter& w) const override;
    void load(StateReader& r) override;
    void after_load(Machine& m, bool replay) override;
    void event(Machine& m, std::uint32_t tag) override;

    // A frame from another node has just ended on the bus. Like ASC0 input
    // it is logged with its cycle, so reverse execution replays it.
    void receive(Machine& m, const CanFrame& f);
    // Frames the CPU has sent since the last call.
    std::vector<CanFrame> take_output();
    // One bit time and one frame time (without stuffing) in CPU cycles.
    std::uint64_t bit_cycles(const Machine& m) const;
    std::uint64_t frame_cycles(const Machine& m, const CanFrame& f) const;
    // The bit rate BTR gives now, in bit/s.
    std::uint32_t bitrate(const Machine& m) const;
    Addr base() const { return base_; }
    // Frames from the host no message object took.
    std::uint64_t unmatched() const { return unmatched_; }

private:
    struct Input {
        std::uint64_t cycle;
        CanFrame frame;
    };
    // MCR fields, by their bit position in the word.
    enum Field : int { kIntpnd = 0, kRxie = 2, kTxie = 4, kMsgval = 6, kNewdat = 8, kMsglst = 10, kTxrq = 12, kRmtpnd = 14 };
    bool flag(int obj, Field f) const;
    void set_flag(int obj, Field f, bool on);
    Addr obj(int n) const { return static_cast<Addr>(n) * 16; }  // offset of message object n (1..15)
    std::uint32_t object_id(int n) const;                          // as a 29-bit identifier
    bool object_ext(int n) const { return (mem_[obj(n) + 6] & 0x04) != 0; }
    bool object_tx(int n) const { return (mem_[obj(n) + 6] & 0x08) != 0; }
    std::uint32_t mask(int n, bool ext) const;  // acceptance mask in 29-bit form
    int intid() const;
    void update_irq(Machine& m);
    void try_start_tx(Machine& m);
    void deliver(Machine& m, const CanFrame& f);
    void schedule_input(Machine& m, std::size_t index);

    std::string name_;
    Addr base_;
    Addr ic_;

    // Snapshot state.
    std::array<std::uint8_t, 256> mem_{};
    bool status_irq_ = false;   // INTID 1 until the CPU reads the status byte
    bool tx_busy_ = false;
    int tx_obj_ = 0;
    CanFrame tx_frame_;
    int last_intid_ = 0;
    bool last_line_ = false;
    std::uint64_t unmatched_ = 0;
    std::uint64_t inputs_seen_ = 0;

    // Outside snapshots: what the host sent and what it was given.
    std::vector<Input> log_;
    std::vector<CanFrame> out_;
    std::size_t out_taken_ = 0;
    std::uint64_t last_out_cycle_ = 0;
    bool any_out_ = false;
    Machine* m_ = nullptr;
};

// The CAN module 'n' (1 or 2) of a machine, or nullptr.
Can* find_can(const Machine& m, int n);

}  // namespace oc166::sim
