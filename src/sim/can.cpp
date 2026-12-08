// SPDX-License-Identifier: MIT
#include "sim/can.hpp"

#include <algorithm>

namespace oc166::sim {

namespace {

// Register offsets from the module base.
constexpr Addr kCsr = 0x00, kPcir = 0x02, kBtr = 0x04, kGms = 0x06, kUgml = 0x08, kUmlm = 0x0C;
// CSR bits.
constexpr std::uint16_t kInit = 1u << 0, kIe = 1u << 1, kSie = 1u << 2, kTxok = 1u << 11, kRxok = 1u << 12,
                        kLec = 7u << 8, kEwrn = 1u << 14, kBoff = 1u << 15;

enum : std::uint32_t { kTxDone = 1, kInput = 2 };

// Four bytes laid out as an arbitration register (UAR, LAR) or a long mask
// (UGML, LGML): ID28..21, ID20..13, ID12..5, ID4..0 in bits 7..3. A
// standard identifier is the top 11 of the 29 bits.
std::uint32_t id29(const std::uint8_t* p) {
    return (static_cast<std::uint32_t>(p[0]) << 21) | (static_cast<std::uint32_t>(p[1]) << 13) |
           (static_cast<std::uint32_t>(p[2]) << 5) | (static_cast<std::uint32_t>(p[3]) >> 3);
}

constexpr std::uint32_t kStdMask = 0x7FFu << 18;
constexpr std::uint32_t kExtMask = 0x1FFFFFFFu;

}  // namespace

Can* find_can(const Machine& m, int n) {
    const std::string want = "CAN" + std::to_string(n);
    for (const auto& d : m.devices())
        if (auto* c = dynamic_cast<Can*>(d.get()); c && c->name() == want) return c;
    return nullptr;
}

// ---- Registers -------------------------------------------------------------

bool Can::flag(int n, Field f) const {
    const std::uint16_t w = static_cast<std::uint16_t>(mem_[obj(n)] | (mem_[obj(n) + 1] << 8));
    return ((w >> f) & 3) == 2;
}

void Can::set_flag(int n, Field f, bool on) {
    std::uint8_t& b = mem_[obj(n) + (f >= 8 ? 1 : 0)];
    const int shift = f & 7;
    b = static_cast<std::uint8_t>((b & ~(3u << shift)) | ((on ? 2u : 1u) << shift));
}

std::uint32_t Can::object_id(int n) const { return id29(&mem_[obj(n) + 2]); }

std::uint32_t Can::mask(int n, bool ext) const {
    std::uint32_t m;
    if (ext) {
        m = id29(&mem_[kUgml]) & kExtMask;
    } else {
        const std::uint8_t g[4] = {mem_[kGms], mem_[kGms + 1], 0, 0};
        m = id29(g) & kStdMask;
    }
    if (n == 15) m &= id29(&mem_[kUmlm]) & (ext ? kExtMask : kStdMask);
    return m;
}

int Can::intid() const {
    if (status_irq_) return 1;
    if (flag(15, kIntpnd)) return 2;
    for (int n = 1; n <= 14; ++n)
        if (flag(n, kIntpnd)) return n + 2;
    return 0;
}

void Can::update_irq(Machine& m) {
    const int cur = intid();
    const bool line = (mem_[kCsr] & kIe) && cur != 0;
    // The module holds its request while INTID is not 0: a new source, or
    // the next one after the handler clears INTPND, requests again.
    if (line && (!last_line_ || cur != last_intid_)) m.request_interrupt(ic_);
    last_line_ = line;
    last_intid_ = cur;
}

std::uint8_t Can::peek8(Addr a) {
    const Addr o = a & 0xFF;
    if (o == kPcir) return static_cast<std::uint8_t>(intid());
    return mem_[o];
}

std::uint8_t Can::read8(Addr a) {
    const std::uint8_t v = peek8(a);
    // Reading the status byte ends a status change interrupt.
    if ((a & 0xFF) == kCsr + 1 && status_irq_) {
        status_irq_ = false;
        if (m_) update_irq(*m_);
    }
    return v;
}

void Can::write8(Addr a, std::uint8_t v) {
    const Addr o = a & 0xFF;
    if (o == kCsr + 1) {
        // EWRN and BOFF are the controller's; LEC, TXOK and RXOK the CPU
        // may change.
        const std::uint8_t ro = static_cast<std::uint8_t>((kEwrn | kBoff) >> 8);
        mem_[o] = static_cast<std::uint8_t>((mem_[o] & ro) | (v & ~ro));
    } else if (o == kPcir) {
        // INTID is read-only.
    } else if (o >= 0x10 && (o & 0x0F) <= 1) {
        // MCR: each two-bit field is set by 10, reset by 01 and left
        // alone by 11 (and 00).
        std::uint8_t b = mem_[o];
        for (int shift = 0; shift < 8; shift += 2) {
            const int f = (v >> shift) & 3;
            if (f == 1 || f == 2) b = static_cast<std::uint8_t>((b & ~(3u << shift)) | (static_cast<unsigned>(f) << shift));
        }
        mem_[o] = b;
    } else {
        mem_[o] = v;
    }
    if (!m_) return;
    try_start_tx(*m_);
    update_irq(*m_);
}

// ---- Timing ----------------------------------------------------------------

std::uint64_t Can::bit_cycles(const Machine& m) const {
    (void)m;
    const std::uint16_t btr = static_cast<std::uint16_t>(mem_[kBtr] | (mem_[kBtr + 1] << 8));
    const std::uint64_t brp = (btr & 0x3F) + 1u;
    const std::uint64_t tseg1 = (btr >> 8) & 0x0F, tseg2 = (btr >> 12) & 0x07;
    // A time quantum is 2 (BRP + 1) CPU clocks, 8 times that with DIV8X;
    // a bit is the sync segment and TSEG1 + 1 and TSEG2 + 1 quanta.
    const std::uint64_t tq = 2u * brp * ((btr & 0x8000) ? 8u : 1u);
    return tq * (tseg1 + tseg2 + 3u);
}

std::uint32_t Can::bitrate(const Machine& m) const {
    return static_cast<std::uint32_t>(m.board().clock_hz / bit_cycles(m));
}

std::uint64_t Can::frame_cycles(const Machine& m, const CanFrame& f) const {
    // SOF, arbitration, control, data, CRC, ACK and EOF, and the
    // intermission; no stuff bits.
    const std::uint64_t data = f.remote ? 0 : 8u * std::min<std::uint8_t>(f.dlc, 8);
    return bit_cycles(m) * ((f.extended ? 67u : 47u) + data);
}

// ---- Transmission ----------------------------------------------------------

void Can::try_start_tx(Machine& m) {
    if (tx_busy_ || (mem_[kCsr] & kInit)) return;
    for (int n = 1; n <= 14; ++n) {
        if (!flag(n, kMsgval) || !flag(n, kTxrq)) continue;
        const bool tx = object_tx(n);
        if (tx && flag(n, kMsglst)) continue;  // CPUUPD: the CPU is updating it
        CanFrame f;
        f.extended = object_ext(n);
        f.id = f.extended ? object_id(n) & kExtMask : (object_id(n) >> 18) & 0x7FF;
        f.remote = !tx;
        f.dlc = static_cast<std::uint8_t>(mem_[obj(n) + 6] >> 4);
        if (tx)
            for (int i = 0; i < 8; ++i) f.data[static_cast<std::size_t>(i)] = i < f.dlc ? mem_[obj(n) + 7 + static_cast<Addr>(i)] : 0;
        tx_busy_ = true;
        tx_obj_ = n;
        tx_frame_ = f;
        m.schedule(*this, frame_cycles(m, f), kTxDone);
        return;
    }
}

std::vector<CanFrame> Can::take_output() {
    std::vector<CanFrame> v(out_.begin() + static_cast<std::ptrdiff_t>(out_taken_), out_.end());
    out_taken_ = out_.size();
    return v;
}

// ---- Reception -------------------------------------------------------------

void Can::deliver(Machine& m, const CanFrame& f) {
    if (mem_[kCsr] & kInit) {
        ++unmatched_;
        return;
    }
    const std::uint32_t fid = f.extended ? f.id & kExtMask : (f.id & 0x7FF) << 18;
    auto matches = [&](int n) {
        return flag(n, kMsgval) && object_ext(n) == f.extended && ((object_id(n) ^ fid) & mask(n, f.extended)) == 0;
    };
    if (f.remote) {
        // A remote frame asks a transmit object with this identifier to
        // send its data.
        bool any = false;
        for (int n = 1; n <= 14; ++n) {
            if (!object_tx(n) || !matches(n)) continue;
            set_flag(n, kRmtpnd, true);
            set_flag(n, kTxrq, true);
            any = true;
        }
        if (!any) ++unmatched_;
    } else {
        int hit = 0;
        for (int n = 1; n <= 15 && !hit; ++n)
            if (!object_tx(n) && matches(n)) hit = n;
        if (!hit) {
            ++unmatched_;
        } else {
            const Addr o = obj(hit);
            // The object takes the identifier it received.
            if (f.extended) {
                mem_[o + 2] = static_cast<std::uint8_t>(fid >> 21);
                mem_[o + 3] = static_cast<std::uint8_t>(fid >> 13);
                mem_[o + 4] = static_cast<std::uint8_t>(fid >> 5);
                mem_[o + 5] = static_cast<std::uint8_t>(((fid << 3) & 0xF8) | (mem_[o + 5] & 0x07));
            } else {
                const std::uint32_t s = f.id & 0x7FF;
                mem_[o + 2] = static_cast<std::uint8_t>(s >> 3);
                mem_[o + 3] = static_cast<std::uint8_t>(((s & 7) << 5) | (mem_[o + 3] & 0x1F));
            }
            mem_[o + 6] = static_cast<std::uint8_t>((f.dlc << 4) | (mem_[o + 6] & 0x0F));
            for (std::uint8_t i = 0; i < std::min<std::uint8_t>(f.dlc, 8); ++i) mem_[o + 7 + i] = f.data[i];
            if (flag(hit, kNewdat)) set_flag(hit, kMsglst, true);
            set_flag(hit, kNewdat, true);
            if (flag(hit, kRxie)) set_flag(hit, kIntpnd, true);
        }
    }
    // The frame was received without error, whether or not an object took
    // it.
    mem_[kCsr + 1] = static_cast<std::uint8_t>((mem_[kCsr + 1] & ~(kLec >> 8)) | (kRxok >> 8));
    if (mem_[kCsr] & kSie) status_irq_ = true;
    try_start_tx(m);
    update_irq(m);
}

void Can::schedule_input(Machine& m, std::size_t index) {
    const std::uint64_t now = m.cycles();
    const std::uint64_t at = log_[index].cycle;
    m.schedule(*this, at > now ? at - now : 0, kInput | static_cast<std::uint32_t>(index << 4));
}

void Can::receive(Machine& m, const CanFrame& f) {
    // Input logged for times after now belongs to a timeline left by going
    // back: drop it, with its scheduled arrivals.
    const std::uint64_t now = m.cycles();
    bool dropped = false;
    while (!log_.empty() && log_.back().cycle > now) {
        m.cancel(*this, kInput | static_cast<std::uint32_t>((log_.size() - 1) << 4));
        log_.pop_back();
        dropped = true;
    }
    if (dropped || last_out_cycle_ > now) last_out_cycle_ = now;
    log_.push_back({now, f});
    schedule_input(m, log_.size() - 1);
    inputs_seen_ = log_.size();
}

void Can::event(Machine& m, std::uint32_t tag) {
    switch (tag & 0xF) {
    case kTxDone: {
        tx_busy_ = false;
        const std::uint64_t now = m.cycles();
        if (!any_out_ || now > last_out_cycle_) {
            out_.push_back(tx_frame_);
            last_out_cycle_ = now;
            any_out_ = true;
        }
        const int n = tx_obj_;
        set_flag(n, kTxrq, false);
        if (object_tx(n)) {
            set_flag(n, kNewdat, false);
            set_flag(n, kRmtpnd, false);
            if (flag(n, kTxie)) set_flag(n, kIntpnd, true);
        }
        mem_[kCsr + 1] = static_cast<std::uint8_t>((mem_[kCsr + 1] & ~(kLec >> 8)) | (kTxok >> 8));
        if (mem_[kCsr] & kSie) status_irq_ = true;
        try_start_tx(m);
        update_irq(m);
        break;
    }
    case kInput: {
        const std::size_t i = tag >> 4;
        if (i < log_.size()) deliver(m, log_[i].frame);
        break;
    }
    }
}

// ---- Reset and snapshots ---------------------------------------------------

void Can::reset(bool power_on) {
    if (power_on) {
        mem_.fill(0);
        // Message objects come up invalid with every flag reset.
        for (int n = 1; n <= 15; ++n) mem_[obj(n)] = mem_[obj(n) + 1] = 0x55;
        log_.clear();
        any_out_ = false;
        last_out_cycle_ = 0;
        unmatched_ = 0;
    } else if (m_) {
        // The machine's events were cleared: frames logged as arriving
        // after this reset still arrive.
        for (std::size_t i = 0; i < log_.size(); ++i)
            if (log_[i].cycle >= m_->cycles()) schedule_input(*m_, i);
    }
    // The controller starts in initialisation, with the status clear.
    mem_[kCsr] = kInit;
    mem_[kCsr + 1] = 0;
    status_irq_ = tx_busy_ = last_line_ = false;
    last_intid_ = 0;
    tx_obj_ = 0;
    inputs_seen_ = log_.size();
}

void Can::save(StateWriter& w) const {
    w.put(mem_);
    w.put(status_irq_);
    w.put(tx_busy_);
    w.put(tx_obj_);
    w.put(tx_frame_);
    w.put(last_intid_);
    w.put(last_line_);
    w.put(unmatched_);
    w.put(inputs_seen_);
}

void Can::load(StateReader& r) {
    r.get(mem_);
    r.get(status_irq_);
    r.get(tx_busy_);
    r.get(tx_obj_);
    r.get(tx_frame_);
    r.get(last_intid_);
    r.get(last_line_);
    r.get(unmatched_);
    r.get(inputs_seen_);
}

void Can::after_load(Machine& m, bool replay) {
    if (!replay) {
        while (log_.size() > inputs_seen_) log_.pop_back();
        while (!log_.empty() && log_.back().cycle > m.cycles()) log_.pop_back();
        inputs_seen_ = log_.size();
        last_out_cycle_ = m.cycles();
        any_out_ = false;
        return;
    }
    for (std::size_t i = static_cast<std::size_t>(inputs_seen_); i < log_.size(); ++i) schedule_input(m, i);
    inputs_seen_ = log_.size();
}

}  // namespace oc166::sim
