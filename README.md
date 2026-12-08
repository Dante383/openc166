# openc166

An open-source toolchain for the Infineon C166 and C167 microcontrollers
(and ST10 parts): an assembler compatible with Keil A166, a disassembler, a
C167 simulator and a debugger with reverse execution. A C compiler, Clang
with a C166 back end, builds on top of it.

It grew out of ECU work (Siemens SIMK43 / 5WY19 engine controllers), so it is
good at the things that work needs: assembling payloads straight to a binary
at a fixed address, disassembling a flash dump into source that rebuilds byte
for byte, and running stock firmware in a simulator you can stop, inspect and
run backwards.

| Tool | What it does | Details |
|---|---|---|
| **Assembler** `openc166` | Keil A166 (and TASKING a166) source to a raw binary, Intel HEX, S-records or ELF with DWARF. Links several sources, as L166 would. | [docs/assembler.md](https://github.com/Dante383/openc166/blob/main/docs/assembler.md) |
| **Disassembler** `openc166-sim disasm` | Images to readable listings, or to source that reassembles to the same bytes. | [docs/disassembler.md](https://github.com/Dante383/openc166/blob/main/docs/disassembler.md) |
| **Simulator** `openc166-sim run`, `serve` | A cycle-counted C167 with its peripherals and boards. Runs the stock 5WY19 firmware and talks KWP2000 to real tools over a virtual K-line. | [docs/simulator.md](https://github.com/Dante383/openc166/blob/main/docs/simulator.md) |
| **Debugger** Python, VS Code, Ghidra | Breakpoints, watchpoints on memory, SFRs and bits, source-line stepping, snapshots, and stepping and running backwards. | [docs/debugger.md](https://github.com/Dante383/openc166/blob/main/docs/debugger.md) |
| **C compiler** | Clang for C166 with the TASKING Classic dialect, in [openc166-llvm](https://github.com/Dante383/openc166-llvm). | [docs/c-compiler.md](https://github.com/Dante383/openc166/blob/main/docs/c-compiler.md) |

Everything runs on Linux, Windows and macOS.

## Install

```sh
pip install openc166
```

This gives you the `openc166`, `openc166-sim`, `openc166-dap` and
`openc166-ghidra` commands and the `openc166` Python package. Wheels exist
for Linux, Windows and macOS on x86 and ARM, Raspberry Pi included; it needs
Python 3.9 or newer. `pipx install openc166` works too if you only want the
commands.

To build from source you need CMake 3.20 and a C++20 compiler:

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build
```

The assembler is `build/cli/openc166` and the shared library is in
`build/src/`. For the Python side, `pip install .` in the checkout.

## Getting started

The walk-through below uses [examples/hello.a66](https://github.com/Dante383/openc166/blob/main/examples/hello.a66): a whole
C167 program that starts from reset, sets up the serial port, sends
`Hi, C167!` and counts the characters in R5 and at `0F600H`.

### Assemble

```sh
openc166 examples/hello.a66 -l hello.lst
```

This writes `hello.bin`, the raw image from address 0, and a listing in the
Keil format:

```
00000000                        19    Start   PROC    NEAR
00000000  A55AA5A5              20            DISWDT                  ; no watchdog: ...
00000004  E65A5000              21            MOV     S0BG, #80       ; 9600 baud at 25 MHz
...
0000002A  9AB6FE70              39    Wait:   JNB     S0TIR, Wait     ; wait until the last character has gone
0000002E  7EB6                  40            BCLR    S0TIR
00000030  F6F4B0FE              41            MOV     S0TBUF, R4
```

The output format follows the extension: `-o hello.hex` gives Intel HEX,
`-o hello.s19` S-records, `-o hello.elf` ELF with DWARF line information.
Several sources on the command line are linked into one program.

### Disassemble

```sh
openc166-sim disasm hello.bin --count 6
```
```
000000  A55AA5A5     DISWDT
000004  E65A5000     MOV     S0BG, #50H
000008  AFE2         BSET    P3.10
00000A  AFE3         BSET    DP3.10
00000C  E6D81180     MOV     S0CON, #8011H
000010  7FB6         BSET    S0TIR
```

`--base 0x80000` says where the image lies, `--start` where to begin, and
`--symbols` takes names exported from Ghidra. With `--source` the whole
image comes out as assembly that openc166 turns back into the same bytes:

```sh
openc166-sim disasm hello.bin --source > round.a66
openc166 round.a66 -o round.bin && cmp round.bin hello.bin   # identical
```

### Simulate

Run it headless:

```sh
openc166-sim run hello.bin --instructions 100000
```
```
stopped: none at 028H after 100000 instructions (19.449 ms)
4 unmodelled access(es):
  SFR P3 (00FFC4H)               first read at 000008 (instruction 2), 2 addresses
  SFR DP3 (00FFC6H)              first read at 00000A (instruction 3), 2 addresses
```

The run ends with the registers the program used that the simulator does
not model yet (here the port pins), which is the to-do list when you bring
up new firmware. From Python you can drive the inputs and read the outputs:

```python
import openc166
from openc166 import sim

s = sim.Simulator.from_result(openc166.assemble_file("examples/hello.a66"))
s.cont(100_000)            # run 100 000 instructions
s.serial_receive()         # b'Hi, C167!\r\n'
s.read16(0xF600), s.r[5]   # (11, 11)
s.time                     # 0.0194 s of simulated time
```

For a real ECU image, pick its board: `--board 5wy19` runs the stock
Siemens 5WY19 firmware through its reset self-tests and into its
application, and `openc166-sim serve` puts its K-line on a TCP port where
gkflasher can identify it.

### Debug

The same simulator is a debugger. Breakpoints take addresses, symbols or
`file:line`, and stepping goes by source line:

```python
s = sim.Simulator.from_result(openc166.assemble_file("examples/hello.a66"))
bp = s.break_at("hello.a66:39")    # the first line of PutChar
s.cont()                           # Stop(reason='breakpoint', id=1)
s.where()                          # 'PutChar (examples/hello.a66:39)'
hex(s.r[4])                        # '0x48': 'H' is about to go out
s.delete(bp)
s.step_out()                       # back in Start, after the CALL

s.watch(0xF600, "write")           # watch the counter
s.cont(); s.cont()                 # two more characters sent
s.read16(0xF600)                   # 3
s.reverse_continue()               # back to the previous write: 2
s.reverse_step()                   # and onto the instruction that wrote it
s.where()                          # 'PutChar+0CH (examples/hello.a66:43)'
```

Reverse execution is exact, because the simulator replays from snapshots
and nothing in it depends on host time. Watchpoints also take SFRs
(`"S0TBUF"`) and single bits (`"PSW.Z"`, `"IEN"`).

The same thing is available in an editor: `openc166-dap` is a Debug Adapter
Protocol server, with a VS Code extension in
[editors/vscode](https://github.com/Dante383/openc166/blob/main/editors/vscode/README.md) and a one-line setup for Neovim.
`openc166-ghidra` makes the simulator a back end for Ghidra's Debugger, so
you can debug stock firmware inside your annotated Ghidra project
([docs/ghidra.md](https://github.com/Dante383/openc166/blob/main/docs/ghidra.md)).

## Status

The project is in development (version 0.x), but each piece is checked
against something real:

- **Assembler**: every instruction form of the C166 and C167 is compared
  byte for byte with Keil A166 V5.38 (over 5,000 checks of code bytes,
  addresses and symbol values). Keil's macros and MPL, conditional
  assembly, sections and linking work as in Keil; TASKING sources are read
  too, and Infineon's MiniMon rebuilds byte for byte from them. Not done:
  OMF-166 object files, and TASKING's `@DEFINE` macros.
  [docs/compatibility.md](https://github.com/Dante383/openc166/blob/main/docs/compatibility.md) has the exact behaviour.
- **Disassembler**: the whole 512 KB stock 5WY19 dump reassembles byte for
  byte.
- **Simulator**: the whole instruction set, interrupts and PEC, traps, the
  watchdog, ASC0, CAPCOM, GPT2, SSC, the A/D converter, both CAN
  controllers (bridged to SocketCAN, e.g. `vcan0`), on-chip ROM and AMD
  flash. The stock 5WY19 firmware passes its self-tests, runs its scheduler,
  answers gkflasher's identification, runs a whole KWP programming session
  and answers OBD on CAN. Not yet: GPT1, PWM and the ports,
  which are logged storage. Instruction timing is approximate.
- **Debugger**: breakpoints, watchpoints, stepping, reverse execution, DAP
  and Ghidra work. Conditions are Python, not Keil syntax; there is no
  call stack view yet.

## Documentation

- [Assembler](https://github.com/Dante383/openc166/blob/main/docs/assembler.md): command line, linking, output formats,
  Python and C APIs, testing against Keil
- [Disassembler](https://github.com/Dante383/openc166/blob/main/docs/disassembler.md): listings, round-trip source, API
- [Simulator](https://github.com/Dante383/openc166/blob/main/docs/simulator.md): what is modelled, `run` and `serve`,
  inputs and peripherals, the 5WY19
- [Debugger](https://github.com/Dante383/openc166/blob/main/docs/debugger.md): the Python debugger, VS Code and Neovim,
  Ghidra
- Reference: [Keil compatibility](https://github.com/Dante383/openc166/blob/main/docs/compatibility.md),
  [MPL macros](https://github.com/Dante383/openc166/blob/main/docs/mpl.md), [TASKING sources](https://github.com/Dante383/openc166/blob/main/docs/tasking.md),
  [board files](https://github.com/Dante383/openc166/blob/main/docs/boards.md), [debug information](https://github.com/Dante383/openc166/blob/main/docs/debug-info.md),
  [Ghidra debugging](https://github.com/Dante383/openc166/blob/main/docs/ghidra.md), [C compiler](https://github.com/Dante383/openc166/blob/main/docs/c-compiler.md) and
  its [runtime](https://github.com/Dante383/openc166/blob/main/runtime/README.md)
- Design notes: [debugger](https://github.com/Dante383/openc166/blob/main/docs/debugger-design.md),
  [C compiler](https://github.com/Dante383/openc166/blob/main/docs/c-compiler-design.md), [releasing](https://github.com/Dante383/openc166/blob/main/docs/releasing.md)
- Examples: [examples/](https://github.com/Dante383/openc166/tree/main/examples), including real ECU payloads in
  [examples/mtos/](https://github.com/Dante383/openc166/blob/main/examples/mtos/README.md)

## License

MIT; see [LICENSE](https://github.com/Dante383/openc166/blob/main/LICENSE). The bundled [doctest](https://github.com/Dante383/openc166/tree/main/third_party/doctest) test
framework is also MIT.

openc166 is not affiliated with Arm/Keil or Infineon. "Keil", "A166",
"C166", "C167" and "TASKING" are trademarks of their respective owners. The
names are used only to describe compatibility.
