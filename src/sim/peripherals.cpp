// SPDX-License-Identifier: MIT
#include "sim/peripherals.hpp"

#include <algorithm>
#include <cctype>

namespace oc166::sim {

namespace {

// ASC0 registers.
constexpr Addr S0TBUF = 0xFEB0, S0RBUF = 0xFEB2, S0BG = 0xFEB4, S0CON = 0xFFB0, S0TIC = 0xFF6C, S0RIC = 0xFF6E,
               S0EIC = 0xFF70, S0TBIC = 0xF19C;
// S0CON bits.
constexpr std::uint16_t kStp = 1u << 3, kRen = 1u << 4, kFen = 1u << 6, kOen = 1u << 7, kFe = 1u << 9,
                        kOe = 1u << 10, kBrs = 1u << 13, kLb = 1u << 14, kRun = 1u << 15;

enum : std::uint32_t { kTxDone = 1, kRxDone = 2, kInput = 3, kLowDone = 4 };

// Received frames inside ASC0: 9 data bits, and this flag for a frame whose
// stop bit was low.
constexpr std::uint16_t kFrameError = 0x200;

// Modes 4 (9 data bits) and 5 (8 data bits + wake-up bit) carry a 9th bit.
bool nine_bits(std::uint16_t con) { return (con & 7) == 4 || (con & 7) == 5; }

void set_ir(Machine& m, Addr ic) { m.request_interrupt(ic); }

// CAPCOM timer registers, in T0, T1, T7, T8 order.
constexpr Addr kTimer[4] = {0xFE50, 0xFE52, 0xF050, 0xF052};
constexpr Addr kReload[4] = {0xFE54, 0xFE56, 0xF054, 0xF056};
constexpr Addr kTimerIc[4] = {0xFF9C, 0xFF9E, 0xF17A, 0xF17C};
constexpr Addr T01CON = 0xFF50, T78CON = 0xFF20;

// ADC registers.
constexpr Addr ADCON = 0xFFA0, ADDAT = 0xFEA0, ADCIC = 0xFF98;
constexpr std::uint16_t kAdst = 1u << 7, kAdbsy = 1u << 8;

}  // namespace

// ---- ASC0 ------------------------------------------------------------------

std::uint64_t Asc0::bit_cycles(const Machine& m) const {
    const std::uint16_t con = m.sfr_get(S0CON);
    return 16u * (2u + ((con & kBrs) ? 1u : 0u)) * (static_cast<std::uint64_t>(m.sfr_get(S0BG) & 0x1FFF) + 1u);
}

std::uint64_t Asc0::frame_cycles(const Machine& m) const {
    const std::uint16_t con = m.sfr_get(S0CON);
    const std::uint64_t bit = bit_cycles(m);
    const int mode = con & 7;
    const int data = (mode == 1 || mode == 3) ? 8 : 9;  // 7 bits + parity counts as 8
    return bit * static_cast<std::uint64_t>(1 + data + ((con & kStp) ? 2 : 1));
}

void Asc0::attach(Machine& m) {
    m_ = &m;
    SfrHook plain;
    m.set_hook(S0BG, plain);
    SfrHook con;
    con.write = [this](Machine& mm, Addr, std::uint16_t, std::uint16_t v) {
        if ((v & kRun) && !tx_busy_ && tbuf_full_) start_tx(mm);
    };
    m.set_hook(S0CON, con);
    SfrHook tbuf;
    tbuf.write = [this](Machine& mm, Addr, std::uint16_t, std::uint16_t v) {
        tbuf_ = static_cast<std::uint16_t>(v & 0x1FF);
        tbuf_full_ = true;
        if (!tx_busy_) start_tx(mm);
    };
    m.set_hook(S0TBUF, tbuf);
    SfrHook rbuf;
    rbuf.readonly_mask = 0xFFFF;
    m.set_hook(S0RBUF, rbuf);
}

void Asc0::reset(bool power_on) {
    tx_busy_ = tbuf_full_ = rx_busy_ = false;
    rx_fifo_.clear();
    rxd_low_until_ = 0;
    low_pending_.clear();
    if (power_on) {
        // A new timeline: nothing logged from before applies.
        log_.clear();
        any_out_ = false;
        last_out_cycle_ = 0;
    } else if (m_) {
        // The machine's events were cleared: bytes logged as arriving after
        // this reset still arrive.
        for (std::size_t i = 0; i < log_.size(); ++i)
            if (log_[i].cycle >= m_->cycles()) schedule_input(*m_, i);
    }
    inputs_seen_ = log_.size();
}

void Asc0::start_tx(Machine& m) {
    if (!(m.sfr_get(S0CON) & kRun) || !tbuf_full_) return;
    shift_ = tbuf_;
    tbuf_full_ = false;
    tx_busy_ = true;
    // The buffer is free again as soon as its byte moves to the shift
    // register.
    set_ir(m, S0TBIC);
    m.schedule(*this, frame_cycles(m), kTxDone);
}

void Asc0::start_rx(Machine& m) {
    if (rx_busy_ || rx_fifo_.empty()) return;
    rx_busy_ = true;
    m.schedule(*this, frame_cycles(m), kRxDone);
}

void Asc0::schedule_input(Machine& m, std::size_t index) {
    const std::uint64_t now = m.cycles();
    const std::uint64_t at = log_[index].cycle;
    m.schedule(*this, at > now ? at - now : 0, kInput | static_cast<std::uint32_t>(index << 4));
}

std::uint64_t Asc0::drop_future(Machine& m) {
    // Input recorded for times after now belongs to a timeline the user has
    // left by going back (or by loading an older snapshot): drop it, with
    // the arrivals already scheduled for it.
    const std::uint64_t now = m.cycles();
    bool dropped = false;
    while (!log_.empty() && log_.back().cycle > now) {
        m.cancel(*this, kInput | static_cast<std::uint32_t>((log_.size() - 1) << 4));
        log_.pop_back();
        dropped = true;
    }
    if (inputs_seen_ > log_.size()) inputs_seen_ = log_.size();
    // From here the output differs from what was reported before.
    if (dropped || last_out_cycle_ > now) last_out_cycle_ = now;
    return now;
}

void Asc0::receive(Machine& m, std::uint8_t byte, bool framing_error, bool bit8) {
    const std::uint64_t now = drop_future(m);
    Input in{now, byte, framing_error, 0};
    in.bit8 = bit8;
    log_.push_back(in);
    schedule_input(m, log_.size() - 1);
    inputs_seen_ = log_.size();
}

void Asc0::receive_low(Machine& m, std::uint64_t low_cycles) {
    const std::uint64_t now = drop_future(m);
    log_.push_back({now, 0, false, std::max<std::uint64_t>(low_cycles, 1)});
    schedule_input(m, log_.size() - 1);
    inputs_seen_ = log_.size();
}

void Asc0::hold_low(Machine& m, std::uint64_t low_cycles) {
    const std::uint64_t now = drop_future(m);
    Input in{now, 0, false, std::max<std::uint64_t>(low_cycles, 1)};
    in.hold = true;
    log_.push_back(in);
    schedule_input(m, log_.size() - 1);
    inputs_seen_ = log_.size();
}

bool Asc0::rxd_level(const Machine& m) const { return m.cycles() >= rxd_low_until_; }

void Asc0::frame_low(Machine& m, std::uint64_t low_cycles, std::uint64_t since_edge) {
    // The start bit and the data bits that fell in the low phase read as 0,
    // the rest as 1 (LSB first). If the line was still low at the stop bit,
    // it is a framing error.
    const std::uint16_t con = m.sfr_get(S0CON);
    const std::uint64_t bit = bit_cycles(m);
    const std::uint64_t bits = (low_cycles + bit / 2) / bit;
    const int mode = con & 7;
    const std::uint64_t data = (mode == 1 || mode == 3) ? 8 : 9;
    const std::uint16_t all = static_cast<std::uint16_t>((1u << data) - 1);
    std::uint16_t v = 0;
    if (bits <= 1) v = all;
    else if (bits - 1 < data) v = static_cast<std::uint16_t>((all << (bits - 1)) & all);
    if (bits >= data + 2) v |= kFrameError;  // the stop bit was low too
    // The UART completes the frame when it samples the stop bit, in the
    // middle of it: 1 + data + 1/2 bit times after the falling edge, which
    // may still be ahead ('since_edge' cycles have passed). (Not a whole
    // frame: a fast init's 25 ms low read at 200 baud is done 47.5 ms after
    // the edge, 2.5 ms before the tester's StartCommunication, and the
    // firmware uses that time to switch to 10400 baud.)
    const std::uint64_t stop_sample = bit * (1 + data) + bit / 2;
    low_pending_.push_back(v);
    m.schedule(*this, stop_sample > since_edge ? stop_sample - since_edge : 0, kLowDone);
}

std::vector<std::uint8_t> Asc0::take_output() {
    std::vector<std::uint8_t> v;
    for (const auto& [b, baud] : take_output_with_baud()) v.push_back(b);
    return v;
}

std::vector<std::pair<std::uint8_t, std::uint32_t>> Asc0::take_output_with_baud() {
    std::vector<std::pair<std::uint8_t, std::uint32_t>> v;
    for (const auto& [b, baud] : take_output9_with_baud()) v.push_back({static_cast<std::uint8_t>(b), baud});
    return v;
}

std::vector<std::pair<std::uint16_t, std::uint32_t>> Asc0::take_output9_with_baud() {
    std::vector<std::pair<std::uint16_t, std::uint32_t>> v(out_.begin() + static_cast<std::ptrdiff_t>(out_taken_),
                                                           out_.end());
    out_taken_ = out_.size();
    return v;
}

void Asc0::event(Machine& m, std::uint32_t tag) {
    const std::uint16_t con = m.sfr_get(S0CON);
    switch (tag & 0xF) {
    case kTxDone: {
        tx_busy_ = false;
        const std::uint64_t now = m.cycles();
        if (!any_out_ || now > last_out_cycle_) {
            const std::uint64_t bit = bit_cycles(m);
            out_.push_back({static_cast<std::uint16_t>(shift_ & (nine_bits(con) ? 0x1FF : 0xFF)),
                            static_cast<std::uint32_t>((m.board().clock_hz + bit / 2) / bit)});
            last_out_cycle_ = now;
            any_out_ = true;
        }
        if ((con & kLb) || echo) {
            // The receiver samples the frame on the line while it is sent:
            // the echo is complete together with the transmission, not one
            // frame later (firmware that ignores its echo in a short window
            // after a byte depends on that).
            if (!rx_busy_ && rx_fifo_.empty())
                deliver(m, shift_);
            else {
                rx_fifo_.push_back(shift_);
                start_rx(m);
            }
        }
        set_ir(m, S0TIC);
        if (tbuf_full_) start_tx(m);
        break;
    }
    case kInput: {
        const std::size_t i = tag >> 4;
        if (i >= log_.size()) break;
        const Input& in = log_[i];
        if (in.low_cycles == 0) {
            rx_fifo_.push_back(
                static_cast<std::uint16_t>(in.byte | (in.bit8 ? 0x100 : 0) | (in.framing_error ? kFrameError : 0)));
            start_rx(m);
            break;
        }
        if (in.hold) {
            // The line goes low now (hold_low): RXD0 reads low until it ends,
            // and the UART frames it at the stop bit sample from now.
            rxd_low_until_ = std::max(rxd_low_until_, in.cycle + in.low_cycles);
            frame_low(m, in.low_cycles, 0);
            break;
        }
        // The pulse has already ended when the host reports it
        // (receive_low): the falling edge was low_cycles ago.
        frame_low(m, in.low_cycles, in.low_cycles);
        break;
    }
    case kLowDone: {
        if (low_pending_.empty()) break;
        const std::uint16_t v = low_pending_.front();
        low_pending_.pop_front();
        if (rx_busy_)
            rx_fifo_.push_back(v);
        else
            deliver(m, v);
        break;
    }
    case kRxDone: {
        rx_busy_ = false;
        if (rx_fifo_.empty()) break;
        const std::uint16_t in = rx_fifo_.front();
        rx_fifo_.pop_front();
        deliver(m, in);
        start_rx(m);
        break;
    }
    }
}

void Asc0::deliver(Machine& m, std::uint16_t in) {
    const std::uint16_t con = m.sfr_get(S0CON);
    if (!(con & kRun) || !(con & kRen)) return;
    // Wake-up mode: only frames with the 9th bit set are received.
    if ((con & 7) == 5 && !(in & 0x100)) return;
    std::uint16_t c = con;
    bool error = false;
    if (m.sfr_get(S0RIC) & 0x80) {
        if (con & kOen) {
            c |= kOe;
            error = true;
        }
    } else {
        m.sfr_set(S0RBUF, in & (nine_bits(con) ? 0x1FF : 0xFF));
        set_ir(m, S0RIC);
    }
    if ((in & kFrameError) && (con & kFen)) {
        c |= kFe;
        error = true;
    }
    if (c != con) m.sfr_set(S0CON, c);
    if (error) set_ir(m, S0EIC);
}

void Asc0::save(StateWriter& w) const {
    w.put(tx_busy_);
    w.put(tbuf_full_);
    w.put(tbuf_);
    w.put(shift_);
    w.put(rx_busy_);
    w.put<std::uint64_t>(rx_fifo_.size());
    for (auto v : rx_fifo_) w.put(v);
    w.put<std::uint64_t>(low_pending_.size());
    for (auto v : low_pending_) w.put(v);
    w.put(inputs_seen_);
    w.put(rxd_low_until_);
}

void Asc0::load(StateReader& r) {
    r.get(tx_busy_);
    r.get(tbuf_full_);
    r.get(tbuf_);
    r.get(shift_);
    r.get(rx_busy_);
    rx_fifo_.resize(r.get<std::uint64_t>());
    for (auto& v : rx_fifo_) r.get(v);
    low_pending_.resize(r.get<std::uint64_t>());
    for (auto& v : low_pending_) r.get(v);
    r.get(inputs_seen_);
    r.get(rxd_low_until_);
}

void Asc0::after_load(Machine& m, bool replay) {
    if (!replay) {
        // A new timeline: forget what the host sent after the snapshot.
        while (log_.size() > inputs_seen_) log_.pop_back();
        while (!log_.empty() && log_.back().cycle > m.cycles()) log_.pop_back();
        inputs_seen_ = log_.size();
        // Output from now on is new, even where it repeats old output.
        last_out_cycle_ = m.cycles();
        any_out_ = false;
        return;
    }
    // Input the host sent after the snapshot was taken.
    for (std::size_t i = static_cast<std::size_t>(inputs_seen_); i < log_.size(); ++i) schedule_input(m, i);
    inputs_seen_ = log_.size();
}

// ---- CAPCOM ----------------------------------------------------------------

namespace {
constexpr Addr kCcm[8] = {0xFF52, 0xFF54, 0xFF56, 0xFF58, 0xFF22, 0xFF24, 0xFF26, 0xFF28};
Addr cc_addr(int ch) { return ch < 16 ? 0xFE80u + 2u * static_cast<Addr>(ch) : 0xFE60u + 2u * static_cast<Addr>(ch - 16); }
Addr cc_ic(int ch) {
    if (ch < 16) return 0xFF78u + 2u * static_cast<Addr>(ch);
    if (ch <= 28) return 0xF160u + 2u * static_cast<Addr>(ch - 16);
    return 0xF184u + 8u * static_cast<Addr>(ch - 29);  // CC29IC 0F184H, CC30IC 0F18CH, CC31IC 0F194H
}
enum : std::uint32_t { kOverflow = 0, kCompare = 0x100 };
}  // namespace

int Capcom::mode(const Machine& m, int ch) const {
    return (m.sfr_get(kCcm[ch / 4]) >> (4 * (ch % 4))) & 7;
}

int Capcom::timer_of(const Machine& m, int ch) const {
    const bool acc = (m.sfr_get(kCcm[ch / 4]) >> (4 * (ch % 4) + 3)) & 1;
    return (ch < 16 ? 0 : 2) + (acc ? 1 : 0);
}

std::uint16_t Capcom::value(const Machine& m, int i) const {
    const Timer& t = t_[static_cast<std::size_t>(i)];
    if (!t.running) return t.base;
    const std::uint64_t ticks = (m.cycles() - t.base_cycle) >> t.shift;
    std::uint64_t v = t.base + ticks;
    if (v > 0xFFFF) {
        const std::uint64_t rel = m.sfr_get(kReload[i]);
        const std::uint64_t period = 0x10000 - rel;
        v = rel + (v - 0x10000) % period;
    }
    return static_cast<std::uint16_t>(v);
}

void Capcom::schedule_overflow(Machine& m, int i) {
    m.cancel(*this, kOverflow | static_cast<std::uint32_t>(i));
    const Timer& t = t_[static_cast<std::size_t>(i)];
    if (!t.running) return;
    const std::uint64_t at = t.base_cycle + ((0x10000u - std::uint64_t{t.base}) << t.shift);
    m.schedule(*this, at > m.cycles() ? at - m.cycles() : 0, kOverflow | static_cast<std::uint32_t>(i));
}

void Capcom::schedule_compare(Machine& m, int ch) {
    m.cancel(*this, kCompare | static_cast<std::uint32_t>(ch));
    const int md = mode(m, ch);
    if (md < 4) return;
    const int ti = timer_of(m, ch);
    const Timer& t = t_[static_cast<std::size_t>(ti)];
    if (!t.running) return;
    // Modes 2 and 3 match once per timer period.
    if (md >= 6 && ((matched_this_period_ >> ch) & 1)) return;
    // The timer counts up from 'base' at base_cycle until it overflows (the
    // overflow event then rebases it), so only a match before then is
    // scheduled here: the timer passes CCx at tick (c - base).
    const std::uint16_t c = m.sfr_get(cc_addr(ch));
    const std::uint16_t now = value(m, ti);
    if (c <= now || c < t.base) return;  // next period (rescheduled at the overflow)
    const std::uint64_t at = t.base_cycle + (std::uint64_t{static_cast<std::uint16_t>(c - t.base)} << t.shift);
    m.schedule(*this, at > m.cycles() ? at - m.cycles() : 0, kCompare | static_cast<std::uint32_t>(ch));
}

void Capcom::schedule_timer_channels(Machine& m, int ti) {
    for (int ch = 0; ch < 32; ++ch)
        if ((ch < 16) == (ti < 2) && timer_of(m, ch) == ti) schedule_compare(m, ch);
}

void Capcom::rebase(Machine& m, int i) {
    Timer& t = t_[static_cast<std::size_t>(i)];
    t.base = value(m, i);
    // Keep the prescaler phase: count from the last tick.
    if (t.running) t.base_cycle = m.cycles() - ((m.cycles() - t.base_cycle) & ((1ull << t.shift) - 1));
    else t.base_cycle = m.cycles();
}

void Capcom::configure(Machine& m, int i) {
    const std::uint16_t con = m.sfr_get(i < 2 ? T01CON : T78CON);
    const int shift = (i & 1) ? 8 : 0;
    Timer& t = t_[static_cast<std::size_t>(i)];
    rebase(m, i);
    const bool run = ((con >> (shift + 6)) & 1) && !((con >> (shift + 3)) & 1);
    if (run && !t.running) t.base_cycle = m.cycles();
    t.running = run;
    t.shift = ((con >> shift) & 7) + 3;
    schedule_overflow(m, i);
    schedule_timer_channels(m, i);
}

void Capcom::attach(Machine& m) {
    for (int i = 0; i < 4; ++i) {
        SfrHook h;
        h.read = [this, i](Machine& mm, Addr, std::uint16_t) { return value(mm, i); };
        auto assign = [this, i](Machine& mm, std::uint16_t v) {
            Timer& t = t_[static_cast<std::size_t>(i)];
            t.base = v;
            t.base_cycle = mm.cycles();
            schedule_overflow(mm, i);
            schedule_timer_channels(mm, i);
        };
        h.write = [this, i, assign](Machine& mm, Addr, std::uint16_t, std::uint16_t v) {
            assign(mm, v);
            // C167CS manual 16.5: a CPU write enables a fresh comparison.
            compare_value(mm, i, false);
        };
        // The debugger sees the count, and a count it writes is counted on.
        h.peek = [this, i](Machine& mm, Addr) { return value(mm, i); };
        h.poke = [assign](Machine& mm, Addr, std::uint16_t v) { assign(mm, v); };
        m.set_hook(kTimer[i], h);
        m.set_hook(kReload[i], SfrHook{});
    }
    for (Addr con : {T01CON, T78CON}) {
        SfrHook h;
        h.write = [this, con](Machine& mm, Addr, std::uint16_t, std::uint16_t) {
            const int first = con == T01CON ? 0 : 2;
            configure(mm, first);
            configure(mm, first + 1);
        };
        // T01CON set from the debugger starts or stops the timers too.
        h.poke = [h](Machine& mm, Addr a, std::uint16_t v) { h.write(mm, a, v, v); };
        m.set_hook(con, h);
    }
    for (int g = 0; g < 8; ++g) {
        SfrHook h;
        h.write = [this, g](Machine& mm, Addr, std::uint16_t, std::uint16_t) {
            for (int ch = 4 * g; ch < 4 * g + 4; ++ch) schedule_compare(mm, ch);
        };
        m.set_hook(kCcm[g], h);
    }
    for (int ch = 0; ch < 32; ++ch) {
        SfrHook h;
        h.write = [this, ch](Machine& mm, Addr, std::uint16_t, std::uint16_t) { schedule_compare(mm, ch); };
        m.set_hook(cc_addr(ch), h);
    }
}

void Capcom::reset(bool) {
    t_ = {};
    outputs_ = 0;
    matched_this_period_ = 0;
}

// The port latch bit of channel 'ch's pin (CCxIO): P2 for CC0..CC15, P8
// for CC16..CC23, P1H.4..7 for CC24..CC27, P7.4..7 for CC28..CC31. Compare
// modes 1 and 3 drive the pin by changing this latch, as on the chip.
static std::pair<Addr, int> capcom_latch(int ch) {
    if (ch < 16) return {0xFFC0, ch};
    if (ch < 24) return {0xFFD4, ch - 16};
    if (ch < 28) return {0xFF06, ch - 20};
    return {0xFFD0, ch - 24};
}

bool Capcom::latch_bit(const Machine& m, int ch) const {
    const auto [a, bit] = capcom_latch(ch);
    return (m.sfr_get(a) >> bit) & 1;
}

void Capcom::drive(Machine& m, int ch, bool level) {
    const auto [a, bit] = capcom_latch(ch);
    const std::uint16_t v = m.sfr_get(a);
    m.sfr_set(a, static_cast<std::uint16_t>(level ? v | (1u << bit) : v & ~(1u << bit)));
    if (level) outputs_ |= 1u << ch;
    else outputs_ &= ~(1u << ch);
}

void Capcom::event(Machine& m, std::uint32_t tag) {
    if (tag & kCompare) {
        const int ch = static_cast<int>(tag & 0x1F);
        const int md = mode(m, ch);
        if (md < 4) return;
        ++matches_[static_cast<std::size_t>(ch)];
        if (md == 5) drive(m, ch, !latch_bit(m, ch));
        if (md == 7) drive(m, ch, true);
        if (md >= 6) matched_this_period_ |= 1u << ch;
        set_ir(m, cc_ic(ch));
        return;
    }
    const int i = static_cast<int>(tag & 3);
    Timer& t = t_[static_cast<std::size_t>(i)];
    if (!t.running) return;
    t.base_cycle += (0x10000u - std::uint64_t{t.base}) << t.shift;
    t.base = m.sfr_get(kReload[i]);
    set_ir(m, kTimerIc[i]);
    // A new period: modes 2 and 3 may match again; mode 3 outputs clear.
    for (int ch = 0; ch < 32; ++ch) {
        if ((ch < 16) != (i < 2) || timer_of(m, ch) != i) continue;
        matched_this_period_ &= ~(1u << ch);
        if (mode(m, ch) == 7) drive(m, ch, false);
        // A channel equal to the reload value matches as the timer reloads.
        if (mode(m, ch) >= 4 && m.sfr_get(cc_addr(ch)) == t.base) {
            m.cancel(*this, kCompare | static_cast<std::uint32_t>(ch));
            m.schedule(*this, 0, kCompare | static_cast<std::uint32_t>(ch));
            continue;
        }
        schedule_compare(m, ch);
    }
    schedule_overflow(m, i);
}

// C167CS manual, Counter Mode: TxM=1, TxI=000 selects the internal
// T6 overflow/underflow pulse independently of T6IE and the output pin.
void Capcom::t6_wrap(Machine& m) {
    for (int i = 0; i < 4; ++i) {
        const auto con = m.sfr_get(i < 2 ? T01CON : T78CON);
        if (((con >> (8 * (i & 1))) & 0x4F) != 0x48) continue;
        count_pulse(m, i);
    }
}

void Capcom::count_edge(Machine& m, int timer, bool rising) {
    if (timer != 0 && timer != 2) return;
    const auto con = m.sfr_get(timer == 0 ? T01CON : T78CON);
    if ((con & 0x4C) != 0x48) return;
    if (con & (rising ? 1 : 2)) count_pulse(m, timer);
}

void Capcom::count_pulse(Machine& m, int i) {
    Timer& t = t_[static_cast<std::size_t>(i)];
    const bool wrap = t.base == 0xFFFF;
    if (wrap) {
        t.base = m.sfr_get(kReload[i]);
        set_ir(m, kTimerIc[i]);
    } else {
        ++t.base;
    }
    compare_value(m, i, wrap);
}

void Capcom::compare_value(Machine& m, int i, bool wrap) {
    const Timer& t = t_[static_cast<std::size_t>(i)];
    const int first = i < 2 ? 0 : 16;
    for (int ch = first; ch < first + 16; ++ch) {
        if (timer_of(m, ch) != i) continue;
        const int md = mode(m, ch);
        if (wrap) {
            matched_this_period_ &= ~(1u << ch);
            if (md == 7) drive(m, ch, false);
        }
        if (md < 4 || m.sfr_get(cc_addr(ch)) != t.base) continue;
        if (md >= 6 && ((matched_this_period_ >> ch) & 1)) continue;
        event(m, kCompare | static_cast<std::uint32_t>(ch));
    }
}

void Capcom::input_edge(Machine& m, int ch, bool rising) {
    if (ch < 0 || ch > 31) return;
    const int md = mode(m, ch);
    const bool take = (md == 1 && rising) || (md == 2 && !rising) || md == 3;
    if (!take) return;
    m.sfr_set(cc_addr(ch), value(m, timer_of(m, ch)));
    set_ir(m, cc_ic(ch));
}

void Capcom::save(StateWriter& w) const {
    w.put(t_);
    w.put(outputs_);
    w.put(matched_this_period_);
    w.put(matches_);
}

void Capcom::load(StateReader& r) {
    r.get(t_);
    r.get(outputs_);
    r.get(matched_this_period_);
    r.get(matches_);
}

// ---- GPT2 ------------------------------------------------------------------

namespace {
constexpr Addr kGptTimer[2] = {0xFE46, 0xFE48};  // T5, T6
constexpr Addr kGptCon[2] = {0xFF46, 0xFF48};    // T5CON, T6CON
constexpr Addr kGptIc[2] = {0xFF66, 0xFF68};     // T5IC, T6IC
constexpr Addr CAPREL = 0xFE4A;
constexpr std::uint16_t kT6Otl = 1u << 10, kT6Sr = 1u << 15;
}  // namespace

// The value the timer takes after it wraps (T6 reloads from CAPREL with T6SR).
static std::uint16_t gpt_reload(const Machine& m, int i, bool down) {
    if (i == 1 && (m.sfr_get(kGptCon[1]) & kT6Sr)) return m.sfr_get(CAPREL);
    return down ? 0xFFFF : 0x0000;
}

std::uint16_t Gpt2::value(const Machine& m, int i) const {
    const Timer& t = t_[static_cast<std::size_t>(i)];
    if (!t.running) return t.base;
    const std::uint64_t ticks = (m.cycles() - t.base_cycle) >> t.shift;
    const std::uint64_t rel = gpt_reload(m, i, t.down);
    if (t.down) {
        if (ticks <= t.base) return static_cast<std::uint16_t>(t.base - ticks);
        return static_cast<std::uint16_t>(rel - (ticks - t.base - 1) % (rel + 1));
    }
    const std::uint64_t v = t.base + ticks;
    if (v <= 0xFFFF) return static_cast<std::uint16_t>(v);
    return static_cast<std::uint16_t>(rel + (v - 0x10000) % (0x10000 - rel));
}

void Gpt2::schedule_wrap(Machine& m, int i) {
    m.cancel(*this, static_cast<std::uint32_t>(i));
    const Timer& t = t_[static_cast<std::size_t>(i)];
    if (!t.running) return;
    const std::uint64_t ticks = t.down ? std::uint64_t{t.base} + 1 : 0x10000u - std::uint64_t{t.base};
    const std::uint64_t at = t.base_cycle + (ticks << t.shift);
    m.schedule(*this, at > m.cycles() ? at - m.cycles() : 0, static_cast<std::uint32_t>(i));
}

void Gpt2::rebase(Machine& m, int i) {
    Timer& t = t_[static_cast<std::size_t>(i)];
    t.base = value(m, i);
    // Keep the prescaler phase: count from the last tick.
    if (t.running) t.base_cycle = m.cycles() - ((m.cycles() - t.base_cycle) & ((1ull << t.shift) - 1));
    else t.base_cycle = m.cycles();
}

void Gpt2::configure(Machine& m, int i) {
    const std::uint16_t con = m.sfr_get(kGptCon[i]);
    Timer& t = t_[static_cast<std::size_t>(i)];
    rebase(m, i);
    const bool run = ((con >> 6) & 1) && ((con >> 3) & 7) == 0;
    if (run && !t.running) t.base_cycle = m.cycles();
    t.running = run;
    t.down = (con >> 7) & 1;
    t.shift = (con & 7) + 2;
    schedule_wrap(m, i);
}

// C167CS manual 10.2.2: CI selects CAPIN edges or T3 input pins.
// T5SC gates only the latch. Clearing T5 and requesting CR are independent.
void Gpt2::port3_change(Machine& m, std::uint16_t before, std::uint16_t after) {
    const auto con = m.sfr_get(kGptCon[0]);
    const int ci = (con >> 12) & 3;
    const int changed = before ^ after;
    if (con & (1 << 10)) {  // CT3: either edge on T3IN or T3EUD
        const int selected = ((ci & 1) ? 0x40 : 0) | ((ci & 2) ? 0x10 : 0);
        if (!(changed & selected)) return;
    } else if (!(changed & 4) || !(ci & ((after & 4) ? 1 : 2))) {
        return;
    }
    if (con & 0x8000) m.sfr_set(CAPREL, value(m, 0));
    if (con & 0x4000) {
        rebase(m, 0);
        t_[0].base = 0;
        schedule_wrap(m, 0);
    }
    set_ir(m, 0xFF6A);  // CRIC
}

void Gpt2::attach(Machine& m) {
    for (int i = 0; i < 2; ++i) {
        SfrHook h;
        h.read = [this, i](Machine& mm, Addr, std::uint16_t) { return value(mm, i); };
        h.write = [this, i](Machine& mm, Addr, std::uint16_t, std::uint16_t v) {
            Timer& t = t_[static_cast<std::size_t>(i)];
            t.base = v;
            t.base_cycle = mm.cycles();
            schedule_wrap(mm, i);
        };
        // The debugger sees the count, and a count it writes is counted on.
        h.peek = [this, i](Machine& mm, Addr) { return value(mm, i); };
        h.poke = [h](Machine& mm, Addr a, std::uint16_t v) { h.write(mm, a, v, v); };
        m.set_hook(kGptTimer[i], h);
        SfrHook c;
        c.write = [this, i](Machine& mm, Addr, std::uint16_t, std::uint16_t) { configure(mm, i); };
        // T5CON/T6CON set from the debugger start or stop the timer too.
        c.poke = [c](Machine& mm, Addr a, std::uint16_t v) { c.write(mm, a, v, v); };
        m.set_hook(kGptCon[i], c);
    }
    m.set_hook(CAPREL, SfrHook{});
}

void Gpt2::reset(bool) { t_ = {}; }

void Gpt2::event(Machine& m, std::uint32_t tag) {
    const int i = static_cast<int>(tag & 1);
    Timer& t = t_[static_cast<std::size_t>(i)];
    if (!t.running) return;
    const std::uint64_t ticks = t.down ? std::uint64_t{t.base} + 1 : 0x10000u - std::uint64_t{t.base};
    t.base_cycle += ticks << t.shift;
    t.base = gpt_reload(m, i, t.down);
    if (i == 1) {
        m.sfr_set(kGptCon[1], static_cast<std::uint16_t>(m.sfr_get(kGptCon[1]) ^ kT6Otl));
        if (auto* cc = m.find_device<Capcom>()) cc->t6_wrap(m);
    }
    set_ir(m, kGptIc[i]);
    schedule_wrap(m, i);
}

void Gpt2::save(StateWriter& w) const { w.put(t_); }

void Gpt2::load(StateReader& r) { r.get(t_); }

// ---- ADC -------------------------------------------------------------------

void Adc::attach(Machine& m) {
    SfrHook con;
    con.readonly_mask = kAdbsy;
    con.write = [this](Machine& mm, Addr, std::uint16_t old, std::uint16_t v) {
        if ((v & kAdst) && !(old & kAdst) && !busy_) {
            channel_ = v & 0xF;
            busy_ = true;
            mm.sfr_set(ADCON, static_cast<std::uint16_t>(v | kAdbsy));
            mm.cancel(*this, 0);
            mm.schedule(*this, conversion_cycles, 0);
        } else if ((v & kAdst) && !(old & kAdst) && busy_) {
            // "Setting bit ADST while a conversion is running, will abort this
            // conversion and start a new conversion with the parameters
            // specified in ADCON" (C167CR User's Manual, A/D converter).
            channel_ = v & 0xF;
            mm.cancel(*this, 0);
            mm.schedule(*this, conversion_cycles, 0);
        }
        // Clearing ADST ends continuous and scan modes after the conversion
        // in progress (see event()).
    };
    m.set_hook(ADCON, con);
    SfrHook dat;
    dat.readonly_mask = 0xFFFF;
    m.set_hook(ADDAT, dat);
}

void Adc::reset(bool power_on) {
    busy_ = false;
    channel_ = 0;
    // The inputs are voltages outside the chip: a reset of the CPU does not
    // change them. Only the very first power-on gives them their default, so
    // a board file's "inputs" and set_adc() values survive later resets.
    if (power_on && !inputs_initialised_) {
        inputs_.fill(0x200);
        inputs_initialised_ = true;
    }
}

void Adc::event(Machine& m, std::uint32_t) {
    std::uint16_t con = m.sfr_get(ADCON);
    m.sfr_set(ADDAT, static_cast<std::uint16_t>((channel_ << 12) | inputs_[static_cast<std::size_t>(channel_)]));
    set_ir(m, ADCIC);
    const int mode = (con >> 4) & 3;  // 0 single, 1 continuous, 2 scan, 3 continuous scan
    bool more = false;
    if (mode == 1 && (con & kAdst)) {
        more = true;
    } else if (mode >= 2) {
        if (channel_ > 0) {
            --channel_;
            more = true;
        } else if (mode == 3 && (con & kAdst)) {
            channel_ = con & 0xF;
            more = true;
        }
    }
    if (more) {
        m.schedule(*this, conversion_cycles, 0);
        return;
    }
    busy_ = false;
    con = static_cast<std::uint16_t>(con & ~(kAdbsy | kAdst));
    m.sfr_set(ADCON, con);
}

void Adc::save(StateWriter& w) const {
    w.put(channel_);
    w.put(busy_);
    w.put(inputs_);
}

void Adc::load(StateReader& r) {
    r.get(channel_);
    r.get(busy_);
    r.get(inputs_);
}

// ---- SSC -------------------------------------------------------------------

namespace {
constexpr Addr SSCCON = 0xFFB2, SSCTB = 0xF0B0, SSCRB = 0xF0B2, SSCBR = 0xF0B4, SSCTIC = 0xFF72, SSCRIC = 0xFF74;
constexpr Addr P6 = 0xFFCC;
constexpr std::uint16_t kSscEn = 1u << 15, kSscMs = 1u << 14, kSscBsy = 1u << 12;
}  // namespace

void Ssc::attach(Machine& m) {
    SfrHook con;
    m.set_hook(SSCCON, con);
    m.set_hook(SSCBR, SfrHook{});
    SfrHook tb;
    tb.write = [this](Machine& mm, Addr, std::uint16_t, std::uint16_t v) {
        tb_ = v;
        tb_full_ = true;
        if (!busy_) start(mm);
    };
    m.set_hook(SSCTB, tb);
    SfrHook rb;
    rb.readonly_mask = 0xFFFF;
    m.set_hook(SSCRB, rb);
}

void Ssc::reset(bool) {
    busy_ = tb_full_ = false;
}

void Ssc::start(Machine& m) {
    const std::uint16_t con = m.sfr_get(SSCCON);
    if (!(con & kSscEn) || !(con & kSscMs) || !tb_full_) return;
    shift_ = tb_;
    tb_full_ = false;
    busy_ = true;
    m.sfr_set(SSCCON, static_cast<std::uint16_t>(con | kSscBsy));
    set_ir(m, SSCTIC);
    const std::uint64_t bits = (con & 0xF) + 1u;
    const std::uint64_t bit = 2u * (static_cast<std::uint64_t>(m.sfr_get(SSCBR)) + 1u);
    m.schedule(*this, bits * bit, 0);
}

void Ssc::event(Machine& m, std::uint32_t) {
    busy_ = false;
    const std::uint16_t con = m.sfr_get(SSCCON);
    const std::uint16_t mask = static_cast<std::uint16_t>((1u << ((con & 0xF) + 1u)) - 1u);
    const std::uint16_t in = reply ? reply(static_cast<std::uint16_t>(shift_ & mask), m.sfr_get(P6)) : 0;
    ++transfers_;
    m.sfr_set(SSCRB, static_cast<std::uint16_t>(in & mask));
    m.sfr_set(SSCCON, static_cast<std::uint16_t>(con & ~kSscBsy));
    set_ir(m, SSCRIC);
    if (tb_full_) start(m);
}

void Ssc::save(StateWriter& w) const {
    w.put(busy_);
    w.put(tb_full_);
    w.put(tb_);
    w.put(shift_);
    w.put(transfers_);
}

void Ssc::load(StateReader& r) {
    r.get(busy_);
    r.get(tb_full_);
    r.get(tb_);
    r.get(shift_);
    r.get(transfers_);
}

// ---- PWM -------------------------------------------------------------------

namespace {
constexpr Addr kPt[4] = {0xF030, 0xF032, 0xF034, 0xF036};
constexpr Addr kPp[4] = {0xF038, 0xF03A, 0xF03C, 0xF03E};
constexpr Addr kPw[4] = {0xFE30, 0xFE32, 0xFE34, 0xFE36};
constexpr Addr PWMCON0 = 0xFF30, PWMCON1 = 0xFF32, PWMIC = 0xF17E;
constexpr std::uint16_t kPb01 = 1u << 12;
constexpr Addr P3 = 0xFFC4, P7 = 0xFFD0;
}  // namespace

// The timer's position in its cycle, from 0 at the start of a period: in
// edge mode 0..PP, in center mode 0..2 PP + 1 (up 0..PP, then down PP..0).
// A timer above PP (PP was lowered) counts up through FFFFH first.
std::uint16_t Pwm::value(const Machine& m, int i) const {
    const Channel& c = ch_[static_cast<std::size_t>(i)];
    if (!c.running) return c.base;
    const std::uint64_t pp = m.sfr_get(kPp[i]);
    std::uint64_t k = (m.cycles() - c.base_cycle) >> c.shift;
    if (!c.center) {
        std::uint64_t v = c.base;
        if (v > pp) {
            if (v + k <= 0xFFFF) return static_cast<std::uint16_t>(v + k);
            k -= 0x10000 - v;
            v = 0;
        }
        return static_cast<std::uint16_t>((v + k) % (pp + 1));
    }
    const std::uint64_t len = 2 * (pp + 1);
    const std::uint64_t b = std::min<std::uint64_t>(c.base, pp);
    const std::uint64_t p = ((c.down ? 2 * pp + 1 - b : b) + k) % len;
    return static_cast<std::uint16_t>(p <= pp ? p : 2 * pp + 1 - p);
}

bool Pwm::raw_output(const Machine& m, int i) const {
    return value(m, i) >= ch_[static_cast<std::size_t>(i)].shadow;
}

bool Pwm::output(const Machine& m, int i) const {
    bool v = raw_output(m, i);
    if (i == 0 && (m.sfr_get(PWMCON1) & kPb01)) v = v && raw_output(m, 1);
    return v;
}

void Pwm::rebase(Machine& m, int i) {
    Channel& c = ch_[static_cast<std::size_t>(i)];
    if (c.running && c.center) {
        // Keep the direction: find it from the position in the cycle.
        const std::uint64_t pp = m.sfr_get(kPp[i]);
        const std::uint64_t k = (m.cycles() - c.base_cycle) >> c.shift;
        const std::uint64_t b = std::min<std::uint64_t>(c.base, pp);
        const std::uint64_t p = ((c.down ? 2 * pp + 1 - b : b) + k) % (2 * (pp + 1));
        c.down = p > pp;
    }
    c.base = value(m, i);
    if (c.running) c.base_cycle = m.cycles() - ((m.cycles() - c.base_cycle) & ((1ull << c.shift) - 1));
    else c.base_cycle = m.cycles();
}

void Pwm::schedule_next(Machine& m, int i) {
    m.cancel(*this, static_cast<std::uint32_t>(i));
    const Channel& c = ch_[static_cast<std::size_t>(i)];
    if (!c.running) return;
    const std::uint64_t pp = m.sfr_get(kPp[i]);
    std::uint64_t ticks;
    if (!c.center) {
        ticks = c.base <= pp ? pp - c.base + 1 : 0x10000u - c.base + pp + 1;
    } else {
        const std::uint64_t b = std::min<std::uint64_t>(c.base, pp);
        const std::uint64_t p = c.down ? 2 * pp + 1 - b : b;
        ticks = 2 * (pp + 1) - p;
    }
    const std::uint64_t at = c.base_cycle + (ticks << c.shift);
    m.schedule(*this, at > m.cycles() ? at - m.cycles() : 0, static_cast<std::uint32_t>(i));
}

void Pwm::configure(Machine& m, int i) {
    Channel& c = ch_[static_cast<std::size_t>(i)];
    rebase(m, i);
    const std::uint16_t con0 = m.sfr_get(PWMCON0), con1 = m.sfr_get(PWMCON1);
    const bool run = (con0 >> i) & 1;
    if (run && !c.running) c.base_cycle = m.cycles();
    c.running = run;
    c.shift = ((con0 >> (4 + i)) & 1) ? 6 : 0;
    const bool center = (con1 >> (4 + i)) & 1;
    if (center != c.center) c.down = false;
    c.center = center;
    schedule_next(m, i);
}

void Pwm::period_start(Machine& m, int i) {
    Channel& c = ch_[static_cast<std::size_t>(i)];
    c.shadow = m.sfr_get(kPw[i]);
    ++c.periods;
    std::uint16_t con0 = static_cast<std::uint16_t>(m.sfr_get(PWMCON0) | (1u << (12 + i)));
    // Single-shot mode (PS2, PS3; edge-aligned): the timer stops at 0.
    if (i >= 2 && !c.center && ((m.sfr_get(PWMCON1) >> (12 + i)) & 1)) {
        c.running = false;
        con0 = static_cast<std::uint16_t>(con0 & ~(1u << i));
    }
    m.sfr_set(PWMCON0, con0);
    if ((con0 >> (8 + i)) & 1) set_ir(m, PWMIC);
}

void Pwm::event(Machine& m, std::uint32_t tag) {
    const int i = static_cast<int>(tag & 3);
    Channel& c = ch_[static_cast<std::size_t>(i)];
    if (!c.running) return;
    const std::uint64_t pp = m.sfr_get(kPp[i]);
    std::uint64_t ticks;
    if (!c.center) {
        ticks = c.base <= pp ? pp - c.base + 1 : 0x10000u - c.base + pp + 1;
    } else {
        const std::uint64_t b = std::min<std::uint64_t>(c.base, pp);
        ticks = 2 * (pp + 1) - (c.down ? 2 * pp + 1 - b : b);
    }
    c.base_cycle += ticks << c.shift;
    c.base = 0;
    c.down = false;
    period_start(m, i);
    schedule_next(m, i);
}

void Pwm::attach(Machine& m) {
    for (int i = 0; i < 4; ++i) {
        SfrHook t;
        t.read = [this, i](Machine& mm, Addr, std::uint16_t) { return value(mm, i); };
        t.write = [this, i](Machine& mm, Addr, std::uint16_t, std::uint16_t v) {
            Channel& c = ch_[static_cast<std::size_t>(i)];
            c.base = v;
            c.base_cycle = mm.cycles();
            schedule_next(mm, i);
        };
        t.peek = [this, i](Machine& mm, Addr) { return value(mm, i); };
        t.poke = [t](Machine& mm, Addr a, std::uint16_t v) { t.write(mm, a, v, v); };
        m.set_hook(kPt[i], t);
        // A new period: the count so far was against the old one.
        SfrHook pp;
        pp.write = [this, i](Machine& mm, Addr a, std::uint16_t old, std::uint16_t v) {
            mm.sfr_set(a, old);
            rebase(mm, i);
            mm.sfr_set(a, v);
            schedule_next(mm, i);
        };
        pp.poke = [this, i](Machine& mm, Addr, std::uint16_t) { schedule_next(mm, i); };
        m.set_hook(kPp[i], pp);
        // PWx goes straight to the shadow while the timer stands.
        SfrHook pw;
        pw.write = [this, i](Machine&, Addr, std::uint16_t, std::uint16_t v) {
            Channel& c = ch_[static_cast<std::size_t>(i)];
            if (!c.running) c.shadow = v;
        };
        pw.poke = [pw](Machine& mm, Addr a, std::uint16_t v) { pw.write(mm, a, v, v); };
        m.set_hook(kPw[i], pw);
    }
    SfrHook con0;
    con0.write = [this](Machine& mm, Addr, std::uint16_t old, std::uint16_t v) {
        for (int i = 0; i < 4; ++i) {
            const std::uint16_t bits = static_cast<std::uint16_t>((1u << i) | (1u << (4 + i)));
            if ((old ^ v) & bits) configure(mm, i);
        }
        // A request flag set, or its interrupt enabled, by software.
        const unsigned was = (old >> 12) & (old >> 8) & 0xF, now = (v >> 12) & (v >> 8) & 0xF;
        if (now & ~was) set_ir(mm, PWMIC);
    };
    con0.poke = [this](Machine& mm, Addr, std::uint16_t) {
        for (int i = 0; i < 4; ++i) configure(mm, i);
    };
    m.set_hook(PWMCON0, con0);
    SfrHook con1;
    con1.write = [this](Machine& mm, Addr, std::uint16_t old, std::uint16_t v) {
        for (int i = 0; i < 4; ++i)
            if (((old ^ v) >> (4 + i)) & 1) configure(mm, i);
    };
    con1.poke = [con1](Machine& mm, Addr a, std::uint16_t v) { con1.write(mm, a, static_cast<std::uint16_t>(~v), v); };
    m.set_hook(PWMCON1, con1);
}

void Pwm::reset(bool) { ch_ = {}; }

void Pwm::save(StateWriter& w) const { w.put(ch_); }

void Pwm::load(StateReader& r) { r.get(ch_); }

// ---- GPT1 (C167CS User's Manual, 10.1) ------------------------------------

namespace {
// GPT1 registers and pins, in T2, T3, T4 order.
constexpr Addr kGpt1Timer[3] = {0xFE40, 0xFE42, 0xFE44};
constexpr Addr kGpt1Con[3] = {0xFF40, 0xFF42, 0xFF44};
constexpr Addr kGpt1Ic[3] = {0xFF60, 0xFF62, 0xFF64};
constexpr Addr kP3 = 0xFFC4, kP5 = 0xFFA2;
// TxIN: T2IN P3.7, T3IN P3.6, T4IN P3.5. TxEUD: T2EUD P5.15, T3EUD P3.4,
// T4EUD P5.14 (table 10-1).
constexpr std::uint16_t kTxIn[3] = {0x80, 0x40, 0x20};
constexpr Addr kTxEudPort[3] = {kP5, kP3, kP5};
constexpr std::uint16_t kTxEud[3] = {0x8000, 0x10, 0x4000};
constexpr std::uint16_t kT3Otl = 1u << 10;

// Timer and gated timer modes count the divided CPU clock: only a wrap
// needs an event, and a pin or control change first settles the old
// interval, then samples the new direction and run condition. Counter and
// incremental interface modes count pin edges and T3OTL transitions; reload
// and capture modes stop the auxiliary timer, which holds T3's next value
// or the last value captured from T3.
class Gpt1 final : public Device {
    enum : unsigned { kTimerMode, kCounterMode, kGateLow, kGateHigh, kReloadMode, kCaptureMode, kIncremental };

    struct Channel {
        std::uint64_t tick = 0;  // position on the divided CPU clock
        std::uint16_t count = 0;
        unsigned shift = 3;
        bool enabled = false;  // counting the divided clock
        bool down = false;

        std::uint64_t remaining() const { return down ? count + 1u : 65536u - count; }
        std::uint64_t elapsed(std::uint64_t cycles) const { return (cycles >> shift) - tick; }
        bool pending(std::uint64_t cycles) const { return enabled && elapsed(cycles) >= remaining(); }

        std::uint16_t read(std::uint64_t cycles) const {
            if (!enabled) return count;
            const auto delta = elapsed(cycles);
            return static_cast<std::uint16_t>(down ? count - delta : count + delta);
        }
    };
    std::array<Channel, 3> channels_{};  // T2, T3, T4

    static unsigned control(const Machine& m, unsigned i) { return m.sfr_get(kGpt1Con[i]); }
    static unsigned mode(unsigned con) { return (con >> 3) & 7; }
    static bool level(Machine& m, Addr port, std::uint16_t bit) { return (m.sfr_peek(port) & bit) != 0; }

    // Table 10-1: TxUD, inverted by a high TxEUD when TxUDE is set.
    static bool count_down(Machine& m, unsigned i) {
        const unsigned con = control(m, i);
        const bool down = (con & 0x80) != 0;
        return (con & 0x100) && level(m, kTxEudPort[i], kTxEud[i]) ? !down : down;
    }

    // An over- or underflow of timer i; returns the value it continues from.
    // T3's toggles T3OTL, which clocks T2/T4 in counter mode and triggers
    // their reload (table 10-8, TxI = 1xx). Software writes to T3OTL do not.
    std::uint16_t wrapped(Machine& m, unsigned i, bool down) {
        set_ir(m, kGpt1Ic[i]);
        std::uint16_t next = down ? 0xFFFF : 0x0000;
        if (i != 1) return next;
        const auto t3con = static_cast<std::uint16_t>(m.sfr_get(kGpt1Con[1]) ^ kT3Otl);
        m.sfr_set(kGpt1Con[1], t3con);
        const unsigned edge = (t3con & kT3Otl) ? 1 : 2;  // TxI bit 0: rising, bit 1: falling
        int reload = -1;
        for (unsigned a : {0u, 2u}) {
            const unsigned con = control(m, a);
            if (!(con & 4) || !(con & edge)) continue;
            if (mode(con) == kCounterMode && (con & 0x40)) step(m, a, count_down(m, a));
            // Both selecting the same trigger: T2 is disregarded (10.1.2).
            if (mode(con) == kReloadMode) reload = static_cast<int>(a);
        }
        if (reload >= 0) {
            next = channels_[static_cast<unsigned>(reload)].count;
            set_ir(m, kGpt1Ic[static_cast<unsigned>(reload)]);
        }
        return next;
    }

    // One count of an edge-clocked timer.
    void step(Machine& m, unsigned i, bool down) {
        auto& t = channels_[i];
        const bool wrap = down ? t.count == 0 : t.count == 0xFFFF;
        t.count = static_cast<std::uint16_t>(down ? t.count - 1 : t.count + 1);
        if (wrap) t.count = wrapped(m, i, down);
    }

    void settle(Machine& m, unsigned i) {
        auto& t = channels_[i];
        if (!t.enabled) return;
        // Event delivery can lag the wrap by the rest of an instruction.
        // Settle before cancelling an event, including on a register write.
        auto elapsed = t.elapsed(m.cycles());
        t.tick += elapsed;
        while (elapsed >= t.remaining()) {
            elapsed -= t.remaining();
            t.count = wrapped(m, i, t.down);
        }
        t.count = static_cast<std::uint16_t>(t.down ? t.count - elapsed : t.count + elapsed);
        t.enabled = false;
    }

    void update(Machine& m, unsigned i) {
        settle(m, i);
        auto& t = channels_[i];
        const unsigned con = control(m, i);
        bool run = (con & 0x40) != 0;
        switch (mode(con)) {
        case kTimerMode: break;
        case kGateLow: run = run && !level(m, kP3, kTxIn[i]); break;
        case kGateHigh: run = run && level(m, kP3, kTxIn[i]); break;
        default: run = false;  // edge-clocked, or a stopped reload/capture register
        }
        t.enabled = run;
        t.down = count_down(m, i);
        t.shift = 3 + (con & 7);
        t.tick = m.cycles() >> t.shift;
        m.cancel(*this, i);
        if (run) m.schedule(*this, ((t.tick + t.remaining()) << t.shift) - m.cycles(), i);
    }

    // The count the CPU reads: a wrap whose event is still to come happens first.
    std::uint16_t value(Machine& m, unsigned i) {
        if (channels_[i].pending(m.cycles())) update(m, i);
        return channels_[i].read(m.cycles());
    }

    void load(Machine& m, unsigned i, std::uint16_t v) {
        settle(m, i);
        channels_[i].count = v;
        update(m, i);
    }

    // Combinations the manual reserves ("do not use"): they hold the count.
    static bool reserved(unsigned i, unsigned con) {
        const unsigned md = mode(con);
        if (md == 7 || (i == 1 && (md == kReloadMode || md == kCaptureMode))) return true;
        return (con & 4) && (md == kIncremental || (i == 1 && md == kCounterMode));
    }

public:
    std::string name() const override { return "GPT1"; }
    std::uint8_t read8(Addr) override { return 0xFF; }
    void write8(Addr, std::uint8_t) override {}
    void reset(bool) override { channels_ = {}; }
    void save(StateWriter& w) const override { w.put(channels_); }
    void load(StateReader& r) override { r.get(channels_); }

    void attach(Machine& m) override {
        for (unsigned i = 0; i < channels_.size(); ++i) {
            SfrHook timer;
            timer.read = [this, i](Machine& mm, Addr, std::uint16_t) { return value(mm, i); };
            timer.peek = [this, i](Machine& mm, Addr) { return channels_[i].read(mm.cycles()); };
            timer.poke = [this, i](Machine& mm, Addr, std::uint16_t v) { load(mm, i, v); };
            timer.write = [this, i](Machine& mm, Addr, std::uint16_t, std::uint16_t v) { load(mm, i, v); };
            m.set_hook(kGpt1Timer[i], timer);
            SfrHook con;
            con.write = [this, i](Machine& mm, Addr a, std::uint16_t, std::uint16_t v) {
                static constexpr const char* kName[3] = {"SFR T2CON (00FF40H)", "SFR T3CON (00FF42H)",
                                                         "SFR T4CON (00FF44H)"};
                if (reserved(i, v)) mm.report_unmodelled(a, true, v, std::string(kName[i]) + ": reserved mode");
                update(mm, i);
            };
            con.poke = [this, i](Machine& mm, Addr, std::uint16_t) { update(mm, i); };
            m.set_hook(kGpt1Con[i], con);
        }
    }

    // A level change on P3 or P5, from outside or from the port latch of a
    // pin configured as output.
    void inputs(Machine& m, Addr port, std::uint16_t before, std::uint16_t after) {
        const unsigned changed = before ^ after;
        for (unsigned i = 0; i < channels_.size(); ++i) {
            const bool in = port == kP3 && (changed & kTxIn[i]);
            const bool eud = port == kTxEudPort[i] && (changed & kTxEud[i]);
            if (!in && !eud) continue;
            const unsigned con = control(m, i);
            const bool rising = (after & kTxIn[i]) != 0;
            // TxI bits 1..0 select the TxIN edge: 01 rising, 10 falling, 11 any.
            const bool selected = in && (con & (rising ? 1 : 2));
            switch (mode(con)) {
            case kCounterMode:
                if (selected && (con & 0x40) && !(con & 4)) step(m, i, count_down(m, i));
                break;
            case kReloadMode:
                if (i != 1 && selected && !(con & 4)) {
                    load(m, 1, channels_[i].count);
                    set_ir(m, kGpt1Ic[i]);
                }
                break;
            case kCaptureMode:  // TxI.2 is irrelevant
                if (i != 1 && selected) {
                    channels_[i].count = value(m, 1);
                    set_ir(m, kGpt1Ic[i]);
                }
                break;
            case kIncremental: {
                // Table 10-6 selects the inputs, table 10-7 the direction from
                // the other input's level; TxUD inverts it.
                if (!(con & 0x40) || (con & 4)) break;
                const bool ud = (con & 0x80) != 0, ude = (con & 0x100) != 0;
                if (in && (con & 1)) {
                    const bool down = rising == level(m, kTxEudPort[i], kTxEud[i]);
                    step(m, i, ude ? down != ud : ud);
                }
                if (eud && (con & 2)) {
                    const bool down = ((after & kTxEud[i]) != 0) != level(m, kP3, kTxIn[i]);
                    step(m, i, ude ? down != ud : ud);
                }
                break;
            }
            default: update(m, i);  // the gate or the direction
            }
        }
    }

    void event(Machine& m, std::uint32_t i) override { update(m, i); }
};
}  // namespace

// ---- Ports -----------------------------------------------------------------

namespace {
// The CAPCOM channel on bit 'bit' of the port with data register 'data',
// or -1.
int capcom_channel(Addr data, int bit) {
    switch (data) {
    case 0xFFC0: return bit;                                  // P2: CC0IO..CC15IO
    case 0xFFD4: return bit < 8 ? 16 + bit : -1;              // P8: CC16IO..CC23IO
    case 0xFF06: return bit >= 4 && bit < 8 ? 20 + bit : -1;  // P1H.4..7: CC24IO..CC27IO
    case 0xFFD0: return bit >= 4 && bit < 8 ? 24 + bit : -1;  // P7.4..7: CC28IO..CC31IO
    default: return -1;
    }
}
}  // namespace

Ports::Ports(bool c166) {
    if (c166) {
        // Not modelled for the C166: its port registers stay plain storage.
        return;
    }
    ports_ = {
        {"P0L", 0xFF00, 0xF100, 0, 0x00FF},     {"P0H", 0xFF02, 0xF102, 0, 0x00FF},
        {"P1L", 0xFF04, 0xF104, 0, 0x00FF},     {"P1H", 0xFF06, 0xF106, 0, 0x00FF},
        {"P2", 0xFFC0, 0xFFC2, 0xF1C2, 0xFFFF}, {"P3", 0xFFC4, 0xFFC6, 0xF1C6, 0xBFFF},
        {"P4", 0xFFC8, 0xFFCA, 0xF1CA, 0x00FF}, {"P5", 0xFFA2, 0, 0, 0xFFFF},
        {"P6", 0xFFCC, 0xFFCE, 0xF1CE, 0x00FF}, {"P7", 0xFFD0, 0xFFD2, 0xF1D2, 0x00FF},
        {"P8", 0xFFD4, 0xFFD6, 0xF1D6, 0x00FF},
    };
    inputs_.assign(ports_.size(), 0);
}

int Ports::find(std::string_view name) const {
    for (std::size_t i = 0; i < ports_.size(); ++i) {
        const std::string_view n = ports_[i].name;
        if (n.size() != name.size()) continue;
        bool same = true;
        for (std::size_t k = 0; k < n.size(); ++k)
            if (std::toupper(static_cast<unsigned char>(name[k])) != n[k]) same = false;
        if (same) return static_cast<int>(i);
    }
    return -1;
}

std::uint16_t Ports::external(const Machine& m, int i) const {
    const Port& p = ports_[static_cast<std::size_t>(i)];
    const std::size_t k = static_cast<std::size_t>(i);
    std::uint16_t ext = static_cast<std::uint16_t>((inputs_[k] & connected_[k]) | (held_[k] & ~connected_[k]));
    if (p.data == P3) {
        // RXD0 (P3.11) is the serial line ASC0 receives: high when idle,
        // low while the host holds it low (Asc0::hold_low).
        if (const Asc0* asc = m.find_device<Asc0>())
            ext = static_cast<std::uint16_t>(asc->rxd_level(m) ? (ext | 0x800u) : (ext & ~0x800u));
    }
    return ext;
}

std::uint16_t Ports::read(const Machine& m, int i) const {
    const Port& p = ports_[static_cast<std::size_t>(i)];
    const std::uint16_t ext = external(m, i);
    if (!p.dir) return ext & p.mask;
    const std::uint16_t latch = m.sfr_get(p.data);
    const std::uint16_t odp = p.odp ? m.sfr_get(p.odp) : 0;
    // An open-drain output holding 1 does not drive the pin.
    const std::uint16_t driven = static_cast<std::uint16_t>(m.sfr_get(p.dir) & ~(odp & latch));
    return static_cast<std::uint16_t>(((latch & driven) | (ext & ~driven)) & p.mask);
}

std::uint16_t Ports::pins(const Machine& m, int i) const {
    const Port& p = ports_[static_cast<std::size_t>(i)];
    const std::uint16_t ext = external(m, i);
    if (!p.dir) return ext & p.mask;
    std::uint16_t out = m.sfr_get(p.data);
    if (p.data == P7) {
        if (const Pwm* pwm = m.find_device<Pwm>()) {
            const std::uint16_t pen = m.sfr_get(PWMCON1) & 0xF;
            for (int ch = 0; ch < 4; ++ch)
                if ((pen >> ch) & 1) out = static_cast<std::uint16_t>(out ^ (pwm->output(m, ch) ? 1u << ch : 0u));
        }
    }
    const std::uint16_t odp = p.odp ? m.sfr_get(p.odp) : 0;
    const std::uint16_t driven = static_cast<std::uint16_t>(m.sfr_get(p.dir) & ~(odp & out));
    // An open-drain pin driven low is low whatever the outside does.
    return static_cast<std::uint16_t>(((out & driven) | (ext & ~driven)) & p.mask);
}

void Ports::set_input(Machine& m, int i, std::uint16_t value, std::uint16_t mask) {
    const Port& p = ports_.at(static_cast<std::size_t>(i));
    const std::uint16_t before = pins(m, i);
    std::uint16_t& in = inputs_[static_cast<std::size_t>(i)];
    in = static_cast<std::uint16_t>(((in & ~mask) | (value & mask)) & p.mask);
    connected_[static_cast<std::size_t>(i)] |= static_cast<std::uint16_t>(mask & p.mask);
    changed(m, i, before, pins(m, i));
}

// The alternate input functions read the pin, so they see the latch of a
// pin configured as output as well as an external level: software can
// trigger them by writing the latch (C167CS User's Manual, 7.1).
void Ports::changed(Machine& m, int i, std::uint16_t before, std::uint16_t after) {
    if (before == after) return;
    const Port& p = ports_[static_cast<std::size_t>(i)];
    if (p.data == P3 || p.data == 0xFFA2) {
        if (auto* gpt = m.find_device<Gpt1>()) gpt->inputs(m, p.data, before, after);
    }
    if (p.data == P3) {
        if (auto* gpt = m.find_device<Gpt2>()) gpt->port3_change(m, before, after);
    }
    Capcom* cc = m.find_device<Capcom>();
    if (!cc) return;
    for (int bit = 0; bit < 16; ++bit) {
        if (!(((before ^ after) >> bit) & 1)) continue;
        const bool rising = (after >> bit) & 1;
        if (p.data == P3 && bit == 0) cc->count_edge(m, 0, rising);       // T0IN
        if (p.data == 0xFFC0 && bit == 15) cc->count_edge(m, 2, rising);  // T7IN
        const int ch = capcom_channel(p.data, bit);
        if (ch >= 0) cc->input_edge(m, ch, rising);
    }
}

void Ports::attach(Machine& m) {
    connected_.resize(ports_.size());
    held_.resize(ports_.size());
    for (std::size_t k = 0; k < ports_.size(); ++k) {
        const int i = static_cast<int>(k);
        const Port& p = ports_[k];
        SfrHook d;
        d.read = [this, i](Machine& mm, Addr, std::uint16_t) { return read(mm, i); };
        d.peek = [this, i](Machine& mm, Addr) { return read(mm, i); };
        // A write to the latch, direction or open-drain register can change
        // the level of a pin an input function listens to.
        const bool listened = p.data == P3 || capcom_channel(p.data, 4) >= 0;  // P2, P3, P8, P1H, P7
        auto notify = [this, i](Machine& mm, Addr a, std::uint16_t old, std::uint16_t v) {
            mm.sfr_set(a, old);
            const std::uint16_t before = pins(mm, i);
            mm.sfr_set(a, v);
            changed(mm, i, before, pins(mm, i));
        };
        if (listened && p.dir) d.write = notify;
        if (!p.dir) d.readonly_mask = 0xFFFF;
        m.set_hook(p.data, d);
        if (p.dir) {
            SfrHook dir;
            dir.write = [this, k, i, listened](Machine& mm, Addr a, std::uint16_t old, std::uint16_t v) {
                mm.sfr_set(a, old);
                const std::uint16_t before = pins(mm, i);
                mm.sfr_set(a, v);
                // Pins that stop being outputs keep the level they drove.
                const Port& q = ports_[k];
                const std::uint16_t latch = mm.sfr_get(q.data);
                const std::uint16_t odp = q.odp ? mm.sfr_get(q.odp) : 0;
                const std::uint16_t released = static_cast<std::uint16_t>(old & ~v & ~(odp & latch) & q.mask);
                held_[k] = static_cast<std::uint16_t>((held_[k] & ~released) | (latch & released));
                if (listened) changed(mm, i, before, pins(mm, i));
            };
            m.set_hook(p.dir, dir);
        }
        if (p.odp) {
            SfrHook odp;
            if (listened) odp.write = notify;
            m.set_hook(p.odp, odp);
        }
    }
    if (!ports_.empty()) m.set_hook(0xF1C4, SfrHook{});  // PICON: input thresholds, no effect here
}

void Ports::reset(bool power_on) {
    // The inputs are outside the chip; only the first power-on clears them.
    if (power_on && !inputs_initialised_) {
        std::fill(inputs_.begin(), inputs_.end(), 0);
        std::fill(connected_.begin(), connected_.end(), 0);
        inputs_initialised_ = true;
    }
    std::fill(held_.begin(), held_.end(), 0);
}

void Ports::save(StateWriter& w) const {
    for (std::uint16_t v : inputs_) w.put(v);
    for (std::uint16_t v : connected_) w.put(v);
    for (std::uint16_t v : held_) w.put(v);
}

void Ports::load(StateReader& r) {
    for (std::uint16_t& v : inputs_) r.get(v);
    for (std::uint16_t& v : connected_) r.get(v);
    for (std::uint16_t& v : held_) r.get(v);
}

void add_c167_peripherals(Board& b, bool c166) {
    auto asc = std::make_shared<Asc0>();
    b.devices.push_back(asc);
    b.devices.push_back(std::make_shared<Capcom>());
    b.devices.push_back(std::make_shared<Gpt2>());
    b.devices.push_back(std::make_shared<Adc>());
    b.devices.push_back(std::make_shared<Ssc>());
    if (!c166) {
        b.devices.push_back(std::make_shared<Pwm>());
        b.devices.push_back(std::make_shared<Ports>());
        b.devices.push_back(std::make_shared<Gpt1>());
    }
}

}  // namespace oc166::sim
