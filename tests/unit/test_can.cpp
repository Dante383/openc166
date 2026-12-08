// SPDX-License-Identifier: MIT
// The on-chip CAN controller (82527 style).
#include "doctest.h"
#include "helpers.hpp"

#include "sim/can.hpp"
#include "sim/debug.hpp"
#include "sim/peripherals.hpp"

#include <memory>

using namespace oc166::sim;

namespace {

// A program at 0 on a C167 with one CAN controller at 0EF00H (XP0). R1
// points to the controller.
std::unique_ptr<Machine> load(const std::string& body) {
    std::string src = "$MOD167\n$SEGMENTED\n$INCLUDE(REG167.INC)\nCODE0 SECTION CODE AT 0\nDISWDT\nEINIT\n"
                      "MOV R1, #0EF00H\n" +
                      body + "\nDONE: JMPR cc_UC, DONE\nCODE0 ENDS\n END\n";
    auto r = test::run(src);
    if (!r.ok())
        for (const auto& d : r.diagnostics) MESSAGE(oc166::format_diagnostic(d));
    REQUIRE(r.ok());
    auto img = oc166::flat_image(r, 0);
    img.bytes.resize(0x10000, 0xFF);
    Board b = simple_board(img.bytes);
    add_c167_peripherals(b);
    b.internal.push_back({0xEF00, 0x100, Region::kAlways, std::make_shared<Can>("CAN1", 0xEF00, 0xF186)});
    return std::make_unique<Machine>(std::move(b));
}

CanFrame frame(std::uint32_t id, std::vector<std::uint8_t> data, bool ext = false) {
    CanFrame f;
    f.id = id;
    f.extended = ext;
    f.dlc = static_cast<std::uint8_t>(data.size());
    for (std::size_t i = 0; i < data.size(); ++i) f.data[i] = data[i];
    return f;
}

// 2 quanta of 2 clocks, 12 quanta a bit: 48 cycles, 520833 bit/s at 25 MHz.
const char* kBtr = "MOV R0, #3601H\nMOV [R1+#4], R0\n";

// Object 1 transmits ID 123H with AAH BBH.
const char* kTxObject =
    "MOV R0, #5595H\nMOV [R1+#10H], R0\n"  // MCR1: MSGVAL, the rest reset
    "MOV R0, #6024H\nMOV [R1+#12H], R0\n"  // UAR1: 123H
    "MOV R0, #0\nMOV [R1+#14H], R0\n"
    "MOV R0, #0AA28H\nMOV [R1+#16H], R0\n"  // MCFG1: DLC 2, DIR; data 0
    "MOVB RL0, #0BBH\nMOVB [R1+#18H], RL0\n";

}  // namespace

TEST_CASE("CAN: a transmit object sends its frame at the BTR rate") {
    auto m = load(std::string(kBtr) + kTxObject +
                  "MOV R0, #0\nMOV [R1], R0\n"           // CSR: out of INIT
                  "MOV R0, #0E6FFH\nMOV [R1+#10H], R0\n"  // TXRQ, NEWDAT
                  "W: MOV R2, [R1+#10H]\nAND R2, #3000H\nCMP R2, #1000H\nJMPR cc_NE, W\n"
                  "MOV R3, [R1]\nMOV R4, [R1+#10H]\n");
    auto* can = find_can(*m, 1);
    REQUIRE(can);
    m->run(5000);
    CHECK(can->bitrate(*m) == 520833);
    const auto out = can->take_output();
    REQUIRE(out.size() == 1);
    CHECK(out[0] == frame(0x123, {0xAA, 0xBB}));
    // 63 bits of 48 cycles.
    CHECK(can->frame_cycles(*m, out[0]) == 63 * 48);
    CHECK(m->cycles() > 63 * 48);
    CHECK(m->gpr(3) == 0x0800);  // TXOK
    CHECK(m->gpr(4) == 0x5595);  // TXRQ and NEWDAT reset again
    CHECK(can->take_output().empty());

    // A remote frame for 123H makes the object send again.
    CanFrame rtr;
    rtr.id = 0x123;
    rtr.remote = true;
    rtr.dlc = 2;
    can->receive(*m, rtr);
    m->run(5000);
    const auto again = can->take_output();
    REQUIRE(again.size() == 1);
    CHECK(again[0] == frame(0x123, {0xAA, 0xBB}));
}

TEST_CASE("CAN: an extended remote frame from a receive object") {
    auto m = load(std::string(kBtr) +
                  "MOV R0, #5595H\nMOV [R1+#10H], R0\n"
                  "MOV R0, #3412H\nMOV [R1+#12H], R0\n"  // UAR1
                  "MOV R0, #0A856H\nMOV [R1+#14H], R0\n"  // LAR1
                  "MOVB RL0, #34H\nMOVB [R1+#16H], RL0\n"  // MCFG1: DLC 3, XTD, receive
                  "MOV R0, #0\nMOV [R1], R0\n"
                  "MOV R0, #0E7FFH\nMOV [R1+#10H], R0\n");  // TXRQ
    m->run(5000);
    const auto out = find_can(*m, 1)->take_output();
    REQUIRE(out.size() == 1);
    CHECK(out[0].extended);
    CHECK(out[0].remote);
    CHECK(out[0].dlc == 3);
    CHECK(out[0].id == ((0x12u << 21) | (0x34u << 13) | (0x56u << 5) | (0xA8u >> 3)));
}

TEST_CASE("CAN: reception through the global mask, INTID and the interrupt request") {
    auto m = load(std::string(kBtr) +
                  "MOV R0, #1FFFH\nMOV [R1+#6], R0\n"     // GMS: ID20..18 do not matter
                  "MOV R0, #5599H\nMOV [R1+#20H], R0\n"   // MCR2: MSGVAL, RXIE
                  "MOV R0, #00FCH\nMOV [R1+#22H], R0\n"   // UAR2: 7E0H
                  "MOV R0, #0080H\nMOV [R1+#26H], R0\n"   // MCFG2: receive
                  "MOV R0, #0002H\nMOV [R1], R0\n"        // CSR: IE
                  "L: JMPR cc_UC, L\n");
    auto* can = find_can(*m, 1);
    m->run(1000);
    can->receive(*m, frame(0x7D0, {9}));  // no object takes it
    can->receive(*m, frame(0x7E3, {1, 2, 3}));
    m->run(100);
    CHECK(can->unmatched() == 1);
    CHECK(m->peek16(0xEF20) == 0x569A);  // NEWDAT, MSGVAL, RXIE, INTPND
    CHECK(m->peek16(0xEF22) == 0x60FC);  // the identifier received: 7E3H
    CHECK(m->peek8(0xEF26) == 0x30);     // DLC 3
    CHECK(m->peek8(0xEF27) == 1);
    CHECK(m->peek8(0xEF29) == 3);
    CHECK(m->peek8(0xEF02) == 4);  // INTID: object 2
    CHECK((m->sfr_get(0xF186) & 0x80) != 0);  // XP0IR

    // A second frame before the CPU took the first: MSGLST.
    can->receive(*m, frame(0x7E0, {4}));
    m->run(100);
    CHECK(m->peek16(0xEF20) == 0x5A9A);
    // Clearing INTPND clears INTID.
    m->write16(0xEF20, 0xFFFD);
    CHECK(m->peek8(0xEF02) == 0);
}

TEST_CASE("CAN: object 15 also uses the last-message mask") {
    auto m = load(std::string(kBtr) +
                  "MOV R0, #0FFFFH\nMOV [R1+#6], R0\n"     // GMS: every bit matters
                  "MOV R0, #00FFH\nMOV [R1+#0CH], R0\n"    // UMLM: only ID28..21
                  "MOV R0, #5595H\nMOV [R1+#0F0H], R0\n"   // MCR15: MSGVAL
                  "MOV R0, #0010H\nMOV [R1+#0F2H], R0\n"   // UAR15: 080H
                  "MOV R0, #0080H\nMOV [R1+#0F6H], R0\n"
                  "MOV R0, #0\nMOV [R1], R0\n"
                  "L: JMPR cc_UC, L\n");
    auto* can = find_can(*m, 1);
    m->run(1000);
    can->receive(*m, frame(0x085, {7}));
    m->run(100);
    CHECK(can->unmatched() == 0);
    CHECK(m->peek8(0xEFF7) == 7);
    CHECK(m->peek16(0xEFF2) == 0xA010);  // 085H
}

TEST_CASE("CAN: host frames are replayed by reverse execution") {
    auto m = load(std::string(kBtr) +
                  "MOV R0, #0FFFFH\nMOV [R1+#6], R0\n"
                  "MOV R0, #5595H\nMOV [R1+#20H], R0\n"
                  "MOV R0, #00FCH\nMOV [R1+#22H], R0\n"
                  "MOV R0, #0080H\nMOV [R1+#26H], R0\n"
                  "MOV R0, #0\nMOV [R1], R0\nMOV R4, #0\n"
                  "L: MOV R2, [R1+#20H]\nAND R2, #0300H\nCMP R2, #0200H\nJMPR cc_NE, L\n"
                  "MOV R0, #0FDFFH\nMOV [R1+#20H], R0\n"  // NEWDAT reset
                  "MOVB RL5, [R1+#27H]\nMOVB RH5, #0\nADD R4, R5\nJMPR cc_UC, L\n");
    auto* can = find_can(*m, 1);
    Debugger d(*m);
    d.set_checkpoint_interval(500);
    d.cont(1000);
    can->receive(*m, frame(0x7E0, {1}));
    d.cont(2000);
    const std::uint64_t after_first = m->instructions();
    REQUIRE(m->gpr(4) == 1);
    can->receive(*m, frame(0x7E0, {2}));
    d.cont(2000);
    can->receive(*m, frame(0x7E0, {4}));
    d.cont(2000);
    CHECK(m->gpr(4) == 7);
    const std::uint64_t end = m->instructions();
    d.goto_instruction(after_first);
    CHECK(m->gpr(4) == 1);
    d.goto_instruction(500);
    CHECK(m->gpr(4) == 0);
    d.goto_instruction(end);
    CHECK(m->gpr(4) == 7);
}

TEST_CASE("CAN: a controller in INIT neither sends nor receives") {
    auto m = load(std::string(kBtr) + kTxObject + "MOV R0, #0E6FFH\nMOV [R1+#10H], R0\nL: JMPR cc_UC, L\n");
    auto* can = find_can(*m, 1);
    m->run(3000);
    can->receive(*m, frame(0x123, {1}));
    m->run(3000);
    CHECK(can->take_output().empty());
    CHECK(can->unmatched() == 1);
    CHECK(m->peek16(0xEF00) == 0x0001);
}
