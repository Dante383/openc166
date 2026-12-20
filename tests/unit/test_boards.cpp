// SPDX-License-Identifier: MIT
// Board files and the flash model.
#include "doctest.h"

#include "sim/board_config.hpp"
#include "sim/boards.hpp"
#include "sim/peripherals.hpp"

#include <algorithm>
#include <memory>
#include <string>

using namespace oc166::sim;

namespace {

std::unique_ptr<Machine> machine(const BoardConfig& cfg) {
    auto m = std::make_unique<Machine>(cfg.board);
    apply_board(*m, cfg);
    return m;
}

std::string error_of(const std::string& json) {
    try {
        load_board(json, BoardSource{});
    } catch (const BoardError& e) {
        return e.what();
    }
    return "";
}

}  // namespace

TEST_CASE("boards: the built-in 5WY19 file") {
    std::vector<std::uint8_t> image(0x80000, 0xFF);
    image[0] = 0xFA;
    BoardConfig cfg = load_board("5wy19", image);
    CHECK(cfg.board.name == "Siemens 5WY19");
    CHECK(cfg.board.clock_hz == 24000000);
    CHECK(cfg.board.iram_start == 0xF200);
    CHECK(cfg.board.xpercon_reset == 0x0401);
    CHECK(dynamic_cast<Flash*>(cfg.board.chip_selects[0].get()) != nullptr);
    CHECK(cfg.board.chip_selects[2] == nullptr);  // only development units have RAM there
    CHECK(dynamic_cast<Latch*>(cfg.board.chip_selects[3].get()) != nullptr);
    CHECK(cfg.board.chip_selects[1] == cfg.board.chip_selects[0]);  // the flash again
    CHECK(cfg.adc.at(1) == 0x2A0);
    CHECK(cfg.serial_echo == true);
    auto m = machine(cfg);
    CHECK(m->peek8(0x00000) == 0xFA);
    CHECK(m->peek8(0x80000) == 0xFA);  // the mirror
    CHECK(m->describe(0x80000) == "CS0:flash");
    CHECK(m->find_device<Adc>()->input(1) == 0x2A0);
    CHECK(m->find_device<Asc0>()->echo);
}

TEST_CASE("boards: the 5WY19 development unit") {
    // 1 MB of flash (no mirror at 80000H) and a 128 KB SRAM on CS2.
    std::vector<std::uint8_t> image(0x100000, 0xFF);
    image[0] = 0xFA;
    image[0x80000] = 0x5A;
    BoardConfig cfg = load_board("5wy19_dev", image);
    auto m = machine(cfg);
    auto* flash = dynamic_cast<Flash*>(m->board().chip_selects[0].get());
    REQUIRE(flash);
    CHECK(m->board().chip_selects[1].get() == flash);
    CHECK(m->peek8(0x00000) == 0xFA);
    CHECK(m->peek8(0x80000) == 0x5A);
    CHECK(flash->image().size() == 0x100000);
    auto* sram = dynamic_cast<Ram*>(m->board().chip_selects[2].get());
    REQUIRE(sram);
    CHECK(sram->memory().size() == 0x20000);

    // As the stock startup code: 64 KB at 90000H, an 8-bit demultiplexed bus.
    m->write16(reg::ADDRSEL1 + 2, 0x0904);
    m->write16(reg::BUSCON1 + 2, 0x052E);
    CHECK(m->describe(0x91000) == "CS2:sram");
    m->write8(0x91000, 0x12);
    m->write16(0x91002, 0xBEEF);
    CHECK(m->read8(0x91000) == 0x12);
    CHECK(m->read8(0x91002) == 0xEF);
    CHECK(m->read8(0x91003) == 0xBE);
    CHECK(sram->memory()[0x11000] == 0x12);  // A17 and up do not reach the chip
    // The application's window at 50000H sees the same upper 64 KB...
    m->write16(reg::ADDRSEL1 + 2, 0x0504);
    CHECK(m->read16(0x51002) == 0xBEEF);
    // ...and one at 40000H the lower 64 KB.
    m->write16(reg::ADDRSEL1 + 2, 0x0404);
    CHECK(m->read8(0x41000) == 0xFF);
    CHECK(m->unmodelled().empty());
}

TEST_CASE("boards: the built-in 5WY14 file") {
    // A 256 KB image: the flash appears every 40000H, so the program's marks
    // at 4FFF0H and 50000H are at 0FFF0H and 10000H of the image.
    std::vector<std::uint8_t> image(0x40000, 0xFF);
    image[0] = 0xFA;
    image[0x10000] = 0x90;
    BoardConfig cfg = load_board("5wy14", image);
    CHECK(cfg.board.name == "Siemens 5WY14");
    CHECK(cfg.board.clock_hz == 16000000);
    auto* flash = dynamic_cast<Flash*>(cfg.board.chip_selects[0].get());
    REQUIRE(flash != nullptr);
    CHECK(cfg.board.chip_selects[1] == cfg.board.chip_selects[0]);
    CHECK(dynamic_cast<Ram*>(cfg.board.chip_selects[2].get()) != nullptr);
    CHECK(cfg.adc.at(1) == 0x2A0);
    CHECK(cfg.serial_echo == true);
    auto m = machine(cfg);
    CHECK(m->peek8(0x00000) == 0xFA);
    CHECK(m->peek8(0x40000) == 0xFA);
    CHECK(m->peek8(0x50000) == 0x90);
    CHECK(m->peek8(0x80000) == 0xFA);
}

TEST_CASE("boards: Am29F200B geometry") {
    auto bb = Flash::model("am29f200bb");
    REQUIRE(bb);
    CHECK(bb->device == 0x2257);
    CHECK(bb->sectors.size() == 7);
    CHECK(bb->sectors.back().first + bb->sectors.back().second == 0x40000);
    auto bt = Flash::model("am29f200bt");
    REQUIRE(bt);
    CHECK(bt->device == 0x2251);
    CHECK(bt->sectors.size() == 7);
    CHECK(bt->sectors.back() == std::pair<std::uint32_t, std::uint32_t>{0x3C000, 0x4000});
}

TEST_CASE("boards: every built-in board loads") {
    for (const auto& name : builtin_boards()) {
        CAPTURE(name);
        BoardConfig cfg = load_board(name, std::vector<std::uint8_t>(0x1000, 0x00));
        Machine m(cfg.board);
        CHECK(m.describe(0) == "CS0:" + std::string(name.rfind("5wy", 0) == 0 ? "flash" : "rom"));
    }
    CHECK(load_board("c166", {1, 2}).board.cpu == oc166::isa::Cpu::C166);
    CHECK(load_board("c166", {1, 2}).board.iram_start == 0xFA00);
}

TEST_CASE("boards: numbers, sizes, frequencies and files") {
    BoardSource src;
    src.base_dir = "dir";
    src.read_file = [](const std::string& path) -> std::optional<std::vector<std::uint8_t>> {
        if (path == "dir/boot.bin") return std::vector<std::uint8_t>{1, 2, 3, 4, 5, 6};
        return std::nullopt;
    };
    BoardConfig cfg = load_board(R"({
        "chip": "c167cr", "clock_hz": "20MHz",
        "reset": {"syscon": "0E004H", "buscon0": 1234},
        "chip_selects": {
            "cs0": {"device": "rom", "image": "boot.bin", "offset": 2, "size": "1K"},
            "cs1": {"device": "ram", "size": "0x8000", "mask": "7FFFH"}
        },
        "ssc": {"default_reply": "0x5A5A"},
        "options": {"watchdog_frozen": true, "bus_timing": true}
    })", src);
    CHECK(cfg.board.clock_hz == 20000000);
    CHECK(cfg.board.syscon_reset == 0xE004);
    CHECK(cfg.board.buscon0_reset == 1234);
    auto m = machine(cfg);
    CHECK(m->peek8(0) == 3);
    CHECK(m->peek8(3) == 6);
    CHECK(m->peek8(4) == 0xFF);   // filled up to 1 KB
    CHECK(m->peek8(0x400) == 3);  // mirrored every 1 KB
    CHECK(m->watchdog_frozen);
    CHECK(m->bus_timing);
    CHECK(m->find_device<Ssc>()->reply(0, 0) == 0x5A5A);
}

TEST_CASE("boards: errors name the place") {
    CHECK(error_of(R"({"chip": "c167", "colck_hz": 1})").find("line 1, column 30: unknown member \"colck_hz\"") !=
          std::string::npos);
    CHECK(error_of(R"({"chip": "c168"})").find("unknown chip 'c168'") != std::string::npos);
    CHECK(error_of(R"({"chip": "c167", "chip_selects": {"cs5": {}}})").find("unknown member \"cs5\"") !=
          std::string::npos);
    CHECK(error_of(R"({"chip": "c167", "chip_selects": {"cs0": {"device": "eeprom"}}})")
              .find("unknown device 'eeprom'") != std::string::npos);
    CHECK(error_of(R"({"chip": "c167", "chip_selects": {"cs0": {"device": "ram"}}})").find("needs \"size\"") !=
          std::string::npos);
    CHECK(error_of(R"({"chip": "c167", "chip_selects": {"cs0": {"device": "rom", "image": "x.bin"}}})")
              .find("cannot read 'x.bin'") != std::string::npos);
    CHECK(error_of(R"({"chip": "c167", "clock_hz": "fast"})").find("'fast' is not a number") != std::string::npos);
    CHECK(error_of("{\"chip\": \"c167\",}").find("line 1, column 17: a comma before '}'") != std::string::npos);
    CHECK_THROWS_AS(load_board("no-such-board", std::vector<std::uint8_t>{}), BoardError);
}

TEST_CASE("flash: autoselect, program and status polling") {
    BoardConfig cfg = load_board("5wy19", std::vector<std::uint8_t>(0x80000, 0xFF));
    auto m = machine(cfg);
    auto* flash = dynamic_cast<Flash*>(m->board().chip_selects[0].get());
    REQUIRE(flash);
    // The commands as the chip sees them (the 5WY19's data line map is
    // tested on its own).
    flash->set_data_lines({0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15});
    // The unlock cycles are word addresses 555H and 2AAH: bytes 0AAAH, 0554H.
    auto unlock = [&](std::uint16_t cmd) {
        m->write16(0xAAA, 0xAA);
        m->write16(0x554, 0x55);
        m->write16(0xAAA, cmd);
    };
    unlock(0x90);
    CHECK(m->read16(0x0) == 0x0001);  // AMD
    CHECK(m->read16(0x2) == 0x22AB);  // Am29F400BB
    CHECK(m->read16(0x4) == 0x0000);  // sector 0 is not protected
    m->write16(0x0, 0xF0);
    CHECK(m->read16(0x0) == 0xFFFF);

    // Through the mirror at 80000H, as the 5WY19 firmware does.
    m->write16(0x80AAA, 0xAA);
    m->write16(0x80554, 0x55);
    m->write16(0x80AAA, 0xA0);
    m->write16(0x81000, 0x1234);
    CHECK(flash->busy());
    const std::uint16_t s1 = m->read16(0x81000), s2 = m->read16(0x81000);
    CHECK((s1 & 0x80) == (~0x1234 & 0x80));  // DQ7: the complement of the data
    CHECK(((s1 ^ s2) & 0x40) == 0x40);         // DQ6 toggles
    for (int i = 0; i < 1000 && flash->busy(); ++i) m->run(10);
    CHECK(!flash->busy());
    CHECK(m->read16(0x81000) == 0x1234);
    CHECK(m->read16(0x01000) == 0x1234);
    // Programming only clears bits.
    unlock(0xA0);
    m->write16(0x1000, 0xFF0F);
    m->run(1000);
    CHECK(m->read16(0x1000) == 0x1204);
    // A write without a command changes nothing and is reported.
    m->write16(0x2000, 0x0000);
    CHECK(m->read16(0x2000) == 0xFFFF);
    CHECK(!m->unmodelled().empty());
}

TEST_CASE("flash: sector and chip erase, snapshots") {
    std::vector<std::uint8_t> image(0x80000, 0x00);
    BoardConfig cfg = load_board("5wy19", image);
    auto m = machine(cfg);
    auto* flash = dynamic_cast<Flash*>(m->board().chip_selects[0].get());
    flash->sector_erase_ms = 1;  // keep the test quick
    // The commands as the chip sees them (the 5WY19's data line map is
    // tested on its own).
    flash->set_data_lines({0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15});
    const Snapshot before = m->save();
    auto erase_setup = [&] {
        m->write16(0xAAA, 0xAA);
        m->write16(0x554, 0x55);
        m->write16(0xAAA, 0x80);
        m->write16(0xAAA, 0xAA);
        m->write16(0x554, 0x55);
    };
    // Two of the boot sectors: 4000H (8 KB) and 8000H (32 KB).
    erase_setup();
    m->write16(0x4000, 0x30);
    m->write16(0x8000, 0x30);
    CHECK(!flash->busy());  // within the 50 us window more sectors may follow
    // Reads give the status already: DQ7 = 0, DQ3 = 0 (not started), DQ2
    // toggling in the sectors to erase.
    {
        const std::uint16_t a = m->read16(0x4000), b = m->read16(0x4000);
        CHECK((a & 0x88) == 0);
        CHECK(((a ^ b) & 0x44) == 0x44);
    }
    for (int i = 0; i < 10000 && !flash->busy(); ++i) m->run(10);
    CHECK(flash->busy());
    CHECK((m->read16(0x4000) & 0x08) == 0x08);  // DQ3: erasing
    for (int i = 0; i < 100000 && flash->busy(); ++i) m->run(10);
    CHECK(!flash->busy());
    CHECK(m->peek8(0x3FFF) == 0x00);
    CHECK(m->peek8(0x4000) == 0xFF);
    CHECK(m->peek8(0x5FFF) == 0xFF);
    CHECK(m->peek8(0x6000) == 0x00);
    CHECK(m->peek8(0x8000) == 0xFF);
    CHECK(m->peek8(0x8FFFF) == 0xFF);  // 0FFFFH itself is an SFR
    CHECK(m->peek8(0x10000) == 0x00);
    // The snapshot still has the contents from before.
    m->load(before);
    CHECK(m->peek8(0x4000) == 0x00);
    // Chip erase.
    flash->chip_erase_ms = 1;
    erase_setup();
    m->write16(0xAAA, 0x10);
    CHECK(flash->busy());
    for (int i = 0; i < 100000 && flash->busy(); ++i) m->run(10);
    CHECK(m->peek8(0x7FFFF) == 0xFF);
    CHECK(m->peek8(0x00000) == 0xFF);
}

TEST_CASE("boards: the on-chip mask ROM (\"irom\") follows SYSCON.ROMEN and ROMS1") {
    BoardSource src;
    src.base_dir = "dir";
    src.read_file = [](const std::string& path) -> std::optional<std::vector<std::uint8_t>> {
        if (path == "dir/irom.bin") return std::vector<std::uint8_t>(0x8000, 0xA5);
        return std::nullopt;
    };
    BoardConfig cfg = load_board(R"({
        "chip": "c167cr",
        "reset": {"syscon": "0x0400"},
        "irom": {"image": "irom.bin"},
        "chip_selects": {"cs0": {"device": "rom", "size": "1M", "fill": "0x3C"}}
    })", src);
    auto m = machine(cfg);
    CHECK(m->read16(0x0000) == 0xA5A5);    // ROMEN set at reset: the IROM
    CHECK(m->read16(0x7FFE) == 0xA5A5);
    CHECK(m->read16(0x8000) == 0x3C3C);    // past its 32 KB: the external bus
    CHECK(m->read16(0x10000) == 0x3C3C);
    m->sfr_set(reg::SYSCON, 0x1400);  // ROMS1: segment 1
    CHECK(m->read16(0x0000) == 0x3C3C);
    CHECK(m->read16(0x10000) == 0xA5A5);
    m->sfr_set(reg::SYSCON, 0x0000);  // ROMEN clear: gone
    CHECK(m->read16(0x0000) == 0x3C3C);
    CHECK(m->read16(0x10000) == 0x3C3C);
    CHECK(error_of(R"({"chip": "c167cr", "irom": {"size": "128K"}})").find("64 KB") != std::string::npos);
}

TEST_CASE("flash: the Am29F800BB and BT (1 MB)") {
    for (const char* model : {"am29f800bb", "am29f800bt"}) {
        CAPTURE(model);
        BoardConfig cfg = load_board(std::string(R"({"chip": "c167cr", "chip_selects": {"cs0":
            {"device": "flash", "model": ")") + model + R"("}}})", BoardSource{});
        auto m = machine(cfg);
        auto* flash = dynamic_cast<Flash*>(m->board().chip_selects[0].get());
        REQUIRE(flash);
        flash->sector_erase_ms = 1;  // keep the test quick (and inside the watchdog time)
        auto unlock = [&](std::uint16_t cmd) {
            m->write16(0xAAA, 0xAA);
            m->write16(0x554, 0x55);
            m->write16(0xAAA, cmd);
        };
        unlock(0x90);
        CHECK(m->read16(0x0) == 0x0001);
        CHECK(m->read16(0x2) == (std::string(model) == "am29f800bb" ? 0x2258 : 0x22D6));
        m->write16(0x0, 0xF0);
        // The last 64 KB of the bottom-boot part (the top-boot part's first) are
        // one sector; programming at 0FFFFEH works and an erase clears it.
        unlock(0xA0);
        m->write16(0xFFFFE, 0x1234);
        for (int i = 0; i < 1000 && flash->busy(); ++i) m->run(10);
        CHECK(m->read16(0xFFFFE) == 0x1234);
        unlock(0x80);
        m->write16(0xAAA, 0xAA);
        m->write16(0x554, 0x55);
        m->write16(std::string(model) == "am29f800bb" ? 0xF0000 : 0x00000, 0x30);
        m->run(2000);  // past the 50 us sector time-out: only then is the chip busy
        CHECK(flash->busy());
        for (int i = 0; i < 100000 && flash->busy(); ++i) m->run(10);
        CHECK(!flash->busy());
        if (std::string(model) == "am29f800bb") CHECK(m->read16(0xFFFFE) == 0xFFFF);
    }
}

TEST_CASE("flash: the 5WY19's second window (CS1) and data line map") {
    // What the boot loader's flash driver does: commands through CS1 at the
    // flash address + 100000H with the board's data lines (AAH arrives as
    // 2244H, 55H as 8811H, 80H as 0040H, 30H as 0005H, A0H as 0044H), and
    // polling through CS0: DQ7 is bit 6, DQ5 bit 2.
    std::vector<std::uint8_t> image(0x80000, 0x00);
    BoardConfig cfg = load_board("5wy19", image);
    auto m = machine(cfg);
    auto* flash = dynamic_cast<Flash*>(m->board().chip_selects[0].get());
    REQUIRE(flash);
    CHECK(m->board().chip_selects[1].get() == flash);
    flash->sector_erase_ms = 1;
    m->sfr_set(reg::ADDRSEL1, 0x1008);  // 1 MB at 100000H
    m->sfr_set(reg::BUSCON1, 0x0400);   // BUSACT1
    auto unlock = [&] {
        m->write16(0x10AAAA, 0x2244);
        m->write16(0x105554, 0x8811);
    };
    // Autoselect (90H: bits 4 and 7 -> D0 and D6 = 0041H): the IDs come back
    // through the same map.
    unlock();
    m->write16(0x10AAAA, 0x0041);
    const std::uint16_t manufacturer = m->read16(0x0);
    m->write16(0x10AAAA, 0x0055);  // F0H: reset
    CHECK(manufacturer != 0x0001);   // AMD's 0001H, on other lines
    CHECK(m->read16(0x0) == 0x0000);

    // Sector erase of 20000H (64 KB) through CS1.
    unlock();
    m->write16(0x10AAAA, 0x0040);
    unlock();
    m->write16(0x120000, 0x0005);
    for (int i = 0; i < 1000 && !flash->busy(); ++i) m->run(10);
    REQUIRE(flash->busy());
    CHECK((m->read16(0x20000) & 0x40) == 0);  // DQ7 = 0 while erasing
    CHECK((m->read16(0x20000) & 0x04) == 0);  // DQ5: no time-out
    CHECK(m->unmodelled().empty());
    for (int i = 0; i < 100000 && flash->busy(); ++i) m->run(10);
    REQUIRE(!flash->busy());
    CHECK(m->read16(0x20000) == 0xFFFF);
    CHECK(m->read16(0x2FFFE) == 0xFFFF);
    CHECK(m->read16(0x1FFFE) == 0x0000);
    CHECK(m->read16(0x30000) == 0x0000);
    CHECK(m->read16(0x120000) == 0xFFFF);  // the same chip through CS1

    // Program a word through CS1: DQ7 polls as bit 6 of the data's
    // complement, and the data reads back as written through both windows.
    for (std::uint16_t data : {std::uint16_t(0x1234), std::uint16_t(0xBFC3)}) {
        CAPTURE(data);
        const Addr at = data == 0x1234 ? 0x20010 : 0x20012;
        unlock();
        m->write16(0x10AAAA, 0x0044);
        m->write16(0x100000 + at, data);
        REQUIRE(flash->busy());
        CHECK((m->read16(at) & 0x40) == (~data & 0x40));
        for (int i = 0; i < 1000 && flash->busy(); ++i) m->run(10);
        CHECK(m->read16(at) == data);
        CHECK(m->read16(0x100000 + at) == data);
        CHECK((m->read16(at) & 0x40) == (data & 0x40));  // DQ7 = the data once done
    }
    // Programming only clears bits.
    unlock();
    m->write16(0x10AAAA, 0x0044);
    m->write16(0x120010, 0xFF0F);
    for (int i = 0; i < 1000 && flash->busy(); ++i) m->run(10);
    CHECK(m->read16(0x20010) == 0x1204);
    CHECK(m->unmodelled().empty());
}

TEST_CASE("boards: same_as and data_lines") {
    BoardConfig cfg = load_board(R"({"chip": "c167cr", "chip_selects": {
        "cs1": {"same_as": "cs0"},
        "cs0": {"device": "ram", "size": "64K"}}})", BoardSource{});
    CHECK(cfg.board.chip_selects[1] == cfg.board.chip_selects[0]);
    auto m = machine(cfg);
    // One device, attached (reset, saved) once.
    CHECK(std::count(m->devices().begin(), m->devices().end(), cfg.board.chip_selects[0]) == 1);
    CHECK(error_of(R"({"chip": "c167cr", "chip_selects": {"cs1": {"same_as": "cs2"}}})")
              .find("cs2 has no device") != std::string::npos);
    CHECK(error_of(R"({"chip": "c167cr", "chip_selects": {"cs1": {"same_as": "cs1"}}})")
              .find("another chip select") != std::string::npos);
    CHECK(error_of(R"({"chip": "c167cr", "chip_selects": {"cs1": {"same_as": "cs0", "size": 4}}})") != "");
    CHECK(error_of(R"({"chip": "c167cr", "chip_selects": {"cs0": {"device": "flash", "model": "am29f400bb",
        "data_lines": [0, 1, 2]}}})")
              .find("one entry per data line") != std::string::npos);
    CHECK(error_of(R"({"chip": "c167cr", "chip_selects": {"cs0": {"device": "flash", "model": "am29f400bb",
        "data_lines": [0, 0, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15]}}})")
              .find("permutation") != std::string::npos);
}

TEST_CASE("boards: input pin levels") {
    const BoardConfig cfg = load_board(
        R"({"chip": "c167cs", "inputs": {"pins": {"P3.11": 1, "p2": "0x0400", "P2.10": 0, "P5": 3}}})",
        BoardSource{});
    auto m = machine(cfg);
    auto* ports = m->find_device<Ports>();
    REQUIRE(ports);
    CHECK(ports->input(ports->find("P3")) == 0x0800);
    CHECK(ports->input(ports->find("P2")) == 0x0000);  // in file order: P2.10 after P2
    CHECK(m->read16(0xFFA2) == 0x0003);
    CHECK(error_of(R"({"chip": "c167", "inputs": {"pins": {"P9.1": 1}}})").find("no port 'P9'") != std::string::npos);
    CHECK(error_of(R"({"chip": "c167", "inputs": {"pins": {"P2.16": 1}}})").find("port.bit") != std::string::npos);
    CHECK(error_of(R"({"chip": "c167", "inputs": {"pins": {"P2.1": 2}}})").find("0 or 1") != std::string::npos);
    CHECK(error_of(R"({"chip": "c166", "inputs": {"pins": {"P2.1": 1}}})").find("no port") != std::string::npos);
}
