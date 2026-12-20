// SPDX-License-Identifier: MIT
// Instruction semantics of the C166/C167 core, following the Infineon
// "C166 Family Instruction Set Manual". Decoding uses the shared instruction
// table (disasm.cpp); this file gives each mnemonic its effect.
//
// Cycle counts are approximate: 2 states per instruction word, 2 more for a
// taken branch, call or return, 10 for a multiply and 20 for a divide. Bus
// wait states are not modelled unless Machine::bus_timing is set: then
// external data accesses and wait states of external code fetches add their
// bus states (machine.cpp, charge_bus / fetch_extra_states).
#include "sim/machine.hpp"

#include "isa/isa.hpp"

#include <algorithm>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <array>

namespace oc166::sim {

namespace {

using isa::Cls;

enum class Op : std::uint8_t {
    Add, Addc, Sub, Subc, Cmp, Xor, And, Or,
    Cmpi1, Cmpi2, Cmpd1, Cmpd2,
    Mul, Mulu, Prior, Div, Divu, Divl, Divlu, Neg, Cpl,
    Rol, Ror, Shl, Shr, Ashr,
    Bclr, Bset, Bmov, Bmovn, Band, Bor, Bxor, Bcmp, Bfldl, Bfldh,
    Mov, Movbz, Movbs,
    Jmpa, Jmpi, Jmpr, Jmps, Jb, Jnb, Jbc, Jnbs, Calla, Calli, Callr, Calls, Pcall, Trap,
    Ret, Rets, Reti, Retp, Push, Pop, Scxt,
    Nop, Srst, Idle, Pwrdn, Srvwdt, Diswdt, Einit,
    Atomic, Extr, Extp, Extpr, Exts, Extsr,
    Invalid,
};

struct OpInfo {
    Op op = Op::Invalid;
    bool byte = false;  // operates on bytes
};

const std::vector<OpInfo>& op_table() {
    static const std::vector<OpInfo> table = [] {
        static const std::unordered_map<std::string_view, OpInfo> by_name = {
            {"ADD", {Op::Add}},     {"ADDC", {Op::Addc}},   {"SUB", {Op::Sub}},      {"SUBC", {Op::Subc}},
            {"CMP", {Op::Cmp}},     {"XOR", {Op::Xor}},     {"AND", {Op::And}},      {"OR", {Op::Or}},
            {"ADDB", {Op::Add, true}}, {"ADDCB", {Op::Addc, true}}, {"SUBB", {Op::Sub, true}},
            {"SUBCB", {Op::Subc, true}}, {"CMPB", {Op::Cmp, true}}, {"XORB", {Op::Xor, true}},
            {"ANDB", {Op::And, true}}, {"ORB", {Op::Or, true}},
            {"CMPI1", {Op::Cmpi1}}, {"CMPI2", {Op::Cmpi2}}, {"CMPD1", {Op::Cmpd1}},  {"CMPD2", {Op::Cmpd2}},
            {"MUL", {Op::Mul}},     {"MULU", {Op::Mulu}},   {"PRIOR", {Op::Prior}},  {"DIV", {Op::Div}},
            {"DIVU", {Op::Divu}},   {"DIVL", {Op::Divl}},   {"DIVLU", {Op::Divlu}},  {"NEG", {Op::Neg}},
            {"CPL", {Op::Cpl}},     {"NEGB", {Op::Neg, true}}, {"CPLB", {Op::Cpl, true}},
            {"ROL", {Op::Rol}},     {"ROR", {Op::Ror}},     {"SHL", {Op::Shl}},      {"SHR", {Op::Shr}},
            {"ASHR", {Op::Ashr}},
            {"BCLR", {Op::Bclr}},   {"BSET", {Op::Bset}},   {"BMOV", {Op::Bmov}},    {"BMOVN", {Op::Bmovn}},
            {"BAND", {Op::Band}},   {"BOR", {Op::Bor}},     {"BXOR", {Op::Bxor}},    {"BCMP", {Op::Bcmp}},
            {"BFLDL", {Op::Bfldl}}, {"BFLDH", {Op::Bfldh}},
            {"MOV", {Op::Mov}},     {"MOVB", {Op::Mov, true}}, {"MOVBZ", {Op::Movbz}}, {"MOVBS", {Op::Movbs}},
            {"JMPA", {Op::Jmpa}},   {"JMPI", {Op::Jmpi}},   {"JMPR", {Op::Jmpr}},    {"JMPS", {Op::Jmps}},
            {"JB", {Op::Jb}},       {"JNB", {Op::Jnb}},     {"JBC", {Op::Jbc}},      {"JNBS", {Op::Jnbs}},
            {"CALLA", {Op::Calla}}, {"CALLI", {Op::Calli}}, {"CALLR", {Op::Callr}},  {"CALLS", {Op::Calls}},
            {"PCALL", {Op::Pcall}}, {"TRAP", {Op::Trap}},
            {"RET", {Op::Ret}},     {"RETS", {Op::Rets}},   {"RETI", {Op::Reti}},    {"RETP", {Op::Retp}},
            {"PUSH", {Op::Push}},   {"POP", {Op::Pop}},     {"SCXT", {Op::Scxt}},
            {"NOP", {Op::Nop}},     {"SRST", {Op::Srst}},   {"IDLE", {Op::Idle}},    {"PWRDN", {Op::Pwrdn}},
            {"SRVWDT", {Op::Srvwdt}}, {"DISWDT", {Op::Diswdt}}, {"EINIT", {Op::Einit}},
            {"ATOMIC", {Op::Atomic}}, {"EXTR", {Op::Extr}}, {"EXTP", {Op::Extp}},    {"EXTPR", {Op::Extpr}},
            {"EXTS", {Op::Exts}},   {"EXTSR", {Op::Extsr}},
        };
        std::vector<OpInfo> t;
        for (const auto& f : isa::all_forms()) {
            auto it = by_name.find(f.mnemonic);
            t.push_back(it == by_name.end() ? OpInfo{} : it->second);
        }
        return t;
    }();
    return table;
}

constexpr std::uint16_t N = 1, C = 2, V = 4, Z = 8, E = 16;
constexpr std::uint16_t kFlags = N | C | V | Z | E;

// TFR bits raised by instructions.
constexpr std::uint16_t kUndopc = 1u << 7, kPrtflt = 1u << 3, kIllopa = 1u << 2, kIllina = 1u << 1;

// Aborts the current instruction with a class B hardware trap.
struct TrapAbort {
    std::uint16_t bit;
};


// ---- Results and flags, shared by Exec and the fast path ------------------

inline std::uint16_t nz_of(std::uint32_t r, bool b) {
    const std::uint32_t mask = b ? 0xFF : 0xFFFF, sign = b ? 0x80 : 0x8000;
    std::uint16_t f = 0;
    if ((r & mask) == 0) f |= Z;
    if (r & sign) f |= N;
    return f;
}
inline std::uint16_t e_flag(std::uint32_t v, bool b) {
    return (v & (b ? 0xFF : 0xFFFF)) == (b ? 0x80u : 0x8000u) ? E : 0;
}

inline bool cond_of(int cc, std::uint16_t p) {
    const bool n = p & N, c = p & C, v = p & V, z = p & Z, e = p & E;
    switch (cc & 15) {
    case 0x0: return true;
    case 0x1: return !z && !e;
    case 0x2: return z;
    case 0x3: return !z;
    case 0x4: return v;
    case 0x5: return !v;
    case 0x6: return n;
    case 0x7: return !n;
    case 0x8: return c;
    case 0x9: return !c;
    case 0xA: return !(z || (n != v));
    case 0xB: return z || (n != v);
    case 0xC: return n != v;
    case 0xD: return n == v;
    case 0xE: return !(z || c);
    case 0xF: return z || c;
    }
    return false;
}

// ADD..CMP of the operation width: the result, and in 'f' the flags (all of
// kFlags); 'psw' is the PSW before the instruction (ADDC/SUBC use C and Z).
inline std::uint16_t alu_of(Op op, std::uint32_t a, std::uint32_t s, bool b, std::uint16_t psw, std::uint16_t& f) {
    const std::uint32_t mask = b ? 0xFF : 0xFFFF, sign = b ? 0x80 : 0x8000;
    std::uint32_t r = 0;
    f = e_flag(s, b);
    switch (op) {
    case Op::Add:
    case Op::Addc: {
        const std::uint32_t cin = op == Op::Addc && (psw & C) ? 1 : 0;
        r = a + s + cin;
        if (r > mask) f |= C;
        if ((~(a ^ s) & (a ^ r)) & sign) f |= V;
        break;
    }
    case Op::Sub:
    case Op::Subc:
    case Op::Cmp: {
        const std::uint32_t bin = op == Op::Subc && (psw & C) ? 1 : 0;
        r = a - s - bin;
        if (a < s + bin) f |= C;
        if (((a ^ s) & (a ^ r)) & sign) f |= V;
        break;
    }
    case Op::And: r = a & s; break;
    case Op::Or: r = a | s; break;
    case Op::Xor: r = a ^ s; break;
    default: break;
    }
    f |= nz_of(r, b);
    if ((op == Op::Addc || op == Op::Subc) && !(psw & Z)) f &= static_cast<std::uint16_t>(~Z);
    return static_cast<std::uint16_t>(r & mask);
}

// SHL..ROR of a word by n (0..15): the result, and the flags in 'f'.
inline std::uint16_t shift_of(Op op, std::uint32_t a, int n, std::uint16_t& f) {
    std::uint32_t r = a;
    f = 0;
    if (n > 0) {
        switch (op) {
        case Op::Shl:
            r = a << n;
            if ((a >> (16 - n)) & 1) f |= C;
            break;
        case Op::Rol:
            r = (a << n) | (a >> (16 - n));
            if ((a >> (16 - n)) & 1) f |= C;
            break;
        case Op::Shr:
        case Op::Ashr:
        case Op::Ror:
            if (op == Op::Shr) r = a >> n;
            if (op == Op::Ashr) r = static_cast<std::uint32_t>(static_cast<std::int16_t>(a) >> n);
            if (op == Op::Ror) r = (a >> n) | (a << (16 - n));
            if ((a >> (n - 1)) & 1) f |= C;
            if (n > 1 && (a & ((1u << (n - 1)) - 1))) f |= V;
            break;
        default: break;
        }
    }
    f |= nz_of(r, false);
    return static_cast<std::uint16_t>(r);
}

}  // namespace

// The execution of one instruction.
struct Exec {
    Machine& m;
    const dis::Insn& in;
    bool byte;
    Op code;
    std::uint16_t next_ip;
    int extra_cycles = 0;
    // Post-increments to apply after the operands are accessed.
    struct PostInc {
        int reg;
        int by;
    };
    PostInc post[2] = {};
    int npost = 0;
    // The flag update, applied when the instruction completes unless it
    // wrote PSW itself: the explicit write takes precedence.
    std::uint16_t flags_set = 0;
    std::uint16_t flags_mask = 0;
    bool psw_written = false;

    // An operand location: a memory address or an immediate.
    struct Loc {
        bool imm = false;
        Addr addr = 0;
        std::uint16_t value = 0;
        bool gpr = false;  // a GPR, so word alignment is not checked
    };

    std::uint16_t cp() const { return m.sfr_get(reg::CP); }
    Addr gpr_addr(int n, bool b) const { return static_cast<Addr>(cp() + (b ? n : 2 * n)) & 0xFFFF; }
    std::uint16_t rw(int n) { return m.read16(gpr_addr(n, false)); }
    void set_rw(int n, std::uint16_t v) { m.write16(gpr_addr(n, false), v); }

    Loc reg_loc(std::uint8_t r, bool b) const {
        Loc l;
        if (r >= 0xF0) {
            l.addr = gpr_addr(r & 0xF, b);
            l.gpr = true;
        } else {
            l.addr = dis::reg_address(r, m.ext_.esfr);
        }
        return l;
    }
    Loc bitoff_loc(std::uint8_t q) const {
        Loc l;
        if (q >= 0xF0) {
            l.addr = gpr_addr(q & 0xF, false);
            l.gpr = true;
        } else {
            l.addr = dis::bitoff_address(q, m.ext_.esfr);
        }
        return l;
    }
    Loc indirect(std::uint16_t a) const {
        Loc l;
        l.addr = m.data_address(a);
        return l;
    }

    // Resolves an operand; 'b' is its width (byte or word). Pre-decrements
    // happen now; post-increments are queued.
    [[gnu::always_inline]] Loc loc(const dis::Operand& op, bool b) {
        const int step = b ? 1 : 2;
        switch (op.cls) {
        case Cls::Rw: return reg_loc(static_cast<std::uint8_t>(0xF0 | op.value), false);
        case Cls::Rb: {
            Loc l;
            l.addr = gpr_addr(op.value, true);
            l.gpr = true;
            return l;
        }
        case Cls::Ind:
        case Cls::IndI: return indirect(rw(op.value));
        case Cls::PostInc:
        case Cls::PostIncI: {
            Loc l = indirect(rw(op.value));
            post[npost++] = {op.value, step};
            return l;
        }
        case Cls::PreDec: {
            const std::uint16_t a = static_cast<std::uint16_t>(rw(op.value) - step);
            set_rw(op.value, a);
            return indirect(a);
        }
        case Cls::IndDisp:
            return indirect(static_cast<std::uint16_t>(rw(op.aux) + static_cast<std::uint16_t>(op.value)));
        case Cls::Reg: return reg_loc(static_cast<std::uint8_t>(op.value), false);
        case Cls::RegB: return reg_loc(static_cast<std::uint8_t>(op.value), true);
        case Cls::Mem: return indirect(static_cast<std::uint16_t>(op.value));
        case Cls::BitOff:
        case Cls::BitAddr: return bitoff_loc(static_cast<std::uint8_t>(op.value));
        default: {
            Loc l;
            l.imm = true;
            l.value = static_cast<std::uint16_t>(op.value);
            return l;
        }
        }
    }

    std::uint16_t read(const Loc& l, bool b) {
        if (l.imm) return b ? static_cast<std::uint16_t>(l.value & 0xFF) : l.value;
        if (b) return m.read8(l.addr);
        if ((l.addr & 1) && !l.gpr) throw TrapAbort{kIllopa};
        return m.read16(l.addr);
    }
    void write(const Loc& l, bool b, std::uint16_t v) {
        if (l.imm) return;
        if (!l.gpr && (l.addr & 0xFFFFFE) == reg::PSW) psw_written = true;
        if (b) return m.write8(l.addr, static_cast<std::uint8_t>(v));
        if ((l.addr & 1) && !l.gpr) throw TrapAbort{kIllopa};
        m.write16(l.addr, v);
    }
    void finish_post() {
        for (int i = 0; i < npost; ++i)
            set_rw(post[i].reg, static_cast<std::uint16_t>(rw(post[i].reg) + post[i].by));
        npost = 0;
    }

    void flags(std::uint16_t set, std::uint16_t mask) {
        flags_set = static_cast<std::uint16_t>((flags_set & ~mask) | (set & mask));
        flags_mask |= mask;
    }
    void commit_flags() {
        if (psw_written || !flags_mask) return;
        const std::uint16_t p = m.psw();
        const std::uint16_t v = static_cast<std::uint16_t>((p & ~flags_mask) | (flags_set & flags_mask));
        m.sfr_set(reg::PSW, v);
        // Flag updates are not bus accesses, but watchpoints on PSW bits
        // must see them.
        if (v != p && m.on_access) m.on_access({AccessKind::Write, reg::PSW, 2, v, p});
    }
    bool flag(std::uint16_t f) const { return m.psw() & f; }

    bool cond(int cc) const { return cond_of(cc, m.psw()); }

    // Flag results for a value of the operation width.
    std::uint16_t nz(std::uint32_t r, bool b) const { return nz_of(r, b); }
    std::uint16_t e_of(std::uint32_t v, bool b) const { return e_flag(v, b); }

    // Arithmetic with flags; returns the result.
    std::uint16_t arith(Op op, std::uint32_t a, std::uint32_t s, bool b) {
        std::uint16_t f;
        const std::uint16_t r = alu_of(op, a, s, b, m.psw(), f);
        flags(f, kFlags);
        return r;
    }

    void jump(std::uint16_t ip) {
        next_ip = ip;
        extra_cycles += 2;
    }
    std::uint16_t rel_target(const dis::Operand& op) const {
        return static_cast<std::uint16_t>(next_ip + 2 * op.value);
    }

    bool get_bit(const dis::Operand& op, Loc& l) {
        l = loc(op, false);
        return (read(l, false) >> op.aux) & 1;
    }
    void put_bit(const Loc& l, int bit, bool v) {
        std::uint16_t w = read(l, false);
        w = static_cast<std::uint16_t>(v ? (w | (1u << bit)) : (w & ~(1u << bit)));
        write(l, false, w);
    }

    void run();
};

[[gnu::flatten]] void Exec::run() {
    const dis::Operand* o = in.ops;
    switch (code) {
    case Op::Add:
    case Op::Addc:
    case Op::Sub:
    case Op::Subc:
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::Cmp: {
        Loc src = loc(o[1], byte);
        const std::uint16_t s = read(src, byte);
        Loc dst = loc(o[0], byte);
        const std::uint16_t a = read(dst, byte);
        const std::uint16_t r = arith(code, a, s, byte);
        if (code != Op::Cmp) write(dst, byte, r);
        finish_post();
        break;
    }
    case Op::Cmpi1:
    case Op::Cmpi2:
    case Op::Cmpd1:
    case Op::Cmpd2: {
        Loc src = loc(o[1], false);
        const std::uint16_t s = read(src, false);
        const std::uint16_t a = rw(o[0].value);
        arith(Op::Cmp, a, s, false);
        const int d = code == Op::Cmpi1 ? 1 : code == Op::Cmpi2 ? 2 : code == Op::Cmpd1 ? -1 : -2;
        set_rw(o[0].value, static_cast<std::uint16_t>(a + d));
        break;
    }
    case Op::Mul:
    case Op::Mulu: {
        const std::uint16_t a = rw(o[0].value), b = rw(o[1].value);
        std::uint32_t r;
        bool overflow;
        if (code == Op::Mul) {
            const std::int32_t sr = static_cast<std::int16_t>(a) * static_cast<std::int32_t>(static_cast<std::int16_t>(b));
            r = static_cast<std::uint32_t>(sr);
            overflow = sr < -32768 || sr > 32767;
        } else {
            r = static_cast<std::uint32_t>(a) * b;
            overflow = r > 0xFFFF;
        }
        m.sfr_set(reg::MDH, static_cast<std::uint16_t>(r >> 16));
        m.sfr_set(reg::MDL, static_cast<std::uint16_t>(r));
        m.sfr_set(reg::MDC, static_cast<std::uint16_t>(m.sfr_get(reg::MDC) | 0x10));
        std::uint16_t f = 0;
        if (r == 0) f |= Z;
        if (r & 0x80000000u) f |= N;
        if (overflow) f |= V;
        flags(f, kFlags);
        extra_cycles += 8;
        break;
    }
    case Op::Div:
    case Op::Divu:
    case Op::Divl:
    case Op::Divlu: {
        const std::uint16_t d = rw(o[0].value);
        const std::uint16_t mdl = m.sfr_get(reg::MDL), mdh = m.sfr_get(reg::MDH);
        bool overflow = d == 0;
        std::uint32_t q = 0, rem = 0;
        if (!overflow) {
            switch (code) {
            case Op::Div: {
                const std::int32_t n = static_cast<std::int16_t>(mdl), dv = static_cast<std::int16_t>(d);
                const std::int32_t sq = n / dv;
                overflow = sq > 32767 || sq < -32768;
                q = static_cast<std::uint32_t>(sq);
                rem = static_cast<std::uint32_t>(n % dv);
                break;
            }
            case Op::Divu:
                q = mdl / d;
                rem = mdl % d;
                break;
            case Op::Divl: {
                const std::int64_t n = static_cast<std::int32_t>((static_cast<std::uint32_t>(mdh) << 16) | mdl);
                const std::int64_t dv = static_cast<std::int16_t>(d);
                const std::int64_t sq = n / dv;
                overflow = sq > 32767 || sq < -32768;
                q = static_cast<std::uint32_t>(sq);
                rem = static_cast<std::uint32_t>(n % dv);
                break;
            }
            default: {
                const std::uint32_t n = (static_cast<std::uint32_t>(mdh) << 16) | mdl;
                q = n / d;
                rem = n % d;
                overflow = q > 0xFFFF;
                break;
            }
            }
        }
        std::uint16_t f = 0;
        if (overflow) {
            f |= V;
        } else {
            m.sfr_set(reg::MDL, static_cast<std::uint16_t>(q));
            m.sfr_set(reg::MDH, static_cast<std::uint16_t>(rem));
            f |= nz(q, false);
        }
        m.sfr_set(reg::MDC, static_cast<std::uint16_t>(m.sfr_get(reg::MDC) | 0x10));
        flags(f, kFlags);
        extra_cycles += 18;
        break;
    }
    case Op::Prior: {
        std::uint16_t v = rw(o[1].value);
        std::uint16_t count = 0;
        if (v != 0)
            while (!(v & 0x8000)) {
                v = static_cast<std::uint16_t>(v << 1);
                ++count;
            }
        set_rw(o[0].value, count);
        flags(rw(o[1].value) == 0 ? Z : 0, kFlags);
        break;
    }
    case Op::Neg: {
        Loc l = loc(o[0], byte);
        const std::uint16_t a = read(l, byte);
        const std::uint16_t r = arith(Op::Sub, 0, a, byte);
        write(l, byte, r);
        break;
    }
    case Op::Cpl: {
        Loc l = loc(o[0], byte);
        const std::uint16_t a = read(l, byte);
        const std::uint16_t r = static_cast<std::uint16_t>(~a & (byte ? 0xFF : 0xFFFF));
        flags(static_cast<std::uint16_t>(nz(r, byte) | e_of(a, byte)), kFlags);
        write(l, byte, r);
        break;
    }
    case Op::Rol:
    case Op::Ror:
    case Op::Shl:
    case Op::Shr:
    case Op::Ashr: {
        const int n = (o[1].cls == Cls::Rw ? rw(o[1].value) : static_cast<std::uint16_t>(o[1].value)) & 15;
        const std::uint32_t a = rw(o[0].value);
        std::uint16_t f;
        const std::uint16_t r = shift_of(code, a, n, f);
        flags(f, kFlags);
        set_rw(o[0].value, r);
        break;
    }
    case Op::Bclr:
    case Op::Bset: {
        Loc l;
        const bool old = get_bit(o[0], l);
        flags(static_cast<std::uint16_t>(old ? N : Z), kFlags);
        put_bit(l, o[0].aux, code == Op::Bset);
        break;
    }
    case Op::Bmov:
    case Op::Bmovn: {
        Loc sl, dl;
        const bool s = get_bit(o[1], sl);
        dl = loc(o[0], false);
        flags(static_cast<std::uint16_t>(s ? N : Z), kFlags);
        put_bit(dl, o[0].aux, code == Op::Bmov ? s : !s);
        break;
    }
    case Op::Band:
    case Op::Bor:
    case Op::Bxor:
    case Op::Bcmp: {
        Loc sl, dl;
        const bool s = get_bit(o[1], sl);
        const bool d = get_bit(o[0], dl);
        std::uint16_t f = 0;
        if (!(d || s)) f |= Z;
        if (d || s) f |= V;
        if (d && s) f |= C;
        if (d != s) f |= N;
        flags(f, kFlags);
        if (code == Op::Band) put_bit(dl, o[0].aux, d && s);
        if (code == Op::Bor) put_bit(dl, o[0].aux, d || s);
        if (code == Op::Bxor) put_bit(dl, o[0].aux, d != s);
        break;
    }
    case Op::Bfldl:
    case Op::Bfldh: {
        Loc l = loc(o[0], false);
        std::uint16_t w = read(l, false);
        const int shift = code == Op::Bfldh ? 8 : 0;
        const std::uint16_t mask = static_cast<std::uint16_t>((o[1].value & 0xFF) << shift);
        const std::uint16_t data = static_cast<std::uint16_t>((o[2].value & 0xFF) << shift);
        w = static_cast<std::uint16_t>((w & ~mask) | (data & mask));
        flags(nz(w, false), kFlags);
        write(l, false, w);
        break;
    }
    case Op::Mov: {
        Loc src = loc(o[1], byte);
        const std::uint16_t s = read(src, byte);
        Loc dst = loc(o[0], byte);
        flags(static_cast<std::uint16_t>(nz(s, byte) | e_of(s, byte)), N | Z | E);
        write(dst, byte, s);
        finish_post();
        break;
    }
    case Op::Movbz:
    case Op::Movbs: {
        Loc src = loc(o[1], true);
        const std::uint8_t s = static_cast<std::uint8_t>(read(src, true));
        const std::uint16_t r = code == Op::Movbz ? s : static_cast<std::uint16_t>(static_cast<std::int8_t>(s));
        Loc dst = loc(o[0], false);
        std::uint16_t f = s == 0 ? Z : 0;
        if (s == 0x80) f |= E;
        if (code == Op::Movbs && (s & 0x80)) f |= N;
        flags(f, N | Z | E);
        write(dst, false, r);
        break;
    }
    case Op::Jmpa:
        if (cond(o[0].value)) jump(static_cast<std::uint16_t>(o[1].value));
        break;
    case Op::Jmpi:
        if (cond(o[0].value)) jump(rw(o[1].value));
        break;
    case Op::Jmpr:
        if (in.nops == 1)
            jump(rel_target(o[0]));
        else if (cond(o[0].value))
            jump(rel_target(o[1]));
        break;
    case Op::Jmps:
        m.set_csp(static_cast<std::uint16_t>(o[0].value));
        jump(static_cast<std::uint16_t>(o[1].value));
        break;
    case Op::Jb:
    case Op::Jnb:
    case Op::Jbc:
    case Op::Jnbs: {
        Loc l;
        const bool bit = get_bit(o[0], l);
        if (code == Op::Jbc || code == Op::Jnbs) flags(static_cast<std::uint16_t>(bit ? N : Z), kFlags);
        const bool take = (code == Op::Jb || code == Op::Jbc) ? bit : !bit;
        if (take) {
            if (code == Op::Jbc) put_bit(l, o[0].aux, false);
            if (code == Op::Jnbs) put_bit(l, o[0].aux, true);
            jump(rel_target(o[1]));
        }
        break;
    }
    case Op::Calla:
        if (cond(o[0].value)) {
            m.push(next_ip);
            jump(static_cast<std::uint16_t>(o[1].value));
        }
        break;
    case Op::Calli:
        if (cond(o[0].value)) {
            const std::uint16_t t = rw(o[1].value);
            m.push(next_ip);
            jump(t);
        }
        break;
    case Op::Callr:
        m.push(next_ip);
        jump(rel_target(o[0]));
        break;
    case Op::Calls:
        m.push(m.csp());
        m.push(next_ip);
        m.set_csp(static_cast<std::uint16_t>(o[0].value));
        jump(static_cast<std::uint16_t>(o[1].value));
        break;
    case Op::Pcall: {
        Loc l = loc(o[0], false);
        const std::uint16_t v = read(l, false);
        m.push(v);
        flags(static_cast<std::uint16_t>(nz(v, false) | e_of(v, false)), N | Z | E);
        m.push(next_ip);
        jump(static_cast<std::uint16_t>(o[1].value));
        break;
    }
    case Op::Trap: {
        m.ip_ = next_ip;
        m.enter_trap(static_cast<std::uint8_t>(o[0].value), false);
        next_ip = m.ip_;
        break;
    }
    case Op::Ret: jump(m.pop()); break;
    case Op::Rets: {
        const std::uint16_t ip = m.pop();
        m.set_csp(m.pop());
        jump(ip);
        break;
    }
    case Op::Reti: {
        const std::uint16_t ip = m.pop();
        if (!(m.sfr_get(reg::SYSCON) & 0x0800)) m.set_csp(m.pop());
        m.set_psw(m.pop());
        jump(ip);
        break;
    }
    case Op::Retp: {
        const std::uint16_t ip = m.pop();
        const std::uint16_t v = m.pop();
        Loc l = loc(o[0], false);
        write(l, false, v);
        flags(static_cast<std::uint16_t>(nz(v, false) | e_of(v, false)), N | Z | E);
        jump(ip);
        break;
    }
    case Op::Push: {
        Loc l = loc(o[0], false);
        const std::uint16_t v = read(l, false);
        m.push(v);
        flags(static_cast<std::uint16_t>(nz(v, false) | e_of(v, false)), N | Z | E);
        break;
    }
    case Op::Pop: {
        const std::uint16_t v = m.pop();
        Loc l = loc(o[0], false);
        write(l, false, v);
        flags(static_cast<std::uint16_t>(nz(v, false) | e_of(v, false)), N | Z | E);
        break;
    }
    case Op::Scxt: {
        Loc src = loc(o[1], false);
        const std::uint16_t s = read(src, false);
        Loc dst = loc(o[0], false);
        m.push(read(dst, false));
        write(dst, false, s);
        break;
    }
    case Op::Nop: break;
    case Op::Srst: break;  // handled by the caller
    case Op::Idle: m.idle_ = true; break;
    case Op::Pwrdn: m.pwrdn_ = true; break;
    case Op::Srvwdt:
        m.sfr_set(reg::WDTCON, static_cast<std::uint16_t>(m.sfr_get(reg::WDTCON) & ~2u));
        if (m.wdt_enabled_) m.watchdog_reload();
        break;
    case Op::Diswdt:
        if (!m.einit_) {
            m.wdt_enabled_ = false;
            m.watchdog_schedule();
        }
        break;
    case Op::Einit:
        m.einit_ = true;
        if (SfrHook* h = m.hook(reg::SYSCON)) h->readonly_mask = 0x1FFF;
        m.sfr_set(reg::WDTCON, static_cast<std::uint16_t>(m.sfr_get(reg::WDTCON) & ~0x1Cu));
        break;
    case Op::Atomic:
    case Op::Extr:
    case Op::Extp:
    case Op::Extpr:
    case Op::Exts:
    case Op::Extsr:
        break;  // handled by the caller
    case Op::Invalid: throw TrapAbort{kUndopc};
    }
}


// ---- The fast path -----------------------------------------------------------

namespace {

enum : std::uint8_t {
    kFastNone, kFastAlu, kFastMov, kFastMovbz, kFastMovbs, kFastShift, kFastJmpr, kFastJmpa,
    kFastCalls, kFastCalla, kFastCallr, kFastRets, kFastRet, kFastPush, kFastPop, kFastJb, kFastJnb,
    kFastNop, kFastJmps, kFastExt, kFastMul, kFastBit,
};
// Operand kinds. kOpdSfr: a word SFR by short address (in r), taken only
// while it is plain (a hook with no read or write function), not PSW.
enum : std::uint8_t { kOpdNone, kOpdGw, kOpdGb, kOpdImm, kOpdMem, kOpdInd, kOpdPostInc, kOpdPreDec, kOpdDisp, kOpdSfr };

}  // namespace

constexpr int kOpdKinds = kOpdSfr + 1;

template <std::size_t... I>
constexpr auto make_fast_two_table(std::index_sequence<I...>) {
    return std::array<Machine::FastFn, sizeof...(I)>{
        &Machine::fast_two<kFastAlu + static_cast<int>(I / (kOpdKinds * kOpdKinds)),
                           static_cast<int>(I / kOpdKinds % kOpdKinds), static_cast<int>(I % kOpdKinds)>...};
}

template <std::size_t... I>
constexpr auto make_fast_one_table(std::index_sequence<I...>) {
    return std::array<Machine::FastFn, sizeof...(I)>{&Machine::fast_one<static_cast<int>(I)>...};
}

const Machine::FastFn* Machine::fast_one_table() {
    static constexpr auto table = make_fast_one_table(std::make_index_sequence<kFastBit + 1>{});
    return table.data();
}

const Machine::FastFn* Machine::fast_two_table() {
    static constexpr auto table = make_fast_two_table(std::make_index_sequence<4 * kOpdKinds * kOpdKinds>{});
    return table.data();
}

void Machine::classify_fast(CachedInsn& c) {
    c.fast = kFastNone;
    c.fn = nullptr;
    const dis::Insn& in = c.insn;
    if (!in.form) return;
    static const OpInfo* const ops = op_table().data();
    static const isa::Form* const forms = isa::all_forms().data();
    const OpInfo info = ops[static_cast<std::size_t>(in.form - forms)];
    auto opd = [](const dis::Operand& o, CachedInsn::Opd& d) {
        d = {};
        switch (o.cls) {
        case Cls::Rw: d = {kOpdGw, static_cast<std::uint8_t>(o.value & 15), 0}; return true;
        case Cls::Rb: d = {kOpdGb, static_cast<std::uint8_t>(o.value & 15), 0}; return true;
        case Cls::Reg:
            if (o.value < 0xF0) {
                d = {kOpdSfr, static_cast<std::uint8_t>(o.value), 0};
                return true;
            }
            d = {kOpdGw, static_cast<std::uint8_t>(o.value & 15), 0};
            return true;
        case Cls::RegB:
            if (o.value < 0xF0) return false;
            d = {kOpdGb, static_cast<std::uint8_t>(o.value & 15), 0};
            return true;
        case Cls::Ind:
        case Cls::IndI: d = {kOpdInd, static_cast<std::uint8_t>(o.value & 15), 0}; return true;
        case Cls::PostInc:
        case Cls::PostIncI: d = {kOpdPostInc, static_cast<std::uint8_t>(o.value & 15), 0}; return true;
        case Cls::PreDec: d = {kOpdPreDec, static_cast<std::uint8_t>(o.value & 15), 0}; return true;
        case Cls::IndDisp:
            d = {kOpdDisp, static_cast<std::uint8_t>(o.aux & 15), static_cast<std::uint16_t>(o.value)};
            return true;
        case Cls::Mem: d = {kOpdMem, 0, static_cast<std::uint16_t>(o.value)}; return true;
        case Cls::D3:
        case Cls::D4:
        case Cls::D8:
        case Cls::D16: d = {kOpdImm, 0, static_cast<std::uint16_t>(o.value)}; return true;
        default: return false;
        }
    };
    std::uint8_t kind = kFastNone;
    switch (info.op) {
    case Op::Add:
    case Op::Addc:
    case Op::Sub:
    case Op::Subc:
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::Cmp: kind = kFastAlu; break;
    case Op::Mov: kind = kFastMov; break;
    case Op::Movbz: kind = kFastMovbz; break;
    case Op::Movbs: kind = kFastMovbs; break;
    case Op::Shl:
    case Op::Shr:
    case Op::Ashr:
    case Op::Rol:
    case Op::Ror: kind = kFastShift; break;
    case Op::Jmpr: kind = kFastJmpr; break;
    case Op::Jmpa: kind = kFastJmpa; break;
    case Op::Calls: kind = kFastCalls; break;
    case Op::Calla: kind = kFastCalla; break;
    case Op::Callr: kind = kFastCallr; break;
    case Op::Rets: kind = kFastRets; break;
    case Op::Ret: kind = kFastRet; break;
    case Op::Push: kind = kFastPush; break;
    case Op::Pop: kind = kFastPop; break;
    case Op::Jb: kind = kFastJb; break;
    case Op::Jnb: kind = kFastJnb; break;
    case Op::Nop: kind = kFastNop; break;
    case Op::Jmps: kind = kFastJmps; break;
    case Op::Atomic:
    case Op::Extr:
    case Op::Extp:
    case Op::Extpr:
    case Op::Exts:
    case Op::Extsr: kind = kFastExt; break;
    case Op::Mul:
    case Op::Mulu: kind = kFastMul; break;
    case Op::Bset:
    case Op::Bclr: kind = kFastBit; break;
    default: return;
    }
    c.fop = static_cast<std::uint8_t>(info.op);
    c.fbyte = info.byte;
    switch (kind) {
    case kFastAlu:
    case kFastMov:
    case kFastMovbz:
    case kFastMovbs:
        if (in.nops != 2 || !opd(in.ops[0], c.fo[0]) || !opd(in.ops[1], c.fo[1])) return;
        if (c.fo[0].kind == kOpdImm) return;
        // A source pre-decrement changes a register before the destination
        // is resolved: the generic order is kept there.
        if (c.fo[1].kind == kOpdPreDec) return;
        break;
    case kFastShift:
        if (in.nops != 2 || in.ops[0].cls != Cls::Rw) return;
        c.fo[0] = {kOpdGw, static_cast<std::uint8_t>(in.ops[0].value & 15), 0};
        if (in.ops[1].cls == Cls::Rw)
            c.fo[1] = {kOpdGw, static_cast<std::uint8_t>(in.ops[1].value & 15), 0};
        else if (in.ops[1].cls == Cls::D4)
            c.fo[1] = {kOpdImm, 0, static_cast<std::uint16_t>(in.ops[1].value)};
        else
            return;
        break;
    case kFastJmpr:
        if (in.nops == 1 && in.ops[0].cls == Cls::Rel) {
            c.fcc = 0;
            c.fo[0] = {kOpdImm, 0, static_cast<std::uint16_t>(2 * in.ops[0].value)};
        } else if (in.nops == 2 && in.ops[0].cls == Cls::Cc && in.ops[1].cls == Cls::Rel) {
            c.fcc = static_cast<std::uint8_t>(in.ops[0].value);
            c.fo[0] = {kOpdImm, 0, static_cast<std::uint16_t>(2 * in.ops[1].value)};
        } else {
            return;
        }
        break;
    case kFastJmpa:
        if (in.nops != 2 || in.ops[0].cls != Cls::Cc || in.ops[1].cls != Cls::Caddr) return;
        c.fcc = static_cast<std::uint8_t>(in.ops[0].value);
        c.fo[0] = {kOpdImm, 0, static_cast<std::uint16_t>(in.ops[1].value)};
        break;
    case kFastCalla:
        if (in.nops != 2 || in.ops[0].cls != Cls::Cc || in.ops[1].cls != Cls::Caddr) return;
        c.fcc = static_cast<std::uint8_t>(in.ops[0].value);
        c.fo[0] = {kOpdImm, 0, static_cast<std::uint16_t>(in.ops[1].value)};
        break;
    case kFastCalls:
        if (in.nops != 2 || in.ops[0].cls != Cls::Seg || in.ops[1].cls != Cls::Caddr) return;
        c.fo[0] = {kOpdImm, 0, static_cast<std::uint16_t>(in.ops[1].value)};
        c.fo[1] = {kOpdImm, 0, static_cast<std::uint16_t>(in.ops[0].value)};
        break;
    case kFastCallr:
        if (in.nops != 1 || in.ops[0].cls != Cls::Rel) return;
        c.fo[0] = {kOpdImm, 0, static_cast<std::uint16_t>(2 * in.ops[0].value)};
        break;
    case kFastRets:
    case kFastRet:
        if (in.nops != 0) return;
        break;
    case kFastPush:
    case kFastPop:
        if (in.nops != 1 || in.ops[0].cls != Cls::Reg || in.ops[0].value < 0xF0) return;
        c.fo[0] = {kOpdGw, static_cast<std::uint8_t>(in.ops[0].value & 15), 0};
        break;
    case kFastJb:
    case kFastJnb:
        if (in.nops != 2 || in.ops[0].cls != Cls::BitAddr || in.ops[1].cls != Cls::Rel) return;
        c.fcc = in.ops[0].aux;  // the bit
        c.fo[0] = {kOpdImm, 0, static_cast<std::uint16_t>(in.ops[0].value)};  // bitoff
        c.fo[1] = {kOpdImm, 0, static_cast<std::uint16_t>(2 * in.ops[1].value)};
        break;
    case kFastNop:
        if (in.nops != 0) return;
        break;
    case kFastJmps:
        if (in.nops != 2 || in.ops[0].cls != Cls::Seg || in.ops[1].cls != Cls::Caddr) return;
        c.fo[0] = {kOpdImm, 0, static_cast<std::uint16_t>(in.ops[1].value)};
        c.fo[1] = {kOpdImm, 0, static_cast<std::uint16_t>(in.ops[0].value)};
        break;
    case kFastExt:
        // fcc: the count; fo[0]: the page or segment, a number or a GPR.
        if (in.nops < 1 || in.nops > 2) return;
        c.fcc = static_cast<std::uint8_t>(in.ops[in.nops - 1].value);
        if (c.fcc < 1 || c.fcc > 4) return;
        if (in.nops == 2) {
            if (in.ops[0].cls == Cls::Rw)
                c.fo[0] = {kOpdGw, static_cast<std::uint8_t>(in.ops[0].value & 15), 0};
            else
                c.fo[0] = {kOpdImm, 0, static_cast<std::uint16_t>(in.ops[0].value)};
        } else if (info.op != Op::Atomic && info.op != Op::Extr) {
            return;
        }
        break;
    case kFastMul:
        if (in.nops != 2 || in.ops[0].cls != Cls::Rw || in.ops[1].cls != Cls::Rw) return;
        c.fo[0] = {kOpdGw, static_cast<std::uint8_t>(in.ops[0].value & 15), 0};
        c.fo[1] = {kOpdGw, static_cast<std::uint8_t>(in.ops[1].value & 15), 0};
        break;
    case kFastBit: {
        // A GPR or a word of bit-addressable RAM (0FD00H-0FDFEH); SFR bits
        // go the generic way, for their hooks.
        if (in.nops != 1 || in.ops[0].cls != Cls::BitAddr) return;
        const auto q = static_cast<std::uint8_t>(in.ops[0].value);
        c.fcc = in.ops[0].aux;  // the bit
        if (q >= 0xF0)
            c.fo[0] = {kOpdGw, static_cast<std::uint8_t>(q & 15), 0};
        else if (q < 0x80)
            c.fo[0] = {kOpdMem, 0, static_cast<std::uint16_t>(dis::bitoff_address(q, false))};
        else
            return;
        break;
    }
    default: return;
    }
    c.fast = kind;
    if (kind >= kFastAlu && kind <= kFastMovbs)
        c.fn = fast_two_table()[static_cast<std::size_t>(((kind - kFastAlu) * kOpdKinds + c.fo[0].kind) * kOpdKinds + c.fo[1].kind)];
    else
        c.fn = fast_one_table()[kind];
}

template <int K>
int Machine::fast_one(Machine& m, const CachedInsn& c) {
    return m.fast_one_impl<K>(c);
}

// The one-operand and branch forms (K: the fast kind).
template <int K>
[[gnu::always_inline]] inline int Machine::fast_one_impl(const CachedInsn& c) {
    const Op op = static_cast<Op>(c.fop);
    const std::uint16_t next = static_cast<std::uint16_t>(ip_ + c.insn.size);
    const std::uint16_t cp = sfr_get(reg::CP);

    // GPR word n in internal RAM, or nullptr.
    auto gw = [&](int n) -> std::uint8_t* {
        const Addr a = static_cast<Addr>(cp + 2 * n) & 0xFFFF;
        return (a >= iram_lo_ && a < 0xFE00 && !(a & 1)) ? &iram_[a - 0xF000] : nullptr;
    };
    auto get16 = [](const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); };
    auto put16 = [](std::uint8_t* p, std::uint16_t v) {
        p[0] = static_cast<std::uint8_t>(v);
        p[1] = static_cast<std::uint8_t>(v >> 8);
    };

    switch (K) {
    case kFastJmpr:
    case kFastJmpa: {
        if (cond_of(c.fcc, sfr_get(reg::PSW))) {
            ip_ = K == kFastJmpr ? static_cast<std::uint16_t>(next + c.fo[0].v) : c.fo[0].v;
            return 2;
        }
        ip_ = next;
        return 0;
    }
    case kFastShift: {
        std::uint8_t* d = gw(c.fo[0].r);
        if (!d) return -1;
        int n;
        if (c.fo[1].kind == kOpdGw) {
            const std::uint8_t* sp = gw(c.fo[1].r);
            if (!sp) return -1;
            n = get16(sp) & 15;
        } else {
            n = c.fo[1].v & 15;
        }
        std::uint16_t f;
        const std::uint16_t r = shift_of(op, get16(d), n, f);
        put16(d, r);
        const std::uint16_t p = sfr_get(reg::PSW);
        sfr_set(reg::PSW, static_cast<std::uint16_t>((p & ~kFlags) | (f & kFlags)));
        ip_ = next;
        return 0;
    }
    case kFastCalls:
        push(csp());
        push(next);
        set_csp(c.fo[1].v);
        ip_ = c.fo[0].v;
        return 2;
    case kFastCalla:
        if (!cond_of(c.fcc, sfr_get(reg::PSW))) {
            ip_ = next;
            return 0;
        }
        push(next);
        ip_ = c.fo[0].v;
        return 2;
    case kFastCallr:
        push(next);
        ip_ = static_cast<std::uint16_t>(next + c.fo[0].v);
        return 2;
    case kFastRets: {
        const std::uint16_t ip = pop();
        set_csp(pop());
        ip_ = ip;
        return 2;
    }
    case kFastRet:
        ip_ = pop();
        return 2;
    case kFastPush:
    case kFastPop: {
        std::uint8_t* r = gw(c.fo[0].r);
        if (!r) return -1;
        std::uint16_t v;
        if (K == kFastPush) {
            v = get16(r);
            push(v);
        } else {
            v = pop();
            // pop() may have written the register's own word (SP onto CP):
            // the register is resolved again, as the generic order does.
            r = gw(c.fo[0].r);
            put16(r, v);
        }
        const std::uint16_t p = sfr_get(reg::PSW);
        const std::uint16_t mask = N | Z | E;
        sfr_set(reg::PSW, static_cast<std::uint16_t>((p & ~mask) | ((nz_of(v, false) | e_flag(v, false)) & mask)));
        ip_ = next;
        return 0;
    }
    case kFastJb:
    case kFastJnb: {
        // The bit-addressable word as Exec::bitoff_loc finds it; read like
        // the generic path (read16, also for SFRs).
        const std::uint8_t q = static_cast<std::uint8_t>(c.fo[0].v);
        Addr a;
        if (q >= 0xF0) {
            a = static_cast<Addr>(cp + 2 * (q & 15)) & 0xFFFF;
        } else {
            a = dis::bitoff_address(q, ext_.esfr);
        }
        const bool bit = (read16(a) >> c.fcc) & 1;
        if (bit == (K == kFastJb)) {
            ip_ = static_cast<std::uint16_t>(next + c.fo[1].v);
            return 2;
        }
        ip_ = next;
        return 0;
    }
    case kFastNop:
        ip_ = next;
        return 0;
    case kFastJmps:
        set_csp(c.fo[1].v);
        ip_ = c.fo[0].v;
        return 2;
    case kFastExt: {
        // As ExtState::advance, with the page or segment register read now
        // (as step_generic does).
        dis::ExtState e;
        e.left = c.fcc;
        e.atomic = op == Op::Atomic;
        e.esfr = op == Op::Extr || op == Op::Extpr || op == Op::Extsr;
        if (op == Op::Extp || op == Op::Extpr) e.kind = dis::ExtState::Kind::Page;
        if (op == Op::Exts || op == Op::Extsr) e.kind = dis::ExtState::Kind::Seg;
        if (e.kind != dis::ExtState::Kind::None) {
            if (c.fo[0].kind == kOpdGw) {
                const std::uint8_t* r = gw(c.fo[0].r);
                if (!r) return -1;
                e.value = get16(r) & (e.kind == dis::ExtState::Kind::Page ? 0x3FFu : 0xFFu);
            } else {
                e.value = c.fo[0].v;
            }
        }
        ext_ = e;
        // The caller counts every fast instruction against an open sequence;
        // the sequence starts after this one.
        ++ext_.left;
        ip_ = next;
        return 0;
    }
    case kFastMul: {
        const std::uint8_t* pa = gw(c.fo[0].r);
        const std::uint8_t* pb = gw(c.fo[1].r);
        if (!pa || !pb) return -1;
        const std::uint16_t a = get16(pa), b = get16(pb);
        std::uint32_t r;
        bool overflow;
        if (op == Op::Mul) {
            const std::int32_t sr = static_cast<std::int16_t>(a) * static_cast<std::int32_t>(static_cast<std::int16_t>(b));
            r = static_cast<std::uint32_t>(sr);
            overflow = sr < -32768 || sr > 32767;
        } else {
            r = static_cast<std::uint32_t>(a) * b;
            overflow = r > 0xFFFF;
        }
        sfr_set(reg::MDH, static_cast<std::uint16_t>(r >> 16));
        sfr_set(reg::MDL, static_cast<std::uint16_t>(r));
        sfr_set(reg::MDC, static_cast<std::uint16_t>(sfr_get(reg::MDC) | 0x10));
        std::uint16_t f = 0;
        if (r == 0) f |= Z;
        if (r & 0x80000000u) f |= N;
        if (overflow) f |= V;
        const std::uint16_t p = sfr_get(reg::PSW);
        sfr_set(reg::PSW, static_cast<std::uint16_t>((p & ~kFlags) | f));
        ip_ = next;
        return 8;
    }
    case kFastBit: {
        std::uint8_t* w;
        if (c.fo[0].kind == kOpdGw) {
            w = gw(c.fo[0].r);
            if (!w) return -1;
        } else {
            if (c.fo[0].v < iram_lo_) return -1;
            w = &iram_[c.fo[0].v - 0xF000];
        }
        const std::uint16_t v = get16(w);
        const std::uint16_t bit = static_cast<std::uint16_t>(1u << c.fcc);
        put16(w, static_cast<std::uint16_t>(op == Op::Bset ? (v | bit) : (v & ~bit)));
        const std::uint16_t p = sfr_get(reg::PSW);
        sfr_set(reg::PSW, static_cast<std::uint16_t>((p & ~kFlags) | ((v & bit) ? N : Z)));
        ip_ = next;
        return 0;
    }
    default: return -1;
    }
}

template <int K, int D, int S>
int Machine::fast_two(Machine& m, const CachedInsn& c) {
    return m.fast_two_impl<K, D, S>(c);
}

template <int K, int D, int S>
[[gnu::always_inline]] inline int Machine::fast_two_impl(const CachedInsn& c) {
    const bool b = c.fbyte;
    const Op op = static_cast<Op>(c.fop);
    const std::uint16_t next = static_cast<std::uint16_t>(ip_ + c.insn.size);
    const std::uint16_t cp = sfr_get(reg::CP);
    auto gw = [&](int n) -> std::uint8_t* {
        const Addr a = static_cast<Addr>(cp + 2 * n) & 0xFFFF;
        return (a >= iram_lo_ && a < 0xFE00 && !(a & 1)) ? &iram_[a - 0xF000] : nullptr;
    };
    auto get16 = [](const std::uint8_t* p) { return static_cast<std::uint16_t>(p[0] | (p[1] << 8)); };
    auto put16 = [](std::uint8_t* p, std::uint16_t v) {
        p[0] = static_cast<std::uint8_t>(v);
        p[1] = static_cast<std::uint8_t>(v >> 8);
    };
    // Two operands: resolve both before any access, so that a fallback has
    // no effect. A reference is internal RAM (p), the bus (a), or an
    // immediate.
    struct Ref {
        std::uint8_t* p = nullptr;
        Addr a = 0;
        bool imm = false;
        bool sfr = false;  // a plain SFR at a
        std::uint16_t v = 0;
    };
    const bool src_byte = K == kFastMovbz || K == kFastMovbs ? true : b;
    const bool dst_byte = K == kFastMovbz || K == kFastMovbs ? false : b;
    int post_reg[2], post_by[2], npost = 0;
    int predec_reg = -1;
    std::uint16_t predec_value = 0;

    auto memory = [&](std::uint16_t ea, bool byte, Ref& r) {
        const Addr a = data_address(ea);
        if (!byte && (a & 1)) return false;  // the generic path raises the trap
        if (a >= iram_lo_ && a < 0xFE00) {
            r.p = &iram_[a - 0xF000];
            return true;
        }
        if (a >= 0xF000 && a <= 0xFFFF) return false;  // SFRs and reserved space
        // Plain RAM directly, where no decoded instruction can start that
        // a write would have to drop.
        if (std::uint8_t* blk = direct_block(a)) {
            if (code_blocks_[a >> 8] != code_gen_ && code_blocks_[((a - 3) & 0xFFFFFF) >> 8] != code_gen_) {
                r.p = blk + (a & 0xFF);
                return true;
            }
        }
        r.a = a;
        return true;
    };
    auto resolve = [&]<int KIND>(const CachedInsn::Opd& o, bool byte, Ref& r) {
        const int step = byte ? 1 : 2;
        switch (KIND) {
        case kOpdGw: {
            // A word register: CP + 2n, also for a byte access (its low byte).
            const Addr a = static_cast<Addr>(cp + 2 * o.r) & 0xFFFF;
            if (a < iram_lo_ || a >= 0xFE00 || (!byte && (a & 1))) return false;
            r.p = &iram_[a - 0xF000];
            return true;
        }
        case kOpdGb: {
            const Addr a = static_cast<Addr>(cp + o.r) & 0xFFFF;
            if (a < iram_lo_ || a >= 0xFE00) return false;
            r.p = &iram_[a - 0xF000];
            return true;
        }
        case kOpdImm:
            r.imm = true;
            r.v = byte ? static_cast<std::uint16_t>(o.v & 0xFF) : o.v;
            return true;
        case kOpdMem: return memory(o.v, byte, r);
        case kOpdSfr: {
            if (byte) return false;
            const Addr a = dis::reg_address(o.r, ext_.esfr);
            if (a == reg::PSW) return false;  // written with the flags' own rules
            const SfrHook* h = hook(a);
            if (!h || h->read || h->write) return false;
            r.a = a;
            r.sfr = true;
            return true;
        }
        case kOpdInd:
        case kOpdPostInc:
        case kOpdDisp:
        case kOpdPreDec: {
            const std::uint8_t* base = gw(o.r);
            if (!base) return false;
            std::uint16_t ea = get16(base);
            if (o.kind == kOpdDisp) ea = static_cast<std::uint16_t>(ea + o.v);
            if (o.kind == kOpdPreDec) {
                ea = static_cast<std::uint16_t>(ea - step);
                predec_reg = o.r;
                predec_value = ea;
            }
            if (o.kind == kOpdPostInc) {
                post_reg[npost] = o.r;
                post_by[npost++] = step;
            }
            return memory(ea, byte, r);
        }
        default: return false;
        }
    };
    Ref src, dst;
    // The generic order: the source, then the destination (a source
    // post-increment is applied at the end).
    if (!resolve.template operator()<S>(c.fo[1], src_byte, src) || !resolve.template operator()<D>(c.fo[0], dst_byte, dst))
        return -1;

    auto read = [&](const Ref& r, bool byte) -> std::uint16_t {
        if (r.imm) return r.v;
        if (r.p) return byte ? r.p[0] : get16(r.p);
        if (r.sfr) return sfr_get(r.a);
        return byte ? read8_bus(r.a) : read16_bus(r.a);
    };
    auto write = [&](const Ref& r, bool byte, std::uint16_t v) {
        if (r.p) {
            if (byte)
                r.p[0] = static_cast<std::uint8_t>(v);
            else
                put16(r.p, v);
        } else if (r.sfr) {
            sfr_write(r.a, v, 0xFFFF);
        } else if (byte) {
            write8_bus(r.a, static_cast<std::uint8_t>(v));
        } else {
            write16_bus(r.a, v);
        }
    };

    const std::uint16_t s = read(src, src_byte);
    if (predec_reg >= 0) put16(gw(predec_reg), predec_value);  // the destination's [-Rw]
    std::uint16_t f = 0, mask = 0;
    switch (K) {
    case kFastAlu: {
        const std::uint16_t a = read(dst, b);
        const std::uint16_t r = alu_of(op, a, s, b, sfr_get(reg::PSW), f);
        mask = kFlags;
        if (op != Op::Cmp) write(dst, b, r);
        break;
    }
    case kFastMov:
        f = static_cast<std::uint16_t>(nz_of(s, b) | e_flag(s, b));
        mask = N | Z | E;
        write(dst, b, s);
        break;
    default: {  // MOVBZ, MOVBS
        const std::uint8_t v = static_cast<std::uint8_t>(s);
        const std::uint16_t r = K == kFastMovbz ? v : static_cast<std::uint16_t>(static_cast<std::int8_t>(v));
        f = v == 0 ? Z : 0;
        if (v == 0x80) f |= E;
        if (K == kFastMovbs && (v & 0x80)) f |= N;
        mask = N | Z | E;
        write(dst, false, r);
        break;
    }
    }
    for (int i = 0; i < npost; ++i) {
        std::uint8_t* p = gw(post_reg[i]);
        put16(p, static_cast<std::uint16_t>(get16(p) + post_by[i]));
    }
    const std::uint16_t p = sfr_get(reg::PSW);
    sfr_set(reg::PSW, static_cast<std::uint16_t>((p & ~mask) | (f & mask)));
    ip_ = next;
    return 0;
}

Stop Machine::step() { return step_inline(); }

[[gnu::always_inline]] inline Stop Machine::step_inline() {
    if (stop_requested_) {
        stop_requested_ = false;
        return Stop::Halted;
    }
    if (pwrdn_) return Stop::PowerDown;
    stop_pending_ = Stop::None;
    cur_pc_ = pc();

    // Hardware traps raised by the previous instruction, then interrupts.
    if (pending_traps_) {
        const std::uint16_t t = pending_traps_;
        pending_traps_ = 0;
        sfr_set(reg::TFR, static_cast<std::uint16_t>(sfr_get(reg::TFR) | t));
        std::uint8_t trap;
        if (t & (1u << 15))
            trap = 2;
        else if (t & (1u << 14))
            trap = 4;
        else if (t & (1u << 13))
            trap = 6;
        else
            trap = 0x0A;
        ext_ = {};
        enter_trap(trap, true);
        run_events();
        return stop_pending_;
    }
    if ((irq_dirty_ || irq_best_ >= 0) && take_interrupt()) {
        run_events();
        return stop_pending_;
    }
    if (idle_) {
        // Sleep until the next event, which may raise an interrupt.
        if (events_.empty()) return Stop::Idle;
        cycles_ = std::max(cycles_, events_.front().time);
        run_events();
        return stop_pending_;
    }
    if (on_fetch && on_fetch(cur_pc_)) return Stop::Breakpoint;

    if (ip_ & 1) {
        raise_trap(kIllina);
        return Stop::None;
    }
    const dis::Insn* insn;
    // The decode cache's hit, inline; fetch_insn for the rest.
    const CachedInsn& c = decode_cache_[(cur_pc_ >> 1) & (kDecodeCacheSize - 1)];
    if (c.valid && c.gen == code_gen_ && c.addr == cur_pc_ && c.epoch == load_epoch_)
        insn = &c.insn;
    else
        insn = fetch_insn(cur_pc_, fetch_scratch_);
    // Pre-resolved forms on the simple path: no watchpoint to tell. In an
    // EXT sequence data_address() applies the page or segment, and a short
    // register address is resolved with ext_.esfr.
    if (insn == &c.insn && c.fn && fast_path && !bus_timing && !on_access) {
        const int extra = c.fn(*this, c);
        if (extra >= 0) {
            // In an EXT or ATOMIC sequence: one instruction less (as
            // ExtState::advance does for an instruction in it).
            if (ext_.left > 0 && --ext_.left == 0) ext_ = {};
            ++instructions_;
            cycles_ += static_cast<std::uint64_t>(insn->size + extra);
            run_events();
            return stop_pending_;
        }
    }
    return step_generic(insn);
}

// The rest of step(): undefined instructions, SRST and the generic
// execution (out of line, to keep the common path small).
[[gnu::noinline]] Stop Machine::step_generic(const dis::Insn* insn) {
    if (!insn) {
        const std::uint8_t b0 = peek8(cur_pc_);
        const bool protected_op = b0 == 0xA5 || b0 == 0xA7 || b0 == 0x87 || b0 == 0x97 || b0 == 0xB5 || b0 == 0xB7;
        if (stop_on_undefined && !protected_op) return Stop::Undefined;
        raise_trap(protected_op ? kPrtflt : kUndopc);
        ip_ = static_cast<std::uint16_t>(ip_ + 2);
        cycles_ += 2;
        ++instructions_;
        return stop_pending_;
    }
    static const OpInfo* const ops = op_table().data();
    static const isa::Form* const forms = isa::all_forms().data();
    const OpInfo info = ops[static_cast<std::size_t>(insn->form - forms)];
    if (info.op == Op::Srst) {
        ++instructions_;
        cycles_ += 4;
        reset(ResetKind::Software);
        return stop_pending_;
    }
    Exec ex{*this, *insn, info.byte, info.op, static_cast<std::uint16_t>(ip_ + insn->size)};
    // EXT and ATOMIC: the sequence starts after this instruction.
    const bool starts_sequence = info.op >= Op::Atomic && info.op <= Op::Extsr;
    try {
        ex.run();
        ex.commit_flags();
        ip_ = ex.next_ip;
    } catch (const TrapAbort& t) {
        ex.commit_flags();  // as far as the instruction got
        ip_ = static_cast<std::uint16_t>(ip_ + insn->size);
        raise_trap(t.bit);
    }
    if (starts_sequence) {
        ext_.advance(*insn);
        if (ext_.reg >= 0) {
            ext_.value = gpr(ext_.reg) & (ext_.kind == dis::ExtState::Kind::Page ? 0x3FF : 0xFF);
            ext_.reg = -1;
        }
    } else if (ext_.left > 0 && --ext_.left == 0) {
        ext_ = {};  // as ExtState::advance does for an instruction in the sequence
    }
    ++instructions_;
    cycles_ += static_cast<std::uint64_t>(insn->size + ex.extra_cycles);
    if (bus_timing) {
        cycles_ += bus_states_ + static_cast<std::uint64_t>(fetch_extra_states(cur_pc_, insn->size / 2));
        bus_states_ = 0;
    }
    run_events();
    return stop_pending_;
}

// Whether run_burst() may start: nothing that step() checks before an
// instruction applies. A pending interrupt request may be waiting, as long
// as it cannot be taken now for PSW (IEN, ILVL): the fast forms write PSW
// only through its flags, and a write to an IC register sets irq_dirty_.
bool Machine::burst_ready() const {
    if (stop_requested_ || pwrdn_ || pending_traps_ || idle_ || irq_dirty_ || !fast_path || bus_timing || on_access)
        return false;
    if (irq_best_ >= 0) {
        const std::uint16_t p = sfr_get(reg::PSW);
        if ((p & static_cast<std::uint16_t>(Psw::IEN)) && (irq_best_level_ >> 2) > (p >> 12)) return false;
    }
    return true;
}

// Runs decode-cached fast forms back to back, up to instruction 'limit',
// as step() runs them, without its checks for what no fast form changes.
// Returns a stop, or Stop::None when the next instruction needs step():
// the limit, a cache miss, a form off the fast path, or a trap, stop
// request, interrupt request or hook from the last one. An interrupt that
// only the end of an EXT or ATOMIC sequence lets through (take_interrupt)
// ends the burst there too. A fast form whose operands are off its path
// goes on to step_generic(), as in step(): the fetch hook has been asked.
Stop Machine::run_burst(std::uint64_t limit) {
    stop_pending_ = Stop::None;
    CachedInsn* const cache = decode_cache_.data();
    const bool irq_waiting = irq_best_ >= 0;
    while (instructions_ < limit) {
        cur_pc_ = pc();
        if (ip_ & 1) break;
        const CachedInsn& c = cache[(cur_pc_ >> 1) & (kDecodeCacheSize - 1)];
        if (!(c.fn && c.valid && c.gen == code_gen_ && c.addr == cur_pc_ && c.epoch == load_epoch_)) break;
        if (on_fetch && on_fetch(cur_pc_)) return Stop::Breakpoint;
        const int extra = c.fn(*this, c);
        if (extra < 0) {
            const Stop s = step_generic(&c.insn);
            if (s != Stop::None) return s;
            if (stop_requested_ || pending_traps_ || irq_dirty_ || irq_best_ >= 0 || pwrdn_ || idle_ || on_access) break;
            continue;
        }
        bool ext_ended = false;
        if (ext_.left > 0 && --ext_.left == 0) {
            ext_ = {};
            ext_ended = true;
        }
        ++instructions_;
        cycles_ += static_cast<std::uint64_t>(c.insn.size + extra);
        run_events();
        if (stop_pending_ != Stop::None) return stop_pending_;
        if (stop_requested_ || pending_traps_ || irq_dirty_ || pwrdn_ || idle_ || on_access) break;
        if (ext_ended && irq_waiting) break;
    }
    return Stop::None;
}

Stop Machine::run_until(std::uint64_t limit) {
    while (instructions_ < limit) {
        if (burst_ready()) {
            if (const Stop s = run_burst(limit); s != Stop::None) return s;
            if (instructions_ >= limit) break;
        }
        const Stop s = step_inline();
        if (s != Stop::None) return s;
    }
    return Stop::None;
}

Stop Machine::run(std::uint64_t max_instructions) {
    const std::uint64_t end = max_instructions ? instructions_ + max_instructions : ~std::uint64_t{0};
    // Interrupt entries and idle ticks are steps that run no instruction;
    // the step limit keeps a CPU that idles forever from looping here.
    const std::uint64_t max_steps = max_instructions ? 4 * max_instructions + 16 : ~std::uint64_t{0};
    for (std::uint64_t steps = 0; instructions_ < end && steps < max_steps; ++steps) {
        if (burst_ready()) {
            const std::uint64_t before = instructions_;
            const Stop s = run_burst(end);
            steps += instructions_ - before;
            if (s != Stop::None) return s;
            if (instructions_ >= end) break;
        }
        const Stop s = step_inline();
        if (s != Stop::None) return s;
    }
    return Stop::None;
}

}  // namespace oc166::sim
