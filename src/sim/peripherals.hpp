// SPDX-License-Identifier: MIT
// On-chip peripherals of the C167: the asynchronous serial port ASC0, the
// CAPCOM timers T0, T1, T7 and T8, the GPT2 timers T5 and T6, and the A/D
// converter. Each works on the machine's virtual clock and keeps its state
// in snapshots.
#pragma once

#include "sim/machine.hpp"

#include <array>
#include <functional>
#include <deque>
#include <vector>

namespace oc166::sim {

// ASC0 in its asynchronous modes. Bytes from the host are logged with the
// cycle they arrive at, so a replay after a snapshot restore (reverse
// execution) sees them again at the same time. Bytes the CPU sends are
// collected for the host once each, even when a replay sends them again.
class Asc0 final : public Device {
public:
    std::string name() const override { return "ASC0"; }
    std::uint8_t read8(Addr) override { return 0xFF; }
    void write8(Addr, std::uint8_t) override {}
    void attach(Machine& m) override;
    void reset(bool power_on) override;
    void save(StateWriter& w) const override;
    void load(StateReader& r) override;
    void after_load(Machine& m, bool replay) override;
    void event(Machine& m, std::uint32_t tag) override;

    // A byte arrives on RXD0 now (it is received one frame later).
    // 'framing_error' sends a frame without a stop bit, as a break or the
    // low phase of a K-line fast init looks to the UART.
    void receive(Machine& m, std::uint8_t byte, bool framing_error = false);
    // The line was held low for 'low_cycles' and has just gone high again
    // (a break, or the low phase of a K-line fast init). The UART frames
    // what it saw at its current baud rate: 25 ms low is 0E0H at 250 baud,
    // or 00H with a framing error at 10400 baud. Like a real UART it has
    // the byte when it samples the stop bit, one frame after the falling
    // edge.
    void receive_low(Machine& m, std::uint64_t low_cycles);
    // The line goes low now and stays low for 'low_cycles' (a K-line entry
    // pulse that software times by polling the pin). RXD0 (P3.11) reads the
    // line when it is an input: 0 meanwhile, 1 otherwise. The UART frames the
    // low line one frame after the falling edge, as receive_low().
    void hold_low(Machine& m, std::uint64_t low_cycles);
    // The level of RXD0 now: false while the host holds the line low.
    bool rxd_level(const Machine& m) const;
    // Bytes the CPU has sent since the last call.
    std::vector<std::uint8_t> take_output();
    // The same, each with the baud rate it was sent at (rounded), so a
    // bridge can drop bytes the tester could not have received: the 5WY19
    // boot block times its response delay by sending a byte at 250 kbaud.
    std::vector<std::pair<std::uint8_t, std::uint32_t>> take_output_with_baud();
    // Cycles one frame takes at the current settings.
    std::uint64_t frame_cycles(const Machine& m) const;
    // The CPU hears what it sends, as on a K-line (half duplex).
    bool echo = false;

private:
    struct Input {
        std::uint64_t cycle;
        std::uint8_t byte;
        bool framing_error;
        std::uint64_t low_cycles;  // a low pulse instead of a byte
        bool hold = false;         // the pulse starts at 'cycle' (hold_low)
    };
    std::uint64_t bit_cycles(const Machine& m) const;
    void deliver(Machine& m, std::uint16_t in);
    void start_tx(Machine& m);
    void start_rx(Machine& m);
    void schedule_input(Machine& m, std::size_t index);
    std::uint64_t drop_future(Machine& m);
    void frame_low(Machine& m, std::uint64_t low_cycles, std::uint64_t frame_left);

    // Snapshot state.
    bool tx_busy_ = false;
    bool tbuf_full_ = false;
    std::uint8_t tbuf_ = 0;
    std::uint8_t shift_ = 0;
    bool rx_busy_ = false;
    std::deque<std::uint16_t> rx_fifo_;  // byte | 0x100 for a framing error
    std::deque<std::uint16_t> low_pending_;  // low pulses waiting for their stop bit
    std::uint64_t inputs_seen_ = 0;      // log entries scheduled before the snapshot
    std::uint64_t rxd_low_until_ = 0;    // RXD0 reads low before this cycle

    // Outside snapshots: what the host sent and what it was given.
    std::vector<Input> log_;
    std::vector<std::pair<std::uint8_t, std::uint32_t>> out_;
    std::size_t out_taken_ = 0;
    std::uint64_t last_out_cycle_ = 0;
    bool any_out_ = false;
    Machine* m_ = nullptr;
};

// The capture/compare unit (CAPCOM1 and CAPCOM2 of the C167): timers T0
// and T1 (T01CON) and T7 and T8 (T78CON) in timer mode, counting
// fCPU / 2^(TxI + 3) and reloading from TxREL on overflow, which sets TxIR
// (counter mode, TxM, holds the timer); and the 32 channels CC0..CC31 with
// their modes in CCM0..CCM7. CC0..CC15 count with T0 or T1, CC16..CC31
// with T7 or T8.
//
// Compare modes 0 and 1 interrupt when the timer reaches CCx (mode 1 also
// toggles the channel's output); modes 2 and 3 likewise, once per timer
// period (mode 3 sets the output on the match and clears it when the timer
// overflows). Matches are exact events on the clock. Capture modes latch
// the timer into CCx on an input edge given by input_edge().
// Double-register compare mode is not modelled.
class Capcom final : public Device {
public:
    std::string name() const override { return "CAPCOM"; }
    std::uint8_t read8(Addr) override { return 0xFF; }
    void write8(Addr, std::uint8_t) override {}
    void attach(Machine& m) override;
    void reset(bool power_on) override;
    void save(StateWriter& w) const override;
    void load(StateReader& r) override;
    void event(Machine& m, std::uint32_t tag) override;

    // Timer 0..3 = T0, T1, T7, T8.
    std::uint16_t value(const Machine& m, int timer) const;
    // An edge on the input of channel 'ch' (a crank or cam sensor, say).
    void input_edge(Machine& m, int ch, bool rising);
    // The level of channel 'ch's compare output (modes 1 and 3).
    bool output(int ch) const { return (outputs_ >> ch) & 1; }
    // Compare events so far on channel 'ch'.
    std::uint64_t matches(int ch) const { return matches_[static_cast<std::size_t>(ch)]; }

private:
    struct Timer {
        std::uint16_t base = 0;   // value at base_cycle
        std::uint64_t base_cycle = 0;
        bool running = false;
        int shift = 3;            // log2 of the prescaler
    };
    void rebase(Machine& m, int timer);
    void configure(Machine& m, int timer);
    void schedule_overflow(Machine& m, int timer);
    void schedule_compare(Machine& m, int ch);
    void schedule_timer_channels(Machine& m, int timer);
    int mode(const Machine& m, int ch) const;   // CCMODx, 0..7
    int timer_of(const Machine& m, int ch) const;  // 0..3
    std::array<Timer, 4> t_{};  // T0, T1, T7, T8
    std::uint32_t outputs_ = 0;
    std::uint32_t matched_this_period_ = 0;  // modes 2 and 3
    std::array<std::uint64_t, 32> matches_{};
};

// Timer block GPT2: the core timer T6 and the auxiliary timer T5 in timer
// mode (TxM = 000), counting fCPU / 2^(TxI + 2) up or down (TxUD; the
// external direction input TxUDE is not modelled). An overflow or underflow
// sets TxIR; T6 then reloads from CAPREL if T6SR is set and toggles T6OTL.
// Underflow means 0000H -> FFFFH counting down, overflow FFFFH -> 0000H
// counting up. Other modes (counter, gated, T5 clocked by T6) hold the
// timer, and the CAPIN capture into CAPREL (T5SC) is not modelled.
// Firmware uses this as an operating system clock: the Bosch EDC15 and
// ME7 boot ROMs run their scheduler from T6 reloaded from CAPREL and their
// task deadlines from T5.
class Gpt2 final : public Device {
public:
    std::string name() const override { return "GPT2"; }
    std::uint8_t read8(Addr) override { return 0xFF; }
    void write8(Addr, std::uint8_t) override {}
    void attach(Machine& m) override;
    void reset(bool power_on) override;
    void save(StateWriter& w) const override;
    void load(StateReader& r) override;
    void event(Machine& m, std::uint32_t tag) override;

    // Timer 0 = T5, 1 = T6.
    std::uint16_t value(const Machine& m, int timer) const;

private:
    struct Timer {
        std::uint16_t base = 0;   // value at base_cycle
        std::uint64_t base_cycle = 0;
        bool running = false;
        bool down = false;
        int shift = 2;            // log2 of the prescaler
    };
    void rebase(Machine& m, int timer);
    void configure(Machine& m, int timer);
    void schedule_wrap(Machine& m, int timer);
    std::array<Timer, 2> t_{};  // T5, T6
};

// The 10-bit A/D converter: single or continuous conversion of one
// channel, or a scan from ADCH down to channel 0. A conversion takes
// 'conversion_cycles'; the result goes to ADDAT with the channel in bits
// 15..12 and sets ADCIR. Channel inputs come from set_input().
class Adc final : public Device {
public:
    std::string name() const override { return "ADC"; }
    std::uint8_t read8(Addr) override { return 0xFF; }
    void write8(Addr, std::uint8_t) override {}
    void attach(Machine& m) override;
    void reset(bool power_on) override;
    void save(StateWriter& w) const override;
    void load(StateReader& r) override;
    void event(Machine& m, std::uint32_t tag) override;

    // The 10-bit value channel 'ch' (0..15) converts to.
    void set_input(int ch, std::uint16_t value) { inputs_.at(static_cast<std::size_t>(ch)) = value & 0x3FF; }
    std::uint16_t input(int ch) const { return inputs_.at(static_cast<std::size_t>(ch)); }
    std::uint64_t conversion_cycles = 250;  // about 10 us at 25 MHz

private:
    std::array<std::uint16_t, 16> inputs_{};
    bool inputs_initialised_ = false;
    int channel_ = 0;
    bool busy_ = false;
};

// The synchronous serial channel SSC as SPI master: writing SSCTB moves the
// word to the shift register (SSCTIR), and after (width) bit times at
// fCPU / (2 * (SSCBR + 1)) the reply from the device on the other end goes
// to SSCRB (SSCRIR). 'reply' gives that word, from what was sent and the
// port P6 value (the 5WY19 selects its driver chips with P6.7); without it
// the reply is 0000H, the "no fault" of the design's stub. Slave mode and
// the error flags are not modelled.
class Ssc final : public Device {
public:
    std::string name() const override { return "SSC"; }
    std::uint8_t read8(Addr) override { return 0xFF; }
    void write8(Addr, std::uint8_t) override {}
    void attach(Machine& m) override;
    void reset(bool power_on) override;
    void save(StateWriter& w) const override;
    void load(StateReader& r) override;
    void event(Machine& m, std::uint32_t tag) override;

    std::function<std::uint16_t(std::uint16_t sent, std::uint16_t p6)> reply;
    std::uint64_t transfers() const { return transfers_; }

private:
    void start(Machine& m);
    bool busy_ = false;
    bool tb_full_ = false;
    std::uint16_t tb_ = 0;
    std::uint16_t shift_ = 0;
    std::uint64_t transfers_ = 0;
};

// The peripherals above, added to a board with the C167's addresses.
void add_c167_peripherals(Board& b);

}  // namespace oc166::sim
