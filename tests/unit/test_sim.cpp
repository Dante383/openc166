// SPDX-License-Identifier: MIT
// The simulator core: instruction semantics, traps, interrupts, watchdog
// and snapshots. Programs are assembled with openc166 and run on a plain
// C167 board with the code as ROM at address 0.
#include "doctest.h"
#include "helpers.hpp"

#include "sim/boards.hpp"
#include "sim/machine.hpp"
#include "disasm.hpp"

#include <memory>
#include <random>
#include <array>
#include <algorithm>

using namespace oc166::sim;

namespace {

// Assembles 'body' as code at 0 (after a $MOD167) and returns a machine
// with it as ROM. 'tail' is appended after the code section.
std::unique_ptr<Machine> load(const std::string& body, const std::string& tail = "") {
    std::string src = "$MOD167\n$SEGMENTED\n$INCLUDE(REG167.INC)\nCODE0 SECTION CODE AT 0\n" + body + "\nDONE: JMPR cc_UC, DONE\nCODE0 ENDS\n" +
                      tail + "\n END\n";
    auto r = test::run(src);
    if (!r.ok())
        for (const auto& d : r.diagnostics) MESSAGE(oc166::format_diagnostic(d));
    REQUIRE(r.ok());
    auto img = oc166::flat_image(r, 0);
    img.bytes.resize(0x10000, 0xFF);
    return std::make_unique<Machine>(simple_board(img.bytes));
}

// Runs until the CPU loops on DONE (a jump to itself) or 'limit' steps.
void finish(Machine& m, int limit = 100000) {
    for (int i = 0; i < limit; ++i) {
        const Addr before = m.pc();
        m.step();
        if (m.pc() == before && !m.idle()) {
            auto insn = m.decode_at(before);
            if (insn && insn->mnemonic() == "JMPR") return;
        }
    }
    FAIL("program did not reach DONE");
}

std::uint16_t psw_flags(Machine& m) { return m.psw() & 0x1F; }
constexpr std::uint16_t N = 1, C = 2, V = 4, Z = 8, E = 16;

}  // namespace

TEST_CASE("sim: reset state") {
    auto m = load("NOP");
    CHECK(m->pc() == 0);
    CHECK(m->sfr_get(reg::SP) == 0xFC00);
    CHECK(m->sfr_get(reg::CP) == 0xFC00);
    CHECK(m->sfr_get(reg::STKOV) == 0xFA00);
    CHECK(m->sfr_get(reg::DPP0 + 6) == 3);
    CHECK(m->sfr_get(reg::ONES) == 0xFFFF);
    CHECK((m->sfr_get(reg::WDTCON) & 0x1E) == 0x1C);  // LHWR, SHWR, SWR after power on
}

TEST_CASE("sim: word arithmetic and flags") {
    struct Case {
        const char* code;
        std::uint16_t r4;
        std::uint16_t flags;
    } cases[] = {
        {"MOV R4, #1\nADD R4, #DATA16 0FFFFH", 0x0000, Z | C},
        {"MOV R4, #7FFFH\nADD R4, #1", 0x8000, N | V},
        {"MOV R4, #5\nSUB R4, #6", 0xFFFF, N | C},
        {"MOV R4, #8000H\nSUB R4, #1", 0x7FFF, V},
        {"MOV R4, #3\nMOV R5, #8000H\nADD R4, R5", 0x8003, N | E},
        {"MOV R4, #0F0FH\nAND R4, #00FFH", 0x000F, 0},
        {"MOV R4, #0F0FH\nXOR R4, #0F0FH", 0x0000, Z},
        {"MOV R4, #1234H\nCPL R4", 0xEDCB, N},
        {"MOV R4, #1\nNEG R4", 0xFFFF, N | C},
        {"MOV R4, #0\nNEG R4", 0x0000, Z},
        {"MOV R4, #8000H\nNEG R4", 0x8000, N | V | C | E},
        {"MOV R4, #5\nCMP R4, #5", 0x0005, Z},
    };
    for (const auto& c : cases) {
        CAPTURE(c.code);
        auto m = load(c.code);
        finish(*m);
        CHECK(m->gpr(4) == c.r4);
        CHECK(psw_flags(*m) == c.flags);
    }
}

TEST_CASE("sim: 32-bit add and subtract with carry") {
    // 0001FFFFh + 00000001h = 00020000h; Z of ADDC stays clear because the
    // low word was zero but the high word is not.
    auto m = load("MOV R4, #0FFFFH\nMOV R5, #1\nADD R4, #1\nADDC R5, #0");
    finish(*m);
    CHECK(m->gpr(4) == 0x0000);
    CHECK(m->gpr(5) == 0x0002);
    CHECK(psw_flags(*m) == 0);
    // ADDC keeps Z only if the result is zero and Z was set.
    m = load("MOV R4, #0FFFFH\nMOV R5, #0FFFFH\nADD R4, #1\nADDC R5, #0");
    finish(*m);
    CHECK(m->gpr(5) == 0);
    CHECK(psw_flags(*m) == (Z | C));
}

TEST_CASE("sim: byte operations and GPR byte layout") {
    auto m = load("MOV R4, #1234H\nMOVB RL4, #0FFH\nADDB RL4, #1\nMOVB RH5, RH4");
    finish(*m);
    CHECK(m->gpr(4) == 0x1200);
    CHECK(m->gpr(5) == 0x1200);
    CHECK(psw_flags(*m) == C);  // MOVB sets N, Z and E from 12H; C stays from ADDB
    m = load("MOVB RL4, #80H\nMOVBS R5, RL4\nMOVBZ R6, RL4");
    finish(*m);
    CHECK(m->gpr(5) == 0xFF80);
    CHECK(m->gpr(6) == 0x0080);
    CHECK(psw_flags(*m) == E);  // MOVBZ: N cleared, E set for 80h
}

TEST_CASE("sim: multiply and divide") {
    auto m = load("MOV R4, #0FFFEH\nMOV R5, #3\nMUL R4, R5\nMOV R6, MDH\nMOV R7, MDL");
    finish(*m);
    CHECK(m->gpr(6) == 0xFFFF);
    CHECK(m->gpr(7) == 0xFFFA);
    m = load("MOV R4, #0FFFFH\nMULU R4, R4\nMOV R6, MDH\nMOV R7, MDL");
    finish(*m);
    CHECK(m->gpr(6) == 0xFFFE);
    CHECK(m->gpr(7) == 0x0001);
    m = load("MOV R4, #100\nMOV MDL, R4\nMOV R5, #7\nDIVU R5\nMOV R6, MDL\nMOV R7, MDH");
    finish(*m);
    CHECK(m->gpr(6) == 14);
    CHECK(m->gpr(7) == 2);
    m = load("MOV R4, #0FFF9H\nMOV MDL, R4\nMOV R5, #2\nDIV R5\nMOV R6, MDL\nMOV R7, MDH");
    finish(*m);
    CHECK(m->gpr(6) == 0xFFFD);  // -7 / 2 = -3 rest -1
    CHECK(m->gpr(7) == 0xFFFF);
    m = load("MOV R4, #1\nMOV MDH, R4\nMOV R4, #0\nMOV MDL, R4\nMOV R5, #10H\nDIVLU R5\nMOV R6, MDL");
    finish(*m);
    CHECK(m->gpr(6) == 0x1000);  // 10000h / 10h
    m = load("MOV R5, #0\nDIVU R5");
    finish(*m);
    CHECK((psw_flags(*m) & V) == V);
}

TEST_CASE("sim: shifts and rotates") {
    auto m = load("MOV R4, #8001H\nSHL R4, #1");
    finish(*m);
    CHECK(m->gpr(4) == 0x0002);
    CHECK(psw_flags(*m) == C);
    m = load("MOV R4, #0007H\nSHR R4, #2");
    finish(*m);
    CHECK(m->gpr(4) == 0x0001);
    CHECK(psw_flags(*m) == (C | V));  // bit 1 into C, bit 0 shifted through it
    m = load("MOV R4, #8000H\nASHR R4, #4");
    finish(*m);
    CHECK(m->gpr(4) == 0xF800);
    m = load("MOV R4, #8001H\nROL R4, #1");
    finish(*m);
    CHECK(m->gpr(4) == 0x0003);
    CHECK(psw_flags(*m) == C);
    m = load("MOV R4, #0001H\nROR R4, #1");
    finish(*m);
    CHECK(m->gpr(4) == 0x8000);
    CHECK(psw_flags(*m) == (N | C));
    m = load("MOV R4, #0100H\nPRIOR R5, R4");
    finish(*m);
    CHECK(m->gpr(5) == 7);
}

TEST_CASE("sim: bit instructions") {
    auto m = load("MOV R4, #0\nBSET R4.3\nBMOV R4.15, R4.3\nBCLR R4.3");
    finish(*m);
    CHECK(m->gpr(4) == 0x8000);
    CHECK(psw_flags(*m) == N);  // BCLR of a set bit
    m = load("MOV R4, #1\nBAND R4.0, R4.1");
    finish(*m);
    CHECK(m->gpr(4) == 0);
    CHECK(psw_flags(*m) == (V | N));
    m = load("MOV R4, #1234H\nBFLDH R4, #0F0H, #0A0H\nBFLDL R4, #0FH, #0FH");
    finish(*m);
    CHECK(m->gpr(4) == 0xA23F);
    // Bit-addressable RAM at 0FD00H.
    m = load("BSET 0FD02H.5\nMOV R4, 0FD02H");
    finish(*m);
    CHECK(m->gpr(4) == 0x0020);
    m = load("MOV R4, #4\nJBC R4.2, L1\nMOV R5, #1\nL1: JNB R4.2, L2\nMOV R5, #2\nL2: NOP");
    finish(*m);
    CHECK(m->gpr(4) == 0);
    CHECK(m->gpr(5) == 0);
}

TEST_CASE("sim: an explicit PSW write takes precedence over the flags") {
    // POP sets N, Z and E from the value popped, MOV from the value moved;
    // with PSW as the destination the value written is what stays.
    auto m = load("MOV R4, #0008H\nPUSH R4\nMOV R5, #1\nPOP PSW");
    finish(*m);
    CHECK(psw_flags(*m) == Z);  // not cleared from 0008H
    m = load("MOV R4, #0\nPUSH R4\nPOP PSW");
    finish(*m);
    CHECK(psw_flags(*m) == 0);  // not Z from 0000H
    m = load("MOV R4, #0\nMOV R5, #0FFFFH\nMOV PSW, R4");
    finish(*m);
    CHECK(psw_flags(*m) == 0);
    m = load("MOV R4, #0\nMOVB RL5, #80H\nMOVB 0FF10H, RL4");
    finish(*m);
    CHECK(psw_flags(*m) == 0);
    // BCLR sets N for a bit that was set, but the PSW it writes is the old
    // one with Z cleared.
    m = load("MOV R4, #0\nBCLR PSW.3");
    finish(*m);
    CHECK(psw_flags(*m) == 0);
    m = load("MOV R4, #0\nBSET PSW.1");
    finish(*m);
    CHECK(psw_flags(*m) == (Z | C));
    // Other destinations still get their flags.
    m = load("MOV R4, #0\nPUSH R4\nPOP R6");
    finish(*m);
    CHECK(psw_flags(*m) == Z);
}

TEST_CASE("sim: addressing modes") {
    auto m = load(
        "MOV R0, #0FC40H\n"
        "MOV R4, #1111H\nMOV [R0], R4\n"
        "MOV R4, #2222H\nMOV [-R0], R4\n"  // R0 = 0FC3EH
        "MOV R5, [R0+]\n"                  // 2222H, R0 = 0FC40H
        "MOV R6, [R0]\n"                   // 1111H
        "MOV R7, [R0+#-2]\n"               // 2222H
        "MOV R1, #0FC40H\nADD R6, [R1+]\n"  // R6 = 2222H, R1 = 0FC42H
        "MOV R8, 0FC3EH\n");
    finish(*m);
    CHECK(m->gpr(0) == 0xFC40);
    CHECK(m->gpr(5) == 0x2222);
    CHECK(m->gpr(6) == 0x2222);
    CHECK(m->gpr(7) == 0x2222);
    CHECK(m->gpr(1) == 0xFC42);
    CHECK(m->gpr(8) == 0x2222);
}

TEST_CASE("sim: CMPI and CMPD loops") {
    auto m = load("MOV R4, #0\nL: CMPI1 R4, #9\nJMPR cc_NE, L");
    finish(*m);
    CHECK(m->gpr(4) == 10);
}

TEST_CASE("sim: register banks through CP") {
    auto m = load("MOV R0, #1\nMOV CP, #0FB00H\nMOV R0, #2\nMOV R1, 0FC00H");
    finish(*m);
    CHECK(m->gpr(0) == 2);
    CHECK(m->gpr(1) == 1);
    CHECK(m->peek16(0xFB00) == 2);
}

TEST_CASE("sim: calls, returns and the stack") {
    auto m = load(
        "MOV R4, #0\nCALLA cc_UC, SUB1\nCALLR SUB1\nCALLS 0, SUB2\nPUSH R4\nPOP R5\nJMPR cc_UC, DONE\n"
        "SUB1: ADD R4, #1\nRET\n"
        "SUB2: ADD R4, #10H\nRETS\n");
    finish(*m);
    CHECK(m->gpr(4) == 0x12);
    CHECK(m->gpr(5) == 0x12);
    CHECK(m->sfr_get(reg::SP) == 0xFC00);
}

TEST_CASE("sim: DPP paging and EXTP/EXTS") {
    auto m = load(
        "MOV DPP1, #3\n"             // page 3 (0C000H..0FFFFH) through DPP1
        "MOV R4, #5A5AH\nMOV 7C00H, R4\n"  // 7C00H via DPP1 -> 0FC00H
        "EXTP #3, #1\nMOV R5, 3C02H\n"     // page 3: 0FC02H
        "EXTS #0, #1\nMOV R6, 0FC00H\n");
    finish(*m);
    CHECK(m->peek16(0xFC00) == 0x5A5A);
    CHECK(m->gpr(6) == 0x5A5A);
}

TEST_CASE("sim: undefined opcode and stack overflow traps") {
    // An undefined opcode enters the class B trap at 28H with UNDOPC set.
    auto m = load("DW 008BH\nNOP");  // 8BH is not an opcode
    m->run(1);  // the undefined word
    m->step();  // enters the trap
    CHECK(m->pc() == 0x28);
    CHECK(m->sfr_get(reg::TFR) == 0x0080);
    // Stack overflow traps to 10H after the push.
    m = load("MOV STKOV, #0FBFEH\nPUSH R0\nPUSH R0\n");
    m->run(3);
    m->step();
    CHECK(m->pc() == 0x10);
    CHECK((m->sfr_get(reg::TFR) & 0x4000) != 0);
    CHECK((m->psw() >> 12) == 15);
}

TEST_CASE("sim: TRAP and RETI") {
    auto m = load("BSET IEN\nMOV R4, #0\nTRAP #20H\nADD R4, #1\nJMPR cc_UC, DONE\n",
                  "VEC SECTION CODE AT 80H\nADD R4, #10H\nRETI\nVEC ENDS\n");
    finish(*m);
    CHECK(m->gpr(4) == 0x11);
    CHECK((m->psw() & 0x800) != 0);
    CHECK(m->sfr_get(reg::SP) == 0xFC00);
}

TEST_CASE("sim: interrupt priorities and EXT sequences") {
    // Two requests: T3 at level 5 and T2 at level 9. The handler for T2
    // runs first; each records its order.
    auto m = load(
        "MOV R4, #0\n"
        "MOV T3IC, #0D4H\n"  // IR, IE, ILVL 5
        "MOV T2IC, #0E4H\n"  // IR, IE, ILVL 9
        "ATOMIC #2\nBSET IEN\nNOP\n"
        "NOP\nNOP\n",
        "V2 SECTION CODE AT 88H\nJMPR cc_UC, H2\nV2 ENDS\n"
        "V3 SECTION CODE AT 8CH\nJMPR cc_UC, H3\nV3 ENDS\n"
        "HND SECTION CODE AT 100H\nH2: SHL R4, #4\nADD R4, #2\nRETI\n"
        "H3: SHL R4, #4\nADD R4, #3\nRETI\nHND ENDS\n");
    finish(*m);
    CHECK(m->gpr(4) == 0x23);
    CHECK((m->sfr_get(0xFF60) & 0x80) == 0);
}

TEST_CASE("sim: PEC transfer") {
    // Level 14 group 0 uses PEC channel 0: one word moves per request.
    auto m = load(
        "MOV R4, #1234H\nMOV 0FC80H, R4\n"
        "MOV R4, #0FC80H\nMOV 0FCE0H, R4\n"  // SRCP0
        "MOV R4, #0FC90H\nMOV 0FCE2H, R4\n"  // DSTP0
        "MOV PECC0, #0202H\n"                // word, increment destination, count 2
        "BSET IEN\nMOV T2IC, #0F8H\nNOP\nNOP\n");
    finish(*m);
    CHECK(m->peek16(0xFC90) == 0x1234);
    CHECK(m->peek16(0xFCE2) == 0xFC92);
    CHECK((m->sfr_get(reg::PECC0) & 0xFF) == 1);
    CHECK((m->sfr_get(0xFF60) & 0x80) == 0);  // the request was served
}

TEST_CASE("sim: watchdog resets the CPU unless serviced or disabled") {
    auto m = load("L: JMPR cc_UC, L");
    m->run(70000);  // 65536 * 2 cycles at fCPU/2
    CHECK((m->sfr_get(reg::WDTCON) & 0x2) == 0x2);  // WDTR
    m = load("DISWDT\nEINIT\nL: JMPR cc_UC, L");
    m->run(100000);
    CHECK((m->sfr_get(reg::WDTCON) & 0x2) == 0);
    CHECK(m->instructions() == 100000);
}

TEST_CASE("sim: SRST and EINIT reset flags") {
    auto m = load("EINIT\nSRST");
    m->run(2);
    CHECK(m->pc() == 0);
    CHECK((m->sfr_get(reg::WDTCON) & 0x1E) == 0x04);  // SWR only
    m = load("EINIT");
    m->run(1);
    CHECK((m->sfr_get(reg::WDTCON) & 0x1C) == 0);
}

TEST_CASE("sim: watchdog and SRST resets are logged") {
    // An endless loop that never services the watchdog: a reset loop.
    auto m = load("L: JMPR cc_UC, L");
    m->run(70000);  // 4 cycles each; a timeout every 65536 * 2 cycles
    REQUIRE(m->resets().size() == 2);
    CHECK(m->reset_total() == 2);
    const auto& r = m->resets()[0];
    CHECK(r.kind == Machine::ResetKind::Watchdog);
    CHECK(r.cycle == 65536u * 2);
    CHECK(r.pc == 0);
    CHECK(!r.einit);
    CHECK(m->resets()[1].cycle - r.cycle == 65536u * 2);

    // Loading a snapshot drops the resets after it; running again logs them again.
    m = load("L: JMPR cc_UC, L");
    m->run(10);
    const Snapshot s = m->save();
    m->run(40000);
    CHECK(m->reset_total() == 1);
    m->load(s);
    CHECK(m->resets().empty());
    CHECK(m->reset_total() == 0);
    m->run(40000);
    CHECK(m->reset_total() == 1);

    m = load("EINIT\nNOP\nSRST");
    m->run(3);
    REQUIRE(m->resets().size() == 1);
    CHECK(m->resets()[0].kind == Machine::ResetKind::Software);
    CHECK(m->resets()[0].pc == 4 + 2);  // the SRST
    CHECK(m->resets()[0].einit);
    // A power-on reset starts the log again; a hardware reset is not logged.
    m->reset(Machine::ResetKind::Hardware);
    CHECK(m->reset_total() == 1);
    m->reset(Machine::ResetKind::PowerOn);
    CHECK(m->resets().empty());
}

TEST_CASE("sim: stop_on_reset stops at the reset vector") {
    auto m = load("NOP\nNOP\nSRST");
    m->stop_on_reset = true;
    CHECK(m->run(100) == Stop::Reset);
    CHECK(m->pc() == 0);
    CHECK(m->instructions() == 3);
    CHECK(std::string(stop_name(Stop::Reset)) == "reset");
    m = load("L: JMPR cc_UC, L");
    m->stop_on_reset = true;
    CHECK(m->run(1000000) == Stop::Reset);
    CHECK(m->cycles() == 65536u * 2);
}

TEST_CASE("sim: snapshots restore the exact state") {
    auto m = load("MOV R4, #0\nL: ADD R4, #3\nPUSH R4\nPOP R5\nJMPR cc_UC, L");
    m->run(100);
    const Snapshot s = m->save();
    m->run(1000);
    const std::uint16_t r4 = m->gpr(4);
    const std::uint64_t cycles = m->cycles();
    m->load(s);
    CHECK(m->instructions() == 100);
    m->run(1000);
    CHECK(m->gpr(4) == r4);
    CHECK(m->cycles() == cycles);
}

TEST_CASE("sim: unmodelled SFRs are logged once") {
    auto m = load("MOV R4, 0FEB0H\nMOV R4, 0FEB0H\nMOV 0FEB0H, R4");
    finish(*m);
    REQUIRE(m->unmodelled().size() == 2);
    CHECK(m->unmodelled()[0].address == 0xFEB0);
    CHECK(!m->unmodelled()[0].write);
    CHECK(m->unmodelled()[0].pc == 0);
    CHECK(m->unmodelled()[1].write);
}

TEST_CASE("sim: chip selects route the external bus") {
    Board b = simple_board(std::vector<std::uint8_t>(0x10000, 0xFF));
    auto latch = std::make_shared<Latch>("latch");
    b.chip_selects[3] = latch;
    Machine m(std::move(b));
    m.sfr_set(reg::ADDRSEL1 + 4, 0x00A0);  // ADDRSEL3: 4 KB at 0A000H
    m.sfr_set(reg::BUSCON1 + 4, 0x0400);   // BUSACT3
    m.write8(0xA000, 0x5A);
    CHECK(latch->value == 0x5A);
    CHECK(m.describe(0xA000) == "CS3:latch");
    CHECK(m.describe(0xB000) == "CS0:rom");
}

TEST_CASE("sim: the cached memory map follows chip select changes and snapshot loads") {
    Board b = simple_board(std::vector<std::uint8_t>(0x10000, 0xFF));
    auto latch = std::make_shared<Latch>("latch");
    b.chip_selects[3] = latch;
    Machine m(std::move(b));
    const Snapshot unmapped = m.save();
    const std::uint8_t before = latch->value;
    CHECK(m.read8(0xA000) == 0xFF);  // CS0's ROM, now cached for the block
    m.sfr_set(reg::ADDRSEL1 + 4, 0x00A0);
    m.sfr_set(reg::BUSCON1 + 4, 0x0400);
    m.write8(0xA000, 0x5A);
    CHECK(latch->value == 0x5A);
    const Snapshot mapped = m.save();
    m.load(unmapped);
    m.write8(0xA000, 0x33);  // the ROM again: the latch is not written
    CHECK(latch->value == before);
    m.load(mapped);
    m.write8(0xA000, 0x44);
    CHECK(latch->value == 0x44);
}

TEST_CASE("sim: the ignored 4th byte of reg,#data8 forms (\"xx\")") {
    // ADDB/ADDCB/SUBB/SUBCB/CMPB/XORB/ANDB/ORB/MOVB reg,#data8 are
    // "op RR ## xx" in the Infineon manual: the CPU ignores the 4th byte and
    // the Bosch compiler emits 0FFH there. Every value must decode and run the
    // same; the assembler keeps writing 00H.
    struct Case { std::uint8_t op; std::uint16_t r0; };
    const Case cases[] = {{0x07, 0x128E}, {0x17, 0x128E}, {0x27, 0x12DA}, {0x37, 0x12DA}, {0x47, 0x1234},
                          {0x57, 0x126E}, {0x67, 0x1210}, {0x77, 0x127E}, {0xE7, 0x125A}};
    for (const Case& c : cases) {
        for (std::uint8_t x : {std::uint8_t{0x00}, std::uint8_t{0xFF}, std::uint8_t{0x12}}) {
            CAPTURE(int(c.op));
            CAPTURE(int(x));
            const std::uint8_t insn[4] = {c.op, 0xF0, 0x5A, x};
            auto d = oc166::dis::decode(insn, 4);
            REQUIRE(d);
            CHECK(d->size == 4);
            std::vector<std::uint8_t> img = {0xE6, 0xF0, 0x34, 0x12,  // MOV R0,#1234H
                                             c.op, 0xF0, 0x5A, x,     // <op> RL0,#5AH
                                             0x0D, 0xFF};             // JMPR cc_UC,$
            img.resize(0x1000, 0xFF);
            Machine m(simple_board(img));
            m.step();
            m.step();
            CHECK(m.gpr(0) == c.r0);
            CHECK(m.pc() == 8);                 // no class B trap
            CHECK(m.sfr_get(reg::TFR) == 0);
        }
    }
}

TEST_CASE("sim: the fast path executes like the generic one") {
    // Random instances of the forms the fast path handles (and others), run
    // with and without it from the same random state; everything compared.
    // The fast machine runs through run() (bursts), the other step by step.
    std::mt19937 rng(166);
    auto rnd = [&](std::uint32_t n) { return static_cast<std::uint32_t>(rng() % n); };
    auto make = [] {
        Board b = simple_board(std::vector<std::uint8_t>(0x100, 0));
        b.chip_selects[0] = std::make_shared<Ram>("ram", 0x20000, 0x1FFFF);
        return std::make_unique<Machine>(std::move(b));
    };
    auto fast = make(), slow = make();
    slow->fast_path = false;
    const std::vector<std::string> wanted = {"ADD", "ADDB", "ADDC", "ADDCB", "SUB", "SUBB", "SUBC", "SUBCB",
                                             "CMP", "CMPB", "AND", "ANDB", "OR", "ORB", "XOR", "XORB",
                                             "MOV", "MOVB", "MOVBZ", "MOVBS", "SHL", "SHR", "ASHR", "ROL",
                                             "ROR", "JMPR", "JMPA", "CALLS", "CALLA", "CALLR", "RETS",
                                             "RET", "PUSH", "POP", "JB", "JNB", "NOP", "JMPS", "MUL", "MULU",
                                             "BSET", "BCLR", "ATOMIC", "EXTR", "EXTP", "EXTPR", "EXTS", "EXTSR"};
    // EXT instructions to put before some of them.
    std::vector<std::array<std::uint8_t, 4>> exts;
    while (exts.size() < 64) {
        std::array<std::uint8_t, 4> e;
        for (auto& x : e) x = static_cast<std::uint8_t>(rnd(256));
        auto d = oc166::dis::decode(e.data(), 4);
        if (d && std::string(d->mnemonic()).rfind("EXT", 0) == 0) exts.push_back(e);
    }
    int ran = 0;
    for (int sample = 0; sample < 200000 && ran < 30000; ++sample) {
        std::uint8_t code[4];
        for (auto& x : code) x = static_cast<std::uint8_t>(rnd(256));
        // Fixed encodings that random bytes rarely hit: RETS, RET, CALLS,
        // CALLR, CALLA, PUSH, POP (other fields random).
        static const std::uint8_t firsts[] = {0xDB, 0xCB, 0xDA, 0xBB, 0xCA, 0xEC, 0xFC};
        if (rnd(4) == 0) {
            code[0] = firsts[rnd(7)];
            if (code[0] == 0xDB || code[0] == 0xCB) code[1] = 0;
            if (code[0] == 0xEC || code[0] == 0xFC) code[1] = static_cast<std::uint8_t>(0xF0 | rnd(16));
            if (code[0] == 0xCA) code[1] = static_cast<std::uint8_t>(rnd(16) << 4);
        }
        auto insn = oc166::dis::decode(code, 4);
        if (!insn || std::find(wanted.begin(), wanted.end(), std::string(insn->mnemonic())) == wanted.end()) continue;
        ++ran;
        // The same random state in both: RAM, internal RAM, CP, DPPs, PSW.
        std::vector<std::uint8_t> ram(0x2000), iram(0xFE00 - 0xF600);
        for (auto& x : ram) x = static_cast<std::uint8_t>(rnd(256));
        for (auto& x : iram) x = static_cast<std::uint8_t>(rnd(256));
        const std::uint16_t cp = static_cast<std::uint16_t>(0xF600 + 2 * rnd((0xFDE0 - 0xF600) / 2));
        std::uint16_t dpp[4];
        for (auto& d : dpp) d = static_cast<std::uint16_t>(rnd(4) == 0 ? 3 : rnd(8));
        const std::uint16_t psw = static_cast<std::uint16_t>(rnd(32));
        const std::uint16_t sp = static_cast<std::uint16_t>(rnd(2) ? 0xFC00 : 0xF700 + 2 * rnd(0x300));
        const bool with_ext = rnd(3) == 0;
        const auto& ext = exts[rnd(static_cast<std::uint32_t>(exts.size()))];
        // Registers often point at word-aligned RAM through a DPP.
        std::uint16_t regs[16];
        static const std::uint16_t edges[] = {0, 1, 0x7F, 0x80, 0xFF, 0x7FFF, 0x8000, 0xFFFF};
        for (auto& r : regs) {
            const std::uint32_t k = rnd(8);
            r = static_cast<std::uint16_t>(k < 4   ? (rnd(4) << 14) | (rnd(0x2000) & ~1u)
                                           : k < 6 ? edges[rnd(8)]
                                                   : rnd(0x10000));
        }
        // Edge values in RAM and internal RAM words too.
        for (int i = 0; i < 64; ++i) {
            const std::uint16_t e = edges[rnd(8)];
            const std::size_t at = rnd(static_cast<std::uint32_t>(ram.size() / 2)) * 2;
            ram[at] = static_cast<std::uint8_t>(e);
            ram[at + 1] = static_cast<std::uint8_t>(e >> 8);
            const std::size_t ai = rnd(static_cast<std::uint32_t>(iram.size() / 2)) * 2;
            iram[ai] = static_cast<std::uint8_t>(e);
            iram[ai + 1] = static_cast<std::uint8_t>(e >> 8);
        }
        for (Machine* m : {fast.get(), slow.get()}) {
            m->reset(Machine::ResetKind::PowerOn);
            m->poke(0x4000, ram.data(), ram.size());
            m->poke(0xF600, iram.data(), iram.size());
            m->sfr_set(reg::CP, cp);
            for (int i = 0; i < 4; ++i) m->sfr_set(reg::DPP0 + 2 * i, dpp[i]);
            for (int i = 0; i < 16; ++i) m->set_gpr(i, regs[i]);
            m->set_psw(psw);
            m->sfr_set(reg::SP, sp);
            m->set_csp(0);
            if (with_ext) {
                m->poke(0x00FC, ext.data(), 4);
                m->poke(0x0100, code, 4);
                m->set_ip(0x00FC);
            } else {
                m->poke(0x0100, code, 4);
                m->set_ip(0x0100);
            }
            // The next instruction too, from the cache. run() counts
            // instructions, not trap entries: step to the same count.
            const std::uint64_t n = with_ext ? 3 : 2;
            if (m == fast.get()) {
                m->run(n);
            } else {
                for (int guard = 0; guard < 16 && m->instructions() < n; ++guard)
                    if (m->step() != Stop::None) break;
            }
        }
        CAPTURE(std::string(insn->mnemonic()));
        CAPTURE((code[0] | code[1] << 8 | code[2] << 16 | static_cast<std::uint32_t>(code[3]) << 24));
        CHECK(fast->pc() == slow->pc());
        CHECK(fast->cycles() == slow->cycles());
        CHECK(fast->instructions() == slow->instructions());
        CHECK(fast->psw() == slow->psw());
        const Snapshot a = fast->save(), b = slow->save();
        if (a.data != b.data) {
            std::size_t i = 0;
            while (i < a.data.size() && i < b.data.size() && a.data[i] == b.data[i]) ++i;
            MESSAGE("first difference at ", i, " of ", a.data.size(), "/", b.data.size());
        }
        CHECK(a.data == b.data);
    }
    CHECK(ran >= 30000);
}

TEST_CASE("sim: bus timing charges external accesses by BUSCONx") {
    // Word read, word write and byte read on CS3 (4 KB at 0A000H, DPP2 = 2).
    const std::string prog = "MOV R4, 0A000H\nMOV 0A002H, R4\nMOVB RL4, 0A004H";
    auto run = [&](bool timing, std::uint16_t buscon0, std::uint16_t buscon3) {
        auto m = load(prog);
        m->set_chip_select(3, std::make_shared<Ram>("ram", 0x1000, 0xFFF));
        m->sfr_set(reg::ADDRSEL1 + 4, 0x00A0);
        m->sfr_set(reg::BUSCON0, buscon0);
        m->sfr_set(reg::BUSCON1 + 4, buscon3);
        m->bus_timing = timing;
        finish(*m);
        return m->cycles();
    };
    // BUSCON: BUSACT 0400H, BTYP 16-bit demux 0080H, MTTC (no tri-state state) 0020H, MCTC in bits 0-3.
    const std::uint16_t fast16 = 0x04AF;      // 2 states per cycle
    const std::uint64_t base = run(false, fast16, fast16);
    CHECK(run(false, 0x0000, 0x0400) == base);  // off: BUSCON makes no difference
    CHECK(run(true, fast16, fast16) == base + 3 * 2);
    // 2 wait states (MCTC 0DH) + tri-state state (MTTC 0): 5 states per access.
    CHECK(run(true, fast16, 0x048D) == base + 3 * 5);
    // 8-bit bus (BTYP 00): a word takes two cycles of 2 states.
    CHECK(run(true, fast16, 0x042F) == base + 2 * 2 + 2 * 2 + 2);
    // Code on CS0 with one wait state: +1 per instruction word fetched
    // (3 two-word instructions and the JMPR of DONE once = 7 words).
    CHECK(run(true, 0x04AE, fast16) == base + 3 * 2 + 7);
}

TEST_CASE("sim: bus timing also charges instructions run in bursts") {
    // run() executes decode-cached fast forms back to back (run_burst);
    // with bus_timing on they must still pay their bus cycles.
    auto run = [](bool timing) {
        auto m = load("L: MOV R4, 0A000H\nJMPR cc_UC, L\n");
        m->set_chip_select(3, std::make_shared<Ram>("ram", 0x1000, 0xFFF));
        m->sfr_set(reg::ADDRSEL1 + 4, 0x00A0);
        m->sfr_set(reg::BUSCON0, 0x04AF);         // code: 2 states per word, no extra
        m->sfr_set(reg::BUSCON1 + 4, 0x048D);     // 5 states per access
        m->bus_timing = timing;
        m->run(1000);
        return m->cycles();
    };
    // 1000 instructions alternate MOV / JMPR: 500 reads of 5 states each.
    CHECK(run(true) - run(false) == 500 * 5);
}
