// SPDX-License-Identifier: MIT
// simbench: the simulator's instruction throughput.
//
//   simbench [--instructions N] [--repeat R] [--board B] [--slow] [--no-synthetic] [FIRMWARE...]
//
// Runs a few synthetic loops (register ALU, memory and stack, calls and
// branches) and then each FIRMWARE image on BOARD (default 5wy19, watchdog
// frozen), and prints million simulated instructions per host second (the
// best of R runs) and how fast that is next to the real CPU's clock.
// --slow turns the pre-resolved fast forms off, to measure the generic path.

#include "assembler.hpp"
#include "sim/board_config.hpp"
#include "sim/boards.hpp"
#include "sim/debug.hpp"
#include "sim/machine.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using namespace oc166::sim;

namespace {

struct Workload {
    const char* name;
    const char* body;  // code at 0 that loops forever
};

// Each loop runs forever; the bench stops it after N instructions.
const Workload kSynthetic[] = {
    {"alu",
     "    MOV R1, #1234h\n"
     "    MOV R2, #5\n"
     "L:  ADD R0, R1\n"
     "    SUB R3, R2\n"
     "    AND R4, R0\n"
     "    OR  R5, R3\n"
     "    XOR R6, R1\n"
     "    SHL R7, #1\n"
     "    CMP R0, R3\n"
     "    MOV R8, R0\n"
     "    ADD R9, #3\n"
     "    CMPD1 R10, #0\n"
     "    JMPR cc_UC, L\n"},
    {"memory",
     "    MOV DPP0, #0\n"
     "    MOV DPP3, #3\n"
     "    MOV R0, #0F600h\n"
     "    MOV R1, #0F680h\n"
     "L:  MOV R2, [R0]\n"
     "    MOV [R1], R2\n"
     "    MOV R3, [R0+#2]\n"
     "    ADD R3, R2\n"
     "    MOV [R1+#2], R3\n"
     "    MOV R4, 0F610h\n"
     "    MOV 0F612h, R4\n"
     "    MOV [-R1], R4\n"
     "    MOV R5, [R1+]\n"
     "    MOVB RL6, [R0]\n"
     "    JMPR cc_UC, L\n"},
    {"branches",
     "    MOV SP, #0FC00h\n"
     "    MOV R0, #0\n"
     "L:  ADD R0, #1\n"
     "    CALLR F\n"
     "    CMP R0, #8\n"
     "    JMPR cc_ULT, L\n"
     "    MOV R0, #0\n"
     "    JMPR cc_UC, L\n"
     "F:  PUSH R1\n"
     "    MOV R1, R0\n"
     "    JB R1.0, G\n"
     "    ADD R1, #2\n"
     "G:  POP R1\n"
     "    RET\n"},
};

std::vector<std::uint8_t> assemble_loop(const char* body) {
    std::string src = "$MOD167\n$SEGMENTED\n$INCLUDE(REG167.INC)\nCODE0 SECTION CODE AT 0\n";
    src += body;
    src += "CODE0 ENDS\n END\n";
    oc166::AssembleOptions o;
    o.cpu = oc166::isa::Cpu::C167;
    auto r = oc166::assemble(src, o);
    if (!r.ok()) {
        for (const auto& d : r.diagnostics) std::fprintf(stderr, "%s\n", oc166::format_diagnostic(d).c_str());
        std::exit(2);
    }
    auto img = oc166::flat_image(r, 0);
    img.bytes.resize(0x10000, 0xFF);
    return img.bytes;
}

struct Result {
    double seconds = 1e30;
    std::uint64_t instructions = 0;
    std::uint64_t cycles = 0;
    Stop stop = Stop::None;
};

// How a run is driven: Machine::run, or Debugger::cont as the Python
// package, DAP and serve do (time-travel checkpoints), optionally with a
// breakpoint that is never hit (the fetch hook on every instruction).
enum class Driver { Machine, Debugger, Breakpoint };

template <class Make>
Result measure(Make make, std::uint64_t n, int repeat, bool slow, Driver driver = Driver::Machine) {
    Result best;
    for (int i = 0; i < repeat; ++i) {
        std::unique_ptr<Machine> m = make();
        m->fast_path = !slow;
        std::unique_ptr<Debugger> dbg;
        if (driver != Driver::Machine) dbg = std::make_unique<Debugger>(*m);
        if (driver == Driver::Breakpoint) dbg->add_breakpoint(0xFFFFFE);
        const std::uint64_t i0 = m->instructions(), c0 = m->cycles();
        const auto t0 = std::chrono::steady_clock::now();
        const Stop s = dbg ? dbg->cont(n).reason : m->run(n);
        const auto t1 = std::chrono::steady_clock::now();
        const double sec = std::chrono::duration<double>(t1 - t0).count();
        if (sec < best.seconds) {
            best.seconds = sec;
            best.instructions = m->instructions() - i0;
            best.cycles = m->cycles() - c0;
            best.stop = s;
        }
    }
    return best;
}

void report(const std::string& name, const Result& r, double clock_hz) {
    const double mips = static_cast<double>(r.instructions) / r.seconds / 1e6;
    // Simulated time against host time (as Machine::seconds()).
    const double sim_seconds = clock_hz > 0 ? static_cast<double>(r.cycles) / clock_hz : 0;
    std::printf("%-30s %10llu insns %8.3f s %8.2f MIPS %7.2fx real time%s\n", name.c_str(),
                static_cast<unsigned long long>(r.instructions), r.seconds, mips,
                sim_seconds > 0 ? sim_seconds / r.seconds : 0.0,
                r.stop == Stop::None ? "" : "  (stopped early)");
}

}  // namespace

int main(int argc, char** argv) {
    std::uint64_t n = 20'000'000;
    int repeat = 3;
    bool slow = false;
    bool synthetic = true;
    std::string board = "5wy19";
    std::vector<std::string> images;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--instructions" && i + 1 < argc)
            n = std::strtoull(argv[++i], nullptr, 0);
        else if (a == "--repeat" && i + 1 < argc)
            repeat = std::max(1, std::atoi(argv[++i]));
        else if (a == "--board" && i + 1 < argc)
            board = argv[++i];
        else if (a == "--slow")
            slow = true;
        else if (a == "--no-synthetic")
            synthetic = false;
        else if (a == "-h" || a == "--help") {
            std::printf("usage: simbench [--instructions N] [--repeat R] [--board B] [--slow] [--no-synthetic] [FIRMWARE...]\n");
            return 0;
        } else
            images.push_back(a);
    }

    for (const auto& w : kSynthetic) {
        if (!synthetic) break;
        const auto img = assemble_loop(w.body);
        double clock = 0;
        const Result r = measure(
            [&] {
                auto m = std::make_unique<Machine>(simple_board(img));
                clock = m->board().clock_hz;
                return m;
            },
            n, repeat, slow);
        report(w.name, r, clock);
    }
    for (const auto& path : images) {
        std::ifstream f(path, std::ios::binary);
        if (!f) {
            std::fprintf(stderr, "simbench: cannot read %s\n", path.c_str());
            return 1;
        }
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        double clock = 0;
        auto make = [&] {
            BoardConfig cfg = load_board(board, bytes);
            auto m = std::make_unique<Machine>(std::move(cfg.board));
            apply_board(*m, cfg);
            m->watchdog_frozen = true;
            clock = m->board().clock_hz;
            return m;
        };
        const auto slash = path.find_last_of('/');
        std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
        if (name.size() > 16) name = name.substr(0, 16);
        const Driver drivers[] = {Driver::Machine, Driver::Debugger, Driver::Breakpoint};
        const char* suffix[] = {"", " (debugger)", " (breakpoint)"};
        for (int d = 0; d < 3; ++d) {
            const Result r = measure(make, n, repeat, slow, drivers[d]);
            report(name + suffix[d], r, clock);
        }
    }
    return 0;
}
