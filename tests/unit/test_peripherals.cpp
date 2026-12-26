// SPDX-License-Identifier: MIT
// On-chip peripherals: ASC0, the CAPCOM timers, the GPT2 timers and the A/D converter.
#include "doctest.h"
#include "helpers.hpp"

#include "sim/debug.hpp"
#include "sim/peripherals.hpp"

#include <memory>

using namespace oc166::sim;

namespace {

std::unique_ptr<Machine> load(const std::string& body) {
    std::string src = "$MOD167\n$SEGMENTED\n$INCLUDE(REG167.INC)\nCODE0 SECTION CODE AT 0\nDISWDT\nEINIT\n" + body +
                      "\nDONE: JMPR cc_UC, DONE\nCODE0 ENDS\n END\n";
    auto r = test::run(src);
    if (!r.ok())
        for (const auto& d : r.diagnostics) MESSAGE(oc166::format_diagnostic(d));
    REQUIRE(r.ok());
    auto img = oc166::flat_image(r, 0);
    img.bytes.resize(0x10000, 0xFF);
    Board b = simple_board(img.bytes);
    add_c167_peripherals(b);
    return std::make_unique<Machine>(std::move(b));
}

// 10416 baud at 25 MHz: S0BG = 74, 8N1.
const char* kAscInit = "MOV S0BG, #74\nMOV S0CON, #8011H\n";

}  // namespace

TEST_CASE("ASC0: transmit timing and output") {
    auto m = load(std::string(kAscInit) +
                  "MOV S0TBUF, #'O'\n"
                  "W1: EXTR #1\nJNB S0TBIR, W1\nEXTR #1\nBCLR S0TBIR\n"  // S0TBIC is an ESFR
                  "MOV S0TBUF, #'K'\n"
                  "W2: JNB S0TIR, W2\nBCLR S0TIR\n"
                  "W3: JNB S0TIR, W3\n");
    auto* asc = m->find_device<Asc0>();
    REQUIRE(asc);
    // Run until both frames are out: two frames of 10 bits at 32 * 75
    // cycles each, sent back to back.
    std::vector<std::uint8_t> out;
    while (out.size() < 2 && m->cycles() < 100000) {
        m->step();
        for (auto b : asc->take_output()) out.push_back(b);
    }
    CHECK(out == std::vector<std::uint8_t>{'O', 'K'});
    CHECK(asc->frame_cycles(*m) == 10 * 32 * 75);
    CHECK(m->cycles() >= 2 * 24000);
    CHECK(m->cycles() < 2 * 24000 + 100);
}

TEST_CASE("ASC0: receive, overrun and framing error") {
    auto m = load(std::string(kAscInit) + "MOV S0CON, #80D1H\n"  // FEN and OEN too
                  "L: JMPR cc_UC, L\n");
    auto* asc = m->find_device<Asc0>();
    m->run(10);
    asc->receive(*m, 0x81);
    m->run(10000);  // 24000 cycles: one frame
    CHECK(m->sfr_get(0xFEB2) == 0x81);
    CHECK((m->sfr_get(0xFF6E) & 0x80) != 0);  // S0RIR
    asc->receive(*m, 0x55);  // RIR still set: overrun
    m->run(10000);
    CHECK(m->sfr_get(0xFEB2) == 0x81);
    CHECK((m->sfr_get(0xFFB0) & 0x0400) != 0);  // OE
    CHECK((m->sfr_get(0xFF70) & 0x80) != 0);    // S0EIR
    m->sfr_set(0xFF6E, 0);
    asc->receive(*m, 0x00, true);  // a break: framing error
    m->run(10000);
    CHECK((m->sfr_get(0xFFB0) & 0x0200) != 0);  // FE
}

TEST_CASE("ASC0: 9-bit mode carries the 9th bit both ways, wake-up mode filters on it") {
    // Mode 4 (9 data bits) as the EDC15 McMess session sets it (8054H):
    // send 13EH, then receive two frames.
    auto m = load("MOV S0BG, #74\nMOV S0CON, #8054H\n"
                  "MOV S0TBUF, #13EH\n"
                  "W1: JNB S0RIR, W1\nMOV R4, S0RBUF\nBCLR S0RIR\n"
                  "W2: JNB S0RIR, W2\nMOV R5, S0RBUF\nBCLR S0RIR\n"
                  "MOV S0CON, #8055H\n"  // mode 5: wake-up
                  "W3: JNB S0RIR, W3\nMOV R6, S0RBUF\n"
                  "L: JMPR cc_UC, L\n");
    auto* asc = m->find_device<Asc0>();
    m->run(10);
    asc->receive(*m, 0xFF, false, true);
    asc->receive(*m, 0x12, false, false);
    std::vector<std::pair<std::uint16_t, std::uint32_t>> out;
    m->run(100000);
    for (auto v : asc->take_output9_with_baud()) out.push_back(v);
    REQUIRE(out.size() == 1);
    CHECK(out[0].first == 0x13E);
    CHECK(m->gpr(4) == 0x1FF);
    CHECK(m->gpr(5) == 0x012);
    // Wake-up mode ignores a frame with the 9th bit clear.
    asc->receive(*m, 0x34, false, false);
    asc->receive(*m, 0x56, false, true);
    m->run(100000);
    CHECK(m->gpr(6) == 0x156);
}

TEST_CASE("ASC0: loopback and K-line echo") {
    auto m = load(std::string(kAscInit) + "MOV S0CON, #0C011H\n"  // LB
                  "MOV S0TBUF, #5AH\nW: JNB S0RIR, W\nMOV R4, S0RBUF\n");
    m->run(20000);
    CHECK(m->gpr(4) == 0x5A);
}

TEST_CASE("ASC0: the echo is received together with the end of the transmission") {
    // The receiver samples the frame while it is on the line: when S0TIR is
    // set, S0RIR is already set too.
    auto m = load(std::string(kAscInit) + "MOV S0CON, #0C011H\n"  // LB
                  "MOV S0TBUF, #5AH\nW: JNB S0TIR, W\nMOV R5, S0RIC\nMOV R4, S0RBUF\n");
    m->run(20000);
    CHECK((m->gpr(5) & 0x80) != 0);
    CHECK(m->gpr(4) == 0x5A);
}

TEST_CASE("ASC0: host input is replayed by reverse execution") {
    auto m = load(std::string(kAscInit) +
                  "MOV R4, #0\n"
                  "L: JNB S0RIR, L\nBCLR S0RIR\nMOV R5, S0RBUF\nADD R4, R5\nJMPR cc_UC, L\n");
    auto* asc = m->find_device<Asc0>();
    Debugger d(*m);
    d.set_checkpoint_interval(500);
    d.cont(1000);
    asc->receive(*m, 1);
    d.cont(20000);
    const std::uint64_t after_first = m->instructions();
    REQUIRE(m->gpr(4) == 1);
    asc->receive(*m, 2);
    d.cont(20000);
    asc->receive(*m, 4);
    d.cont(20000);
    CHECK(m->gpr(4) == 7);
    const std::uint64_t end = m->instructions();
    d.goto_instruction(after_first);  // before the second byte arrived
    CHECK(m->gpr(4) == 1);
    d.goto_instruction(500);  // before the first
    CHECK(m->gpr(4) == 0);
    d.goto_instruction(end);
    CHECK(m->gpr(4) == 7);
    CHECK(asc->take_output().empty());
}

TEST_CASE("GPT2: T6 counts down and reloads from CAPREL") {
    // T6 at fCPU / 2^(3 + 2) = fCPU / 32, counting down, T6SR: reloads 499
    // from CAPREL on every underflow, one period = 500 * 32 cycles (the OS
    // clock of the Bosch boot ROMs). The loop counts T6IR in R4.
    auto m = load("MOV CAPREL, #499\nMOV T6, #100\nMOV T6CON, #80C3H\n"
                  "L: JNB T6IR, L\nBCLR T6IR\nADD R4, #1\nJMPR cc_UC, L\n");
    auto* g = m->find_device<Gpt2>();
    REQUIRE(g);
    m->run(4);
    const std::uint64_t c1 = m->cycles();
    const std::uint16_t v1 = g->value(*m, 1);
    CHECK(v1 <= 100);
    m->run(200);
    const std::uint64_t c2 = m->cycles();
    const std::uint16_t v2 = g->value(*m, 1);
    const auto ticks = static_cast<std::int64_t>((c2 - c1) / 32);
    CHECK(static_cast<std::int64_t>(v1) - static_cast<std::int64_t>(v2) >= ticks - 1);
    CHECK(static_cast<std::int64_t>(v1) - static_cast<std::int64_t>(v2) <= ticks + 1);
    // About 101 ticks to the first underflow, then one every 500 ticks.
    while (m->cycles() < c1 + 101 * 32 + 10 * 500 * 32 + 1000) m->run(100);
    CHECK(m->gpr(4) >= 10);
    CHECK(m->gpr(4) <= 11);
    CHECK(g->value(*m, 1) <= 499);
}

TEST_CASE("GPT2: T5 counts up and overflows to 0000H; T6 stops and holds") {
    // T5 at fCPU / 4 from 0FFF0H: overflow after 16 * 4 cycles, no reload.
    auto m = load("MOV T5, #0FFF0H\nMOV T5CON, #0040H\nMOV T6, #1234H\nMOV T6CON, #0040H\n"
                  "W: JNB T5IR, W\nBCLR T6R\nMOV R5, T6\nL: JMPR cc_UC, L\n");
    auto* g = m->find_device<Gpt2>();
    m->run(200);
    CHECK((m->sfr_get(0xFF66) & 0x80) != 0);  // T5IR
    CHECK(g->value(*m, 0) < 0x1000);           // wrapped, counting on from 0000H
    const std::uint16_t held = g->value(*m, 1);
    CHECK(held > 0x1234);
    CHECK(m->gpr(5) == held);
    m->run(100);
    CHECK(g->value(*m, 1) == held);            // stopped
    CHECK((m->sfr_get(0xFF68) & 0x80) == 0);   // no T6IR
}

TEST_CASE("GPT2: the debugger sees and sets T6 as the CPU does") {
    // sfr_peek gives the running count an instruction reads; sfr_poke of
    // T6CON stops the timer and of T6 sets a count that is held.
    auto m = load("MOV T6, #1000H\nMOV T6CON, #0040H\nL: JMPR cc_UC, L\n");
    auto* g = m->find_device<Gpt2>();
    REQUIRE(g);
    m->run(100);
    const std::uint16_t t = m->sfr_peek(0xFE48);
    CHECK(t > 0x1000);
    CHECK(t == g->value(*m, 1));
    m->sfr_poke(0xFF48, 0x0000);  // T6CON: T6R = 0
    const std::uint16_t held = m->sfr_peek(0xFE48);
    m->run(100);
    CHECK(m->sfr_peek(0xFE48) == held);
    m->sfr_poke(0xFE48, 0x1234);
    CHECK(m->sfr_peek(0xFE48) == 0x1234);
    CHECK(g->value(*m, 1) == 0x1234);
    m->sfr_poke(0xFF48, 0x0040);  // running again, from 1234H
    m->run(100);
    CHECK(m->sfr_peek(0xFE48) > 0x1234);
}

TEST_CASE("CAPCOM timers: T1 counts and overflows with reload") {
    // T1 at fCPU / 2^(4 + 3) = fCPU / 128, reload 0FF00H: overflows every
    // 256 * 128 cycles.
    auto m = load("MOV T1REL, #0FF00H\nMOV T1, #0FF00H\nOR T01CON, #4400H\nL: JMPR cc_UC, L\n");
    m->run(5);
    const std::uint64_t start = m->cycles();
    m->run(4000);  // 16000 cycles
    const std::uint16_t t1 = m->sfr_get(0xFE52);
    (void)t1;
    auto* tm = m->find_device<Capcom>();
    CHECK(tm->value(*m, 1) == 0xFF00 + (m->cycles() - start) / 128);
    CHECK((m->sfr_get(0xFF9E) & 0x80) == 0);
    m->run(5000);  // past 32768 cycles
    CHECK((m->sfr_get(0xFF9E) & 0x80) != 0);  // T1IR
    CHECK(tm->value(*m, 1) >= 0xFF00);
}

TEST_CASE("ADC: single conversion and scan") {
    auto m = load(
        "MOV ADCON, #0081H\nW1: JB ADBSY, W1\nBCLR ADCIR\nMOV R4, ADDAT\n"
        "MOV ADCON, #00A2H\n"  // auto scan from channel 2
        "W2: JNB ADCIR, W2\nBCLR ADCIR\nMOV R5, ADDAT\n"
        "W3: JNB ADCIR, W3\nBCLR ADCIR\nMOV R6, ADDAT\n"
        "W4: JNB ADCIR, W4\nBCLR ADCIR\nMOV R7, ADDAT\n");
    auto* adc = m->find_device<Adc>();
    adc->set_input(0, 0x100);
    adc->set_input(1, 0x2A0);
    adc->set_input(2, 0x3FF);
    m->run(5000);
    CHECK(m->gpr(4) == 0x12A0);
    CHECK(m->gpr(5) == 0x23FF);
    CHECK(m->gpr(6) == 0x12A0);
    CHECK(m->gpr(7) == 0x0100);
    CHECK((m->sfr_get(0xFFA0) & 0x0180) == 0);  // ADST and ADBSY clear
}

TEST_CASE("ADC: setting ADST while busy aborts and restarts") {
    // C167CR UM: "Setting bit ADST while a conversion is running, will abort
    // this conversion and start a new conversion with the parameters
    // specified in ADCON" (on ADST 0 -> 1). The scan from channel 3 is
    // aborted; the only result is the single conversion of channel 1.
    auto m = load(
        "MOV ADCON, #00A3H\n"  // auto scan from channel 3
        "BCLR ADST\n"
        "MOV ADCON, #0081H\n"  // single conversion of channel 1
        "W1: JNB ADCIR, W1\nBCLR ADCIR\nMOV R4, ADDAT\n"
        "W2: JB ADBSY, W2\nMOV R5, ADDAT\n"
        "MOV R6, #0\nW3: CMPI1 R6, #400\nJMPR cc_ULT, W3\n"  // a while longer
        "MOV R7, ADDAT\n");
    auto* adc = m->find_device<Adc>();
    adc->set_input(1, 0x2A0);
    adc->set_input(3, 0x3FF);
    m->run(5000);
    CHECK(m->gpr(4) == 0x12A0);
    CHECK(m->gpr(5) == 0x12A0);
    CHECK(m->gpr(7) == 0x12A0);  // no scan results after the restart
    CHECK((m->sfr_get(0xFF98) & 0x0080) == 0);  // ADCIR: no further conversion
    CHECK((m->sfr_get(0xFFA0) & 0x0180) == 0);
}

TEST_CASE("ASC0: a low pulse is framed at the current baud rate") {
    // 25 ms low. At 250 baud (25 MHz, S0BG = 3124) that is the start bit and
    // five data bits: 0E0H. At 10416 baud it covers the whole frame: 00H
    // with a framing error.
    auto m = load("MOV S0BG, #3124\nMOV S0CON, #8051H\nL: JMPR cc_UC, L\n");
    auto* asc = m->find_device<Asc0>();
    m->run(10);
    asc->receive_low(*m, 625000);
    m->run(10);
    CHECK((m->sfr_get(0xFF6E) & 0x80) == 0);  // the stop bit is 15 ms ahead
    m->run(100000);
    CHECK(m->sfr_get(0xFEB2) == 0xE0);
    CHECK((m->sfr_get(0xFFB0) & 0x0200) == 0);
    m->sfr_set(0xFF6E, 0);
    m->sfr_set(0xFEB4, 74);
    asc->receive_low(*m, 625000);
    m->run(10);
    CHECK(m->sfr_get(0xFEB2) == 0x00);
    CHECK((m->sfr_get(0xFFB0) & 0x0200) != 0);
}

TEST_CASE("ASC0: a low pulse completes at the stop bit sample") {
    // The 5WY14 listens for a fast init at 200 baud: 25 ms low is the start
    // bit and four data bits, 0F0H. The UART has the byte when it samples
    // the stop bit, 9.5 bit times after the falling edge (47.5 ms), not at
    // the end of the frame (50 ms), when the tester's StartCommunication
    // starts at 10400 baud.
    auto m = load("MOV S0BG, #3905\nMOV S0CON, #8011H\nL: JMPR cc_UC, L\n");  // 25 MHz: 200 baud
    auto* asc = m->find_device<Asc0>();
    m->run(10);
    asc->receive_low(*m, 625000);
    const std::uint64_t end_of_low = m->cycles();
    while ((m->sfr_get(0xFF6E) & 0x80) == 0 && m->cycles() - end_of_low < 2000000) m->run(1);
    CHECK(m->sfr_get(0xFEB2) == 0xF0);
    const std::uint64_t bit = 32 * 3906;
    const std::uint64_t after = m->cycles() - end_of_low;
    CHECK(after >= 19 * bit / 2 - 625000);
    CHECK(after < 19 * bit / 2 - 625000 + 100);
}

TEST_CASE("ASC0: a held low line reads low on RXD0 and is framed at its stop bit sample") {
    // The program samples P3 into R4 all the time; the latch of P3.11 is 0,
    // but as an input it reads the idle line: 1. 25 ms low at 10416 baud
    // (25 MHz, S0BG = 74): 00H with a framing error at the stop bit sample,
    // 9.5 bit times after the falling edge; P3.11 reads 0 until the line is
    // high again.
    auto m = load("MOV P3, #0\nMOV S0BG, #74\nMOV S0CON, #8051H\nL: MOV R4, P3\nJMPR cc_UC, L\n");
    auto* asc = m->find_device<Asc0>();
    m->run(100);
    CHECK((m->gpr(4) & 0x800) != 0);
    asc->hold_low(*m, 625000);
    const std::uint64_t edge = m->cycles();
    m->run(100);
    CHECK((m->gpr(4) & 0x800) == 0);
    CHECK(!asc->rxd_level(*m));
    while ((m->sfr_get(0xFF6E) & 0x80) == 0 && m->cycles() - edge < 100000) m->run(1);
    const std::uint64_t bit = 32 * 75;
    CHECK(m->cycles() - edge >= 19 * bit / 2);
    CHECK(m->cycles() - edge < 19 * bit / 2 + 100);
    CHECK(m->sfr_get(0xFEB2) == 0x00);
    CHECK((m->sfr_get(0xFFB0) & 0x0200) != 0);
    m->run(100);
    CHECK((m->gpr(4) & 0x800) == 0);  // still low
    m->run(300000);
    CHECK((m->gpr(4) & 0x800) != 0);
    CHECK(asc->rxd_level(*m));
    // As an output, P3.11 reads the latch.
    m->sfr_set(0xFFC6, 0x800);
    m->run(100);
    CHECK((m->gpr(4) & 0x800) == 0);
}

namespace {

// A machine looping on itself with the CAPCOM unit, set up by direct
// register writes (as the CPU would make them).
std::unique_ptr<Machine> idle_machine(const std::string& tail = "") {
    std::string src = "$MOD167\n$SEGMENTED\n$INCLUDE(REG167.INC)\nCODE0 SECTION CODE AT 0\nDISWDT\nEINIT\n"
                      "L: JMPR cc_UC, L\nCODE0 ENDS\n" + tail + " END\n";
    auto r = test::run(src);
    REQUIRE(r.ok());
    auto img = oc166::flat_image(r, 0);
    img.bytes.resize(0x10000, 0xFF);
    Board b = simple_board(img.bytes);
    add_c167_peripherals(b);
    auto m = std::make_unique<Machine>(std::move(b));
    m->run(2);
    return m;
}

}  // namespace

TEST_CASE("CAPCOM: a driven T0IN counts latch changes instead of external inputs") {
    auto m = idle_machine();
    auto* ports = m->find_device<Ports>();
    m->write16(0xFFC4, 0);
    m->write16(0xFFC6, 1);
    m->write16(0xFF50, 0x49);
    ports->set_input(*m, ports->find("P3"), 1, 1);
    CHECK(m->sfr_peek(0xFE50) == 0);
    m->write16(0xFFC4, 1);
    m->write16(0xFFC4, 1);
    CHECK(m->sfr_peek(0xFE50) == 1);
}

TEST_CASE("CAPCOM: T7IN selects falling latch edges on a driven P2.15") {
    auto m = idle_machine();
    m->write16(0xFFC0, 0);
    m->write16(0xFFC2, 0x8000);
    m->write16(0xFF20, 0x4A);
    m->write16(0xFFC0, 0x8000);
    CHECK(m->sfr_peek(0xF050) == 0);
    m->write16(0xFFC0, 0);
    CHECK(m->sfr_peek(0xF050) == 1);
    m->write16(0xFFC2, 0);
    m->write16(0xFFC0, 0x8000);
    m->write16(0xFFC0, 0);
    CHECK(m->sfr_peek(0xF050) == 1);
}

TEST_CASE("CAPCOM: a periodic compare interrupt re-armed by its handler") {
    // The 5WY19 scheduler's pattern: CC26 in compare mode 1 on T8, the
    // handler moves CC26 on by one period.
    auto m = idle_machine(
        "VEC26 SECTION CODE AT 0E8H\nJMPA cc_UC, H\nVEC26 ENDS\n"
        "HND SECTION CODE AT 200H\nH: ADD CC26, #100\nADD R4, #1\nRETI\nHND ENDS\n");
    m->write16(0xFE74, 100);     // CC26
    m->write16(0xFF26, 0x0D00);  // CCM6: CC26 compare mode 1, T8
    m->write16(0xF174, 0x0058);  // CC26IC: IE, ILVL 6
    m->write16(0xFF20, 0x4400);  // T78CON: T8 runs at fCPU / 128
    m->set_psw(0x0800);          // IEN
    const std::uint64_t start = m->cycles();
    m->run(100000);
    const std::uint64_t elapsed = m->cycles() - start;
    auto* cc = m->find_device<Capcom>();
    const std::uint64_t expected = elapsed / (100 * 128);
    CHECK(m->gpr(4) >= expected - 1);
    CHECK(m->gpr(4) <= expected + 1);
    CHECK(cc->matches(26) == m->gpr(4));
    CHECK(cc->output(26) == (cc->matches(26) % 2 == 1));
}

TEST_CASE("CAPCOM: compare mode 2 matches once per period, mode 3 drives the output") {
    auto m = idle_machine();
    auto* cc = m->find_device<Capcom>();
    m->write16(0xFE56, 0xFF00);  // T1REL: period of 256 counts
    m->write16(0xFE52, 0xFF00);  // T1
    m->write16(0xFE84, 0xFF80);  // CC2
    m->write16(0xFE86, 0xFF40);  // CC3
    m->write16(0xFF52, 0xFE00);  // CCM0: CC2 mode 2 (T1), CC3 mode 3 (T1)
    m->write16(0xFF50, 0x0000);  // T01CON: T1 stopped
    m->write16(0xFF50, 0x4000);  // T1 runs at fCPU / 8
    m->run(256 * 8 / 4 * 3 / 2);  // about 1.5 periods of 2048 cycles
    CHECK(cc->matches(2) == 2);
    CHECK(cc->matches(3) == 2);
    // CC3: set at FF40H, cleared at the overflow: 0FF00H..0FF3FH low.
    const std::uint16_t t1 = cc->value(*m, 1);
    CHECK(cc->output(3) == (t1 >= 0xFF40));
    // Rewriting CC2 within the period does not give a second match.
    m->write16(0xFE84, static_cast<std::uint16_t>(cc->value(*m, 1) + 4));
    const std::uint64_t before = cc->matches(2);
    m->run(30);
    CHECK(cc->matches(2) <= before + 1);
}

TEST_CASE("CAPCOM: capture latches the timer on an input edge") {
    auto m = idle_machine();
    auto* cc = m->find_device<Capcom>();
    m->write16(0xFF56, 0x0A00);  // CCM2: CC10 captures falling edges, T1
    m->write16(0xFF50, 0x4000);
    m->run(1000);
    cc->input_edge(*m, 10, true);  // a rising edge: ignored
    CHECK((m->sfr_get(0xFF8C) & 0x80) == 0);
    cc->input_edge(*m, 10, false);
    CHECK(m->sfr_get(0xFE94) == cc->value(*m, 1));
    CHECK((m->sfr_get(0xFF8C) & 0x80) != 0);  // CC10IR
}

TEST_CASE("SSC: master transfers with a scripted device") {
    auto m = idle_machine();
    auto* ssc = m->find_device<Ssc>();
    ssc->reply = [](std::uint16_t sent, std::uint16_t) { return static_cast<std::uint16_t>(~sent); };
    m->write16(0xF0B4, 4);         // SSCBR: a bit every 10 cycles
    m->write16(0xFFB2, 0xC007);    // SSCCON: enabled, master, 8 bits
    m->write16(0xF0B0, 0x005A);
    CHECK((m->sfr_get(0xFF72) & 0x80) != 0);  // SSCTIR at once
    CHECK((m->sfr_get(0xFF74) & 0x80) == 0);
    m->run(30);  // 80 cycles
    CHECK((m->sfr_get(0xFF74) & 0x80) != 0);  // SSCRIR
    CHECK(m->sfr_get(0xF0B2) == 0x00A5);
    CHECK(ssc->transfers() == 1);
}

TEST_CASE("ADC: the inputs are outside the chip and survive a reset") {
    auto m = load("L: JMPR cc_UC, L\n");
    auto* adc = m->find_device<Adc>();
    CHECK(adc->input(5) == 0x200);  // the default from the first power-on
    adc->set_input(5, 0x2FF);
    for (auto kind : {Machine::ResetKind::Software, Machine::ResetKind::Hardware, Machine::ResetKind::PowerOn}) {
        m->reset(kind);
        CHECK(adc->input(5) == 0x2FF);
    }
}

TEST_CASE("PWM: edge-aligned period, output, shadow and interrupt") {
    auto m = idle_machine();
    auto* pwm = m->find_device<Pwm>();
    REQUIRE(pwm);
    m->write16(0xF038, 99);      // PP0: a period of 100 clocks
    m->write16(0xFE30, 25);      // PW0: straight to the shadow while stopped
    CHECK(pwm->shadow(0) == 25);
    m->write16(0xFF30, 0x0001);  // PWMCON0: PTR0, fCPU
    const std::uint64_t start = m->cycles();
    m->run(10);
    const std::uint16_t pt = m->sfr_peek(0xF030);
    CHECK(pt == (m->cycles() - start) % 100);
    CHECK(pwm->output(*m, 0) == (pt >= 25));
    // A new width waits for the next period.
    m->write16(0xFE30, 50);
    CHECK(pwm->shadow(0) == 25);
    while (m->cycles() < start + 1050) m->step();
    CHECK(pwm->periods(0) == 10);
    CHECK(pwm->shadow(0) == 50);
    CHECK((m->sfr_get(0xFF30) & 0x1000) != 0);  // PIR0
    CHECK((m->sfr_get(0xF17E) & 0x80) == 0);    // no PIE0: no request
    // With PIE0 the next period requests the PWM interrupt.
    m->write16(0xFF30, 0x0101);
    while (m->cycles() < start + 1150) m->step();
    CHECK((m->sfr_get(0xF17E) & 0x80) != 0);  // PWMIR
}

TEST_CASE("PWM: fCPU / 64, center-aligned and single-shot modes") {
    auto m = idle_machine();
    auto* pwm = m->find_device<Pwm>();
    // Channel 1, center-aligned, PP1 = 9: 0..9 up, 9..0 down, 20 clocks.
    m->write16(0xF03A, 9);
    m->write16(0xFF32, 0x0020);  // PWMCON1: PM1
    m->write16(0xFF30, 0x0022);  // PTR1, PTI1: fCPU / 64
    const std::uint64_t start = m->cycles();
    for (int i = 0; i < 400; ++i) {
        m->step();
        const std::uint64_t k = ((m->cycles() - start) >> 6) % 20;
        const std::uint16_t want = static_cast<std::uint16_t>(k <= 9 ? k : 19 - k);
        if (m->sfr_peek(0xF032) != want) {
            CHECK(m->sfr_peek(0xF032) == want);
            break;
        }
    }
    CHECK(pwm->periods(1) == (m->cycles() - start) / (20 * 64));
    // Channel 2 in single-shot mode stops after one period, PTR2 cleared.
    m->write16(0xF03C, 49);
    m->write16(0xFF32, 0x4020);  // PS2 too
    m->write16(0xFF30, static_cast<std::uint16_t>(m->sfr_get(0xFF30) | 0x0004));
    m->run(200);
    CHECK(pwm->periods(2) == 1);
    CHECK((m->sfr_get(0xFF30) & 0x0004) == 0);
    CHECK(m->sfr_peek(0xF034) == 0);
}

TEST_CASE("PWM: snapshots keep the channels") {
    auto m = idle_machine();
    m->write16(0xF03E, 999);
    m->write16(0xFE36, 300);
    m->write16(0xFF30, 0x0008);
    m->run(700);
    const auto snap = m->save();
    const std::uint16_t pt = m->sfr_peek(0xF036);
    m->run(300);
    m->load(snap);
    CHECK(m->sfr_peek(0xF036) == pt);
}

TEST_CASE("Ports: inputs, outputs and open drain") {
    auto m = idle_machine();
    auto* ports = m->find_device<Ports>();
    REQUIRE(ports);
    const int p2 = ports->find("p2");
    REQUIRE(p2 >= 0);
    CHECK(ports->find("P9") == -1);
    m->write16(0xFFC2, 0x00FF);  // DP2: low byte outputs
    m->write16(0xFFC0, 0x1234);  // P2 latch
    ports->set_input(*m, p2, 0xABCD);
    CHECK(m->read16(0xFFC0) == 0xAB34);
    CHECK(ports->pins(*m, p2) == 0xAB34);
    // Open drain: a latched 1 lets the outside pull the pin low.
    m->write16(0xF1C2, 0x0030);  // ODP2.4, ODP2.5 (latch 1 and 1)
    ports->set_input(*m, p2, 0x0000, 0x0030);
    CHECK((m->read16(0xFFC0) & 0x30) == 0x00);
    ports->set_input(*m, p2, 0x0010, 0x0030);
    CHECK((m->read16(0xFFC0) & 0x30) == 0x10);
    // P5 is input only.
    const int p5 = ports->find("P5");
    ports->set_input(*m, p5, 0x8001);
    m->write16(0xFFA2, 0x0000);
    CHECK(m->read16(0xFFA2) == 0x8001);
    // The inputs are outside the chip: a reset keeps them.
    m->reset(Machine::ResetKind::Hardware);
    CHECK(m->read16(0xFFA2) == 0x8001);
    CHECK(m->read16(0xFFC0) == 0xABDD);  // DP2 is 0 again: all inputs
}

TEST_CASE("Ports: an unconnected pin keeps the level it drove") {
    auto m = idle_machine();
    auto* ports = m->find_device<Ports>();
    const int p2 = ports->find("P2");
    CHECK(m->read16(0xFFC0) == 0x0000);  // never driven
    m->write16(0xFFC0, 0x5555);
    m->write16(0xFFC2, 0xFFFF);
    m->write16(0xFFC2, 0x0000);  // outputs, then inputs again
    CHECK(m->read16(0xFFC0) == 0x5555);
    m->write16(0xFFC0, 0xAAAA);  // only the latch
    CHECK(m->read16(0xFFC0) == 0x5555);
    const auto snap = m->save();
    ports->set_input(*m, p2, 0x0000, 0x000F);  // driven from outside now
    CHECK(m->read16(0xFFC0) == 0x5550);
    m->load(snap);
    CHECK(m->read16(0xFFC0) == 0x5555);
    m->reset(Machine::ResetKind::Hardware);
    CHECK(m->read16(0xFFC0) == 0x0000);
}

TEST_CASE("Ports: PWM drives P7.0..P7.3 through the latch") {
    auto m = idle_machine();
    auto* ports = m->find_device<Ports>();
    auto* pwm = m->find_device<Pwm>();
    const int p7 = ports->find("P7");
    m->write16(0xFFD2, 0x0001);  // DP7.0
    m->write16(0xF038, 99);
    m->write16(0xFE30, 50);
    m->write16(0xFF32, 0x0001);  // PEN0
    m->write16(0xFF30, 0x0001);
    for (int i = 0; i < 200; ++i) {
        m->step();
        CHECK((ports->pins(*m, p7) & 1) == (pwm->output(*m, 0) ? 1 : 0));
    }
    m->write16(0xFFD0, 0x0001);  // the latch inverts the output
    CHECK((ports->pins(*m, p7) & 1) == (pwm->output(*m, 0) ? 0 : 1));
    CHECK((m->read16(0xFFD0) & 1) == 1);  // the CPU reads the latch
}

TEST_CASE("GPT1: T2 counts only while enabled and P3.7 has the selected polarity") {
    auto m = idle_machine();
    auto* p = m->find_device<Ports>();
    const int port = p->find("P3");
    m->write16(0xFF40, 0x51);  // low gate, divide by 16
    m->run(40);
    CHECK(m->sfr_peek(0xFE40) == 10);
    p->set_input(*m, port, 0x80, 0x80);
    m->run(40);
    CHECK(m->read16(0xFE40) == 10);
    m->write16(0xFF40, 0x59);  // high gate
    const auto snap = m->save();
    m->run(40);
    CHECK(m->read16(0xFE40) == 20);
    m->load(snap);
    m->run(20);
    m->sfr_poke(0xFF40, 0x19);
    m->run(40);
    CHECK(m->sfr_peek(0xFE40) == 15);
    CHECK((m->sfr_get(0xFF60) & 0x80) == 0);
}

TEST_CASE("GPT1: closing the gate cancels a pending T2 underflow, reopening resumes it") {
    auto m = idle_machine();
    auto* p = m->find_device<Ports>();
    const int port = p->find("P3");
    m->sfr_poke(0xFE40, 3);
    m->write16(0xFF40, 0xD0);  // down, low gate, divide by 8
    m->run(4);
    p->set_input(*m, port, 0x80, 0x80);
    m->run(20);
    CHECK(m->sfr_peek(0xFE40) == 1);
    CHECK((m->sfr_get(0xFF60) & 0x80) == 0);
    p->set_input(*m, port, 0, 0x80);
    m->run(6);
    CHECK(m->sfr_peek(0xFE40) == 0xFFFE);
    CHECK((m->sfr_get(0xFF60) & 0x80) != 0);
}

TEST_CASE("GPT1: T3 toggles on overflow, T4 uses its own gate and external direction") {
    auto m = idle_machine();
    auto* p = m->find_device<Ports>();
    m->write16(0xFE42, 0xFFFF);
    m->write16(0xFF42, 0x40);
    m->write16(0xFE44, 10);
    m->write16(0xFF44, 0x158);  // T4UDE, gate high
    m->run(8);
    CHECK(m->sfr_peek(0xFE42) == 3);
    CHECK((m->sfr_get(0xFF42) & 0x400) != 0);
    CHECK((m->sfr_get(0xFF62) & 0x80) != 0);
    CHECK(m->sfr_peek(0xFE44) == 10);
    p->set_input(*m, p->find("P3"), 0x20, 0x20);
    m->run(8);
    CHECK(m->sfr_peek(0xFE44) == 14);
    p->set_input(*m, p->find("P5"), 0x4000, 0x4000);
    m->run(8);
    CHECK(m->sfr_peek(0xFE44) == 10);
    m->write16(0xFF44, 0x1D8);
    m->run(8);
    CHECK(m->sfr_peek(0xFE44) == 14);
}

namespace {
// Runs until 'ic' requests an interrupt; returns the cycles it took.
std::uint64_t run_until_ir(Machine& m, Addr ic) {
    const auto start = m.cycles();
    for (int n = 0; n < 100000 && !(m.sfr_get(ic) & 0x80); ++n) m.run(1);
    REQUIRE((m.sfr_get(ic) & 0x80) != 0);
    return m.cycles() - start;
}
}  // namespace

TEST_CASE("GPT1: T3 counts T3IN edges, and its overflows clock a concatenated T4") {
    auto m = idle_machine();
    auto* p = m->find_device<Ports>();
    const int port = p->find("P3");
    m->write16(0xFE42, 0xFFFE);
    m->write16(0xFF42, 0x49);  // counter mode, rising T3IN
    m->write16(0xFF44, 0x4F);  // counter mode, any T3OTL transition
    p->set_input(*m, port, 0x40, 0x40);
    CHECK(m->read16(0xFE42) == 0xFFFF);
    p->set_input(*m, port, 0, 0x40);
    CHECK(m->read16(0xFE42) == 0xFFFF);
    p->set_input(*m, port, 0x40, 0x40);
    CHECK(m->read16(0xFE42) == 0);
    CHECK((m->sfr_get(0xFF62) & 0x80) != 0);
    CHECK((m->sfr_get(0xFF42) & 0x400) != 0);  // T3OTL
    CHECK(m->read16(0xFE44) == 1);
    // Counting down, T3 underflows and T3OTL falls: T4 counts again.
    m->write16(0xFF42, 0x4C9);
    p->set_input(*m, port, 0, 0x40);
    p->set_input(*m, port, 0x40, 0x40);
    CHECK(m->read16(0xFE42) == 0xFFFF);
    CHECK((m->sfr_get(0xFF42) & 0x400) == 0);
    CHECK(m->read16(0xFE44) == 2);
    // Software changes to T3OTL do not clock T4.
    m->write16(0xFF42, 0x4C9);
    CHECK(m->read16(0xFE44) == 2);
    // Rising T3OTL transitions only: every second underflow.
    m->write16(0xFF42, 0x0C9);
    m->write16(0xFF44, 0x4D);
    m->write16(0xFE42, 0);
    p->set_input(*m, port, 0, 0x40);
    p->set_input(*m, port, 0x40, 0x40);  // T3OTL rises
    CHECK(m->read16(0xFE44) == 3);
    m->write16(0xFE42, 0);
    p->set_input(*m, port, 0, 0x40);
    p->set_input(*m, port, 0x40, 0x40);  // T3OTL falls
    CHECK(m->read16(0xFE44) == 3);
}

TEST_CASE("GPT1: T2 reloads T3 on each overflow, T4 wins the same trigger") {
    auto m = idle_machine();
    m->write16(0xFE40, 0xFFF0);
    m->write16(0xFF40, 0x67);  // reload on any T3OTL transition (T2R does not start T2)
    m->write16(0xFE42, 0xFFFE);
    m->write16(0xFF42, 0x40);  // timer mode, f/8
    run_until_ir(*m, 0xFF62);
    CHECK((m->sfr_get(0xFF60) & 0x80) != 0);
    CHECK(m->read16(0xFE42) >= 0xFFF0);
    CHECK(m->read16(0xFE40) == 0xFFF0);
    // The period is now 16 counts of 8 cycles.
    m->sfr_set(0xFF62, 0);
    const auto period = run_until_ir(*m, 0xFF62);
    CHECK(period >= 120);
    CHECK(period <= 136);
    m->sfr_set(0xFF60, 0);
    m->sfr_set(0xFF62, 0);
    m->write16(0xFE44, 0xFF00);
    m->write16(0xFF44, 0x27);
    run_until_ir(*m, 0xFF62);
    CHECK((m->sfr_get(0xFF64) & 0x80) != 0);
    CHECK((m->sfr_get(0xFF60) & 0x80) == 0);
    const auto t3 = m->read16(0xFE42);
    CHECK(t3 >= 0xFF00);
    CHECK(t3 < 0xFF10);
}

TEST_CASE("GPT1: a T2IN edge reloads T3, a T4IN edge captures it") {
    auto m = idle_machine();
    auto* p = m->find_device<Ports>();
    const int port = p->find("P3");
    m->write16(0xFE42, 0x1234);
    m->write16(0xFE40, 0x5555);
    m->write16(0xFF40, 0x61);  // reload on rising T2IN
    p->set_input(*m, port, 0x80, 0x80);
    CHECK(m->read16(0xFE42) == 0x5555);
    CHECK((m->sfr_get(0xFF60) & 0x80) != 0);
    m->write16(0xFE42, 0x1234);
    p->set_input(*m, port, 0, 0x80);
    CHECK(m->read16(0xFE42) == 0x1234);
    m->run(100);
    CHECK(m->read16(0xFE40) == 0x5555);  // stopped whatever T2R says
    m->write16(0xFF44, 0x2A);  // capture on falling T4IN
    m->write16(0xFE42, 0x0777);
    p->set_input(*m, port, 0x20, 0x20);
    CHECK(m->read16(0xFE44) == 0);
    p->set_input(*m, port, 0, 0x20);
    CHECK(m->read16(0xFE44) == 0x0777);
    CHECK((m->sfr_get(0xFF64) & 0x80) != 0);
}

TEST_CASE("GPT1: T3 follows an incremental encoder on T3IN and T3EUD") {
    auto m = idle_machine();
    auto* p = m->find_device<Ports>();
    const int port = p->find("P3");
    auto set = [&](unsigned a, unsigned b) { p->set_input(*m, port, (a ? 0x40 : 0) | (b ? 0x10 : 0), 0x50); };
    m->write16(0xFE42, 100);
    m->write16(0xFF42, 0x173);  // incremental, any transition of either input, T3UDE
    set(1, 0); set(1, 1); set(0, 1); set(0, 0);  // forward: T3IN leads
    CHECK(m->read16(0xFE42) == 104);
    set(0, 1); set(1, 1); set(1, 0); set(0, 0);  // backward
    CHECK(m->read16(0xFE42) == 100);
    m->write16(0xFF42, 0x1F3);  // T3UD reverses the count
    set(1, 0); set(1, 1); set(0, 1); set(0, 0);
    CHECK(m->read16(0xFE42) == 96);
    m->write16(0xFF42, 0x171);  // T3IN transitions only
    set(1, 0); set(1, 1); set(0, 1); set(0, 0);
    CHECK(m->read16(0xFE42) == 98);
}

TEST_CASE("GPT1: a reserved mode is logged as unmodelled") {
    auto m = idle_machine();
    m->clear_unmodelled();
    m->write16(0xFF44, 0x28);  // T4 capture mode
    CHECK(m->unmodelled().empty());
    m->write16(0xFF42, 0x68);  // T3: 101 is reserved for the core timer
    REQUIRE(m->unmodelled().size() == 1);
    CHECK(m->unmodelled()[0].what == "SFR T3CON (00FF42H): reserved mode");
}

TEST_CASE("GPT1: a gate pin configured as output follows its latch") {
    auto m = idle_machine();
    auto* p = m->find_device<Ports>();
    m->write16(0xFFC4, 0);
    m->write16(0xFFC6, 0x80);
    m->write16(0xFF40, 0x58);  // gate active high, f/8
    m->run(40);
    CHECK(m->read16(0xFE40) == 0);
    m->write16(0xFFC4, 0x80);
    m->run(40);
    const auto running = m->read16(0xFE40);
    CHECK(running > 0);
    m->write16(0xFFC4, 0);
    m->run(40);
    CHECK(m->read16(0xFE40) == running);
    p->set_input(*m, p->find("P3"), 0x80, 0x80);  // driven low: the input waits
    m->run(40);
    CHECK(m->read16(0xFE40) == running);
    m->write16(0xFFC6, 0);  // released: the external high opens the gate
    m->run(40);
    CHECK(m->read16(0xFE40) > running);
}

TEST_CASE("CAPCOM: making T0IN an output is an edge when the level changes") {
    auto m = idle_machine();
    auto* p = m->find_device<Ports>();
    p->set_input(*m, p->find("P3"), 1, 1);
    m->write16(0xFFC4, 0);
    m->write16(0xFF50, 0x4A);  // counter mode, falling T0IN
    m->write16(0xFFC6, 1);     // the pin now drives the latch's low
    CHECK(m->sfr_peek(0xFE50) == 1);
    m->write16(0xFFC6, 0);     // back to the external high: a rising edge
    CHECK(m->sfr_peek(0xFE50) == 1);
}

TEST_CASE("CAPCOM: writing the latch of an output pin triggers a capture") {
    auto m = idle_machine();
    m->write16(0xFE50, 0x1234);
    m->write16(0xFF56, 0x0001);  // CCM2: CC8 captures on a rising edge
    m->write16(0xFFC2, 0x0100);
    m->write16(0xFFC0, 0x0100);
    CHECK(m->sfr_get(0xFE90) == 0x1234);
    CHECK((m->sfr_get(0xFF88) & 0x80) != 0);
}

TEST_CASE("Ports: a CAPCOM pin's edge captures, a compare drives the latch") {
    auto m = idle_machine();
    auto* ports = m->find_device<Ports>();
    const int p2 = ports->find("P2");
    m->write16(0xFF56, 0x0900);  // CCM2: CC10 captures rising edges, T1
    m->write16(0xFF50, 0x4000);
    m->run(1000);
    ports->set_input(*m, p2, 0x0400, 0x0400);  // P2.10 rises
    CHECK((m->sfr_get(0xFF8C) & 0x80) != 0);   // CC10IR
    CHECK(m->sfr_get(0xFE94) == m->find_device<Capcom>()->value(*m, 1));
    m->sfr_set(0xFF8C, 0);
    ports->set_input(*m, p2, 0x0400, 0x0400);  // no change: no edge
    ports->set_input(*m, p2, 0x0000, 0x0400);  // falling: not this mode
    CHECK((m->sfr_get(0xFF8C) & 0x80) == 0);
    // CC3 in compare mode 1 toggles P2.3's latch.
    m->write16(0xFE86, static_cast<std::uint16_t>(m->find_device<Capcom>()->value(*m, 1) + 10));
    m->write16(0xFFC2, 0x0008);
    m->write16(0xFF52, 0xD000);  // CCM0: CC3 mode 1, T1
    m->run(200);
    CHECK((m->sfr_get(0xFFC0) & 0x0008) != 0);
    CHECK((ports->pins(*m, p2) & 0x0008) != 0);
}

TEST_CASE("CAPCOM: internal T6 pulses clock enabled counters and compare on reload") {
    auto m = idle_machine();
    auto* cc = m->find_device<Capcom>();
    REQUIRE(cc);
    m->write16(0xFF50, 0x4848);  // T0 and T1 count T6 wraps.
    m->write16(0xFF20, 0x4848);  // T7 and T8 likewise.
    m->write16(0xF050, 0xFFFF);
    m->write16(0xF054, 0x1000);
    m->write16(0xFE70, 0x1000);  // CC24 matches the T7 reload.
    m->write16(0xFF26, 5);
    m->write16(0xFE48, 0);
    m->write16(0xFF48, 0xC0);  // T6 underflows once, interrupts disabled.
    m->run(20);
    CHECK(cc->value(*m, 0) == 1);
    CHECK(cc->value(*m, 1) == 1);
    CHECK(cc->value(*m, 2) == 0x1000);
    CHECK(cc->value(*m, 3) == 1);
    CHECK((m->sfr_get(0xF17A) & 0x80) != 0);
    CHECK(cc->matches(24) == 1);
    CHECK(cc->output(24));
    CHECK((m->sfr_get(0xF170) & 0x80) != 0);

    m->write16(0xFF50, 0x4949);  // External T0 input, unsupported T1 source.
    m->write16(0xFF20, 0x0848);  // Stop T8.
    m->write16(0xFE70, 0x1001);
    m->write16(0xFF48, 0x40);
    m->write16(0xFE48, 0xFFFF);  // T6 overflows once.
    m->run(20);
    CHECK(cc->value(*m, 0) == 1);
    CHECK(cc->value(*m, 1) == 1);
    CHECK(cc->value(*m, 2) == 0x1001);
    CHECK(cc->value(*m, 3) == 1);
    CHECK(cc->matches(24) == 2);
    CHECK_FALSE(cc->output(24));
}

TEST_CASE("CAPCOM: T7IN and T0IN count selected pin edges while enabled") {
    auto m = idle_machine();
    auto* ports = m->find_device<Ports>();
    auto* cc = m->find_device<Capcom>();
    const int p2 = ports->find("P2"), p3 = ports->find("P3");
    m->write16(0xFF20, 0x4A);
    m->write16(0xFF50, 0x49);
    ports->set_input(*m, p2, 0x8000, 0x8000);
    ports->set_input(*m, p3, 1, 1);
    CHECK(cc->value(*m, 2) == 0);
    CHECK(cc->value(*m, 0) == 1);
    ports->set_input(*m, p2, 0, 0x8000);
    ports->set_input(*m, p3, 0, 1);
    CHECK(cc->value(*m, 2) == 1);
    CHECK(cc->value(*m, 0) == 1);
    m->write16(0xFF50, 0x0B);
    ports->set_input(*m, p3, 1, 1);
    CHECK(cc->value(*m, 0) == 1);
}

TEST_CASE("CAPCOM: software steps a stopped counter through a compare") {
    auto m = idle_machine();
    auto* cc = m->find_device<Capcom>();
    m->write16(0xFF20, 0x0A);
    m->write16(0xFE70, 60);
    m->write16(0xFF26, 5);
    m->write16(0xF050, 59);
    CHECK(cc->matches(24) == 0);
    m->write16(0xF050, 60);
    CHECK(cc->matches(24) == 1);
    CHECK((m->sfr_get(0xF170) & 0x80) != 0);
}

TEST_CASE("GPT2: falling CAPIN captures before clear and requests CR without CRIE") {
    auto m = idle_machine();
    auto* ports = m->find_device<Ports>();
    auto* gpt = m->find_device<Gpt2>();
    const int p3 = ports->find("P3");
    m->write16(0xFF46, 0xE042);  // T5 running, latch and clear on falling edge
    m->run(100);
    ports->set_input(*m, p3, 4, 4);
    CHECK(m->sfr_get(0xFF6A) == 0);
    const auto count = gpt->value(*m, 0);
    REQUIRE(count > 0);
    ports->set_input(*m, p3, 0, 4);
    CHECK(m->sfr_get(0xFE4A) == count);
    CHECK(gpt->value(*m, 0) == 0);
    CHECK(m->sfr_get(0xFF6A) == 0x80);
    m->sfr_set(0xFF6A, 0);
    m->run(100);
    ports->set_input(*m, p3, 0, 4);
    CHECK(gpt->value(*m, 0) > 0);
    CHECK(m->sfr_get(0xFF6A) == 0);
    m->write16(0xFF46, 0x5042);  // clear on rising edge without capturing
    ports->set_input(*m, p3, 4, 4);
    CHECK(m->sfr_get(0xFE4A) == count);
    CHECK(gpt->value(*m, 0) == 0);
    CHECK(m->sfr_get(0xFF6A) == 0x80);
}

TEST_CASE("GPT2: CT3 selects T3 pins instead of CAPIN") {
    auto m = idle_machine();
    auto* ports = m->find_device<Ports>();
    const int p3 = ports->find("P3");
    m->write16(0xFE46, 1234);
    m->write16(0xFF46, 0x9400);
    ports->set_input(*m, p3, 0x14, 0x54);
    CHECK(m->sfr_get(0xFF6A) == 0);
    ports->set_input(*m, p3, 0x40, 0x40);
    CHECK(m->sfr_get(0xFE4A) == 1234);
    m->sfr_set(0xFF6A, 0);
    m->write16(0xFF46, 0x2400);
    ports->set_input(*m, p3, 0, 0x40);
    CHECK(m->sfr_get(0xFF6A) == 0);
    ports->set_input(*m, p3, 0, 0x10);
    CHECK(m->sfr_get(0xFF6A) == 0x80);
}

TEST_CASE("CAPCOM: a mode 2 latch survives CCx reloads until the timer overflows") {
    auto m = idle_machine();
    auto* cc = m->find_device<Capcom>();
    // run() counts instructions; the idle loop spends 4 cycles per one, so a
    // 256-count period at fCPU / 8 (2048 cycles) is 512 run() units.
    m->write16(0xFE56, 0xFF00);  // T1REL: period of 256 counts
    m->write16(0xFE52, 0xFF00);  // T1
    m->write16(0xFE84, 0xFF40);  // CC2: match at count 64
    m->write16(0xFF52, 0x0E00);  // CCM0: CC2 compare mode 2, T1
    m->write16(0xFF50, 0x4000);  // T01CON: T1 runs at fCPU / 8
    m->run(136);                 // 544 cycles: past the match at 0FF40H
    CHECK(cc->matches(2) == 1);
    // UM 16.5, mode 2: "even when the compare register is reloaded with a
    // value higher than the current timer value, no compare event will occur
    // until the next timer period."
    m->write16(0xFE84, static_cast<std::uint16_t>(cc->value(*m, 1) + 16));  // 0FF54H
    m->run(40);                  // T1 passes 0FF54H, still the same period
    CHECK(cc->matches(2) == 1);
    // The latch ends only at the overflow (cycle 2048); the new period then
    // reaches the reloaded CC2 at count 84.
    m->run(520);
    CHECK(cc->matches(2) == 2);
}

TEST_CASE("CAPCOM: mode 1 takes several compare events per period and ignores the overflow") {
    auto m = idle_machine();
    auto* cc = m->find_device<Capcom>();
    m->write16(0xFE56, 0xFF00);  // T1REL: period of 256 counts
    m->write16(0xFE52, 0xFF00);  // T1
    m->write16(0xFE88, 0xFF40);  // CC4: first pass at count 64
    m->write16(0xFF54, 0x000D);  // CCM1: CC4 compare mode 1, T1
    m->write16(0xFF50, 0x4000);  // T01CON: T1 runs at fCPU / 8
    m->run(136);                 // 544 cycles: the first pass of 0FF40H
    CHECK(cc->matches(4) == 1);
    CHECK(cc->output(4));  // mode 1 toggles the output
    // UM 16.5, mode 1: "Compare mode 1 allows several compare events within
    // a single timer period." Move CC4 ahead of T1 inside this period:
    m->write16(0xFE88, static_cast<std::uint16_t>(cc->value(*m, 1) + 16));  // 0FF54H
    m->run(40);
    CHECK(cc->matches(4) == 2);
    CHECK_FALSE(cc->output(4));  // toggled again
    // "An overflow of the allocated timer has no effect on the output pin,
    // nor does it disable or enable further compare events." (UM 16.5)
    m->run(520);  // overflow, then the next pass of CC4 in the new period
    CHECK(cc->matches(4) == 3);
}

TEST_CASE("CAPCOM: mode 3 sets its output at the match, the overflow clears it and a reload waits") {
    auto m = idle_machine();
    auto* cc = m->find_device<Capcom>();
    m->write16(0xFE56, 0xFF00);  // T1REL: period of 256 counts
    m->write16(0xFE52, 0xFF00);  // T1
    m->write16(0xFE86, 0xFF40);  // CC3: match at count 64
    m->write16(0xFF52, 0xF000);  // CCM0: CC3 compare mode 3, T1
    m->write16(0xFF50, 0x4000);  // T01CON: T1 runs at fCPU / 8
    m->run(136);                 // 544 cycles: the match at 0FF40H
    CHECK(cc->matches(3) == 1);
    CHECK(cc->output(3));  // UM 16.5, mode 3: the pin is set at the match
    // "If, after a match was detected, the compare register is reloaded with
    // a new value, this value will not become effective until the next timer
    // period." (UM 16.5, mode 3)
    m->write16(0xFE86, static_cast<std::uint16_t>(cc->value(*m, 1) + 16));  // 0FF54H
    m->run(40);                  // T1 passes 0FF54H, still latched
    CHECK(cc->matches(3) == 1);
    CHECK(cc->output(3));
    m->run(340);  // T1 overflows (cycle 2048): "The pin will be reset to '0'..."
    CHECK_FALSE(cc->output(3));
    CHECK(cc->matches(3) == 1);
    m->run(180);  // the next period reaches the reloaded CC3
    CHECK(cc->matches(3) == 2);
    CHECK(cc->output(3));  // set again at the new match
}

TEST_CASE("CAPCOM: a software-set request flag interrupts like a hardware one") {
    auto m = idle_machine("VEC40 SECTION CODE AT 040H\nJMPA cc_UC, H\nVEC40 ENDS\n"
                          "HND SECTION CODE AT 200H\nH: ADD R4, #1\nRETI\nHND ENDS\n");
    m->write16(0xFF78, 0x0058);  // CC0IC: IE, ILVL 6
    m->set_psw(0x0800);          // IEN
    m->run(16);
    CHECK(m->gpr(4) == 0);
    // UM 5.1.1: "Modifying the Interrupt Request flag via software causes the
    // same effects as if it had been set or cleared by hardware."
    m->write16(0xFF78, 0x00D8);  // CC0IC: IE, ILVL 6, IR set by software
    m->run(64);
    CHECK(m->gpr(4) == 1);
    CHECK((m->sfr_get(0xFF78) & 0x80) == 0);  // IR cleared on ISR entry
}

TEST_CASE("CAPCOM: a timer overflow with IE cleared raises its flag but not an interrupt") {
    auto m = idle_machine("VEC80 SECTION CODE AT 080H\nJMPA cc_UC, H\nVEC80 ENDS\n"
                          "HND SECTION CODE AT 200H\nH: ADD R4, #1\nRETI\nHND ENDS\n");
    m->write16(0xFE54, 0xFF00);  // T0REL: period of 256 counts
    m->write16(0xFE50, 0xFF00);  // T0
    m->write16(0xFF50, 0x0040);  // T01CON: T0 runs at fCPU / 8
    m->write16(0xFF9C, 0x0018);  // T0IC: ILVL 6, IE cleared
    m->set_psw(0x0800);          // IEN
    m->run(1600);                // three overflows (512 run() units each)
    CHECK(m->gpr(4) == 0);       // the node never arbitrates while IE=0
    CHECK((m->sfr_get(0xFF9C) & 0x80) != 0);  // but the flag is raised
    // UM 5.1.1: IE decides whether the node "takes part in the arbitration
    // cycles"; the flag is set "upon a source request in any case".
    m->write16(0xFF9C, 0x00D8);  // IE set: the pending flag interrupts now
    m->run(64);
    CHECK(m->gpr(4) == 1);
    CHECK((m->sfr_get(0xFF9C) & 0x80) == 0);  // IR cleared on ISR entry
}
