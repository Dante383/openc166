# The debugger

The debugger is built into the [simulator](simulator.md): there is no
debug monitor on a target and no breakpoint hardware to run out of. You
get as many breakpoints and data watchpoints as you like, on memory, SFRs
or single bits, source-level stepping, snapshots, and exact stepping and
running backwards.

It has three front ends on one core:

- **Python**: `openc166.sim.Simulator`, for scripts, notebooks and tests;
- **VS Code and Neovim**, through the Debug Adapter Protocol server
  `openc166-dap`;
- **Ghidra's Debugger**, through `openc166-ghidra`, to debug stock
  firmware inside an annotated Ghidra project.

## Contents

- [A session in Python](#a-session-in-python)
- [Locations and symbols](#locations-and-symbols)
- [Breakpoints and watchpoints](#breakpoints-and-watchpoints)
- [Stepping](#stepping)
- [Reverse execution and snapshots](#reverse-execution-and-snapshots)
- [Looking at the machine](#looking-at-the-machine)
- [VS Code](#vs-code)
- [Neovim](#neovim)
- [Ghidra](#ghidra)
- [Limits](#limits)

## A session in Python

With [examples/hello.a66](../examples/hello.a66), which sends a greeting
on ASC0 and counts the characters at `0F600H`:

```python
import openc166
from openc166 import sim

s = sim.Simulator.from_result(openc166.assemble_file("examples/hello.a66"))
s.where()                          # 'Start (examples/hello.a66:20)'

bp = s.break_at("hello.a66:39")    # first line of PutChar
s.cont()                           # Stop(reason='breakpoint', id=1)
s.where()                          # 'PutChar (examples/hello.a66:39)'
hex(s.r[4])                        # '0x48': 'H'
s.delete(bp)
s.step_out()                       # back in Start, after the CALL

s.watch(0xF600, "write")
s.cont()                           # Stop(reason='watchpoint', id=2, access=('write', 62976, 2, 2, 1))
s.cont()                           # ... value 3, was 2
s.reverse_continue()               # back to the write of 2
s.reverse_step()                   # onto the instruction that wrote it
s.where()                          # 'PutChar+0CH (examples/hello.a66:43)'
```

`Simulator.from_result` loads the assembled program as ROM from address 0
together with its debug information, so labels and `file:line` work.

## Locations and symbols

A location is an address (`0x882D0`), a symbol (`"PutChar"`) or a source
line (`"hello.a66:39"`). Where names come from:

- **Debug information** from the assembler: `openc166 -g prog.json`, or
  `result.debug_info()` from Python. It maps every byte of code to its
  source line, through includes and macros, and carries the labels.
  `s.symbols.load_debug_info("prog.json")` loads it; `from_result` does
  that for you. A compiler's line markers (`# 42 "main.c"`) make the lines
  C lines. [debug-info.md](debug-info.md) has the format.
- **Ghidra**: run
  [`tools/ghidra/ExportOpenc166Symbols.py`](../tools/ghidra/ExportOpenc166Symbols.py)
  in Ghidra's Script Manager and load the JSON with
  `s.symbols.load_ghidra("fw.symbols.json")`; it brings the function
  names, labels and comments. A CSV export of the Symbol Table window
  works too.
- By hand: `s.symbols.add("main_loop", 0x8A000, function=True)`.

`s.where()` gives the PC as `symbol+offset (file:line)`;
`s.symbols.line_at(address)` and `s.symbols.address_of_line(file, line)`
translate between addresses and lines.

## Breakpoints and watchpoints

```python
bp = s.break_at("PutChar")
bp = s.break_at("hello.a66:39", condition=lambda m: m.r[4] == ord("!"))
wp = s.watch(0xF600, "write")
wp = s.watch("S0TBUF", "write")              # an SFR
wp = s.watch("PSW.Z", "change")              # one bit
wp = s.watch(0xE79E, "rw", size=2, condition=lambda m: m.read16(0xE79E) > 100)
s.delete(bp)
```

- A breakpoint stops **before** the instruction at its address runs.
- A watchpoint stops **after** the access, with `Stop.access` =
  `(kind, address, size, value, old value)`. The kinds are `"read"`,
  `"write"`, `"rw"` and `"change"` (only writes that change the value;
  for a bit, only that bit).
- Conditions are Python callables that receive the simulator. A condition
  that raises stops execution and prints the traceback, so mistakes do not
  go unnoticed.
- `s.stop_on_unmodelled = True` also stops at the first access to a
  register the simulator does not model.

## Stepping

| Call | gdb | What |
|---|---|---|
| `step()` | `stepi` | one instruction; an EXT or ATOMIC sequence counts as one |
| `step_over()` | `nexti` | one instruction, running calls to their return |
| `step_line()` | `step` | to the next source line, into calls |
| `step_line(over=True)` | `next` | to the next source line, over calls |
| `step_out()` | `finish` | until the current routine returns |
| `cont()` | `continue` | until a breakpoint, watchpoint or other stop |

`step_line()` steps until the PC leaves the code of the current source
line: the C line of a line marker when the code has one, else the assembly
line. A C line may be many instructions in several places; all of them
count as the line. When a step returns into the middle of a caller's line,
the rest of that line runs too, so the step ends at the start of a line,
as in gdb. Without line information it steps one instruction. A
breakpoint, watchpoint or `request_stop()` ends any of them early.

## Reverse execution and snapshots

| Call | What |
|---|---|
| `reverse_step()` | back one instruction |
| `reverse_continue()` | back to the previous breakpoint or watchpoint hit |
| `goto(n)` | to the state after `n` instructions |
| `save()`, `load(snap)` | a snapshot of the whole machine, by hand |

The simulator keeps a snapshot every `interval` instructions (20 000 by
default) and thins out the oldest beyond `limit`:
`s.set_history(interval=20000, limit=256)`. Going back restores the
snapshot before the target and runs forward again; reverse continue
replays each segment looking for the last hit. Because nothing depends on
host time and host input is logged with its cycle, the replay is exact.

`reverse_continue()` with a write watchpoint answers "who last wrote this
address?", which is the question most debugging of firmware comes down to.

Changing state by hand (registers, memory) clears the history, because a
replay would not repeat the change. Loading a snapshot by hand, or sending
new input after going back, starts a new timeline: input recorded after
that point is dropped. `s.history_start` is the earliest instruction you
can go back to; a `Stop` with `history_start=True` hit it.

## Looking at the machine

```python
s.r[4], s.r                         # one register, or all sixteen
s.pc, s.csp, s.psw, s.flag("Z")
s.sfr["S0CON"]                      # SFRs by name or address
s.read(0xF600, 16), s.read16(0xF600)
s.data_address(0x4000)              # where a data address goes through the DPPs now
s.describe(0xF600)                  # 'IRAM'
s.ext                               # the active EXT sequence, if any
for i in s.disassemble(count=5):
    print(hex(i.address), i.text)
```

Assignments work the same way (`s.r[4] = 0`, `s.sfr["P2"] = 0xFF`,
`s.write16(a, v)`), and `s.pc = 0x1234` moves the PC. Memory reads are
free of side effects: reading `S0RBUF` from the debugger does not clear
the receive flag.

## VS Code

`openc166-dap` (also `python -m openc166.dap`) speaks the Debug Adapter
Protocol. [editors/vscode](../editors/vscode/README.md) is a small
extension that registers it: copy or symlink the folder to
`~/.vscode/extensions/openc166-debug` and reload. Set `openc166.python` if
the package lives in another interpreter.

```json
{
  "configurations": [
    {
      "type": "openc166", "request": "launch", "name": "My payload",
      "program": "${workspaceFolder}/hello.a66", "board": "c167"
    },
    {
      "type": "openc166", "request": "launch", "name": "Stock 5WY19",
      "image": "${workspaceFolder}/ca663057.bin", "board": "5wy19",
      "ghidraSymbols": "${workspaceFolder}/ca663057.symbols.json",
      "watchdogFrozen": true
    }
  ]
}
```

| Attribute | Meaning |
|---|---|
| `program` | an openc166 source to assemble and run, with source-level debugging |
| `image` | or: a binary loaded as flash or ROM from address 0 |
| `board` | a built-in board or a board file (default `c167`) |
| `includeDirs` | `$INCLUDE` directories for `program` |
| `debugInfo`, `debugInfoOffset` | debug information (`openc166 -g`) for an `image`, and an offset added to its addresses |
| `ghidraSymbols` | symbols exported from Ghidra |
| `watchdogFrozen` | the watchdog never resets the CPU |
| `stopOnUnmodelled` | stop at accesses to registers nothing models |
| `stopOnReset` | stop at the reset vector after a watchdog or SRST reset; without it each reset is written to the debug console |
| `stopOnEntry` | stop at the reset vector (default true) |

What works:

- Breakpoints in the source, with conditions; step over and step into go
  by source line, or by instruction in the disassembly view.
- Step back and reverse continue from the toolbar.
- Data breakpoints: add `0xFC40`, `S0TBUF` or `PSW.Z` to the Watch view
  and choose "Break on Value Change".
- The Debug Console takes register and SFR names, symbols, `[address]`,
  or Python with `s` bound to the simulator.
- Breakpoints on function names, and on instructions in the disassembly
  view.
- The registers, the PSW flags and the system registers in the Variables
  view; the memory view, with writes; the disassembly view.

## Neovim

With nvim-dap:

```lua
require("dap").adapters.openc166 = {
  type = "executable", command = "python3", args = { "-m", "openc166.dap" },
}
```

and launch configurations with the attributes above.

## Ghidra

`openc166-ghidra` is a back end for Ghidra's Debugger (Trace RMI, Ghidra
11 and later). The firmware runs in the simulator, and Ghidra's dynamic
listing follows the PC through your annotated program: your labels and
comments, Ghidra's registers and memory views, breakpoints and
watchpoints set from the listing, Step Back and Resume Back. Each stop is
a snapshot in Ghidra's Time window.

```sh
pip install openc166 protobuf
python3 -m openc166.ghidra --install-launcher /path/to/ghidra_12.2_PUBLIC
```

Then choose **openc166 simulator** in the Debugger's launch menu.
[ghidra.md](ghidra.md) has the setup, the launch options and the limits.

## Limits

- No call stack yet: one frame.
- Conditions are Python, not Keil's expression syntax.
- The simulator is not real hardware: see
  [simulator.md](simulator.md#what-the-core-models) for what is modelled
  and how closely. Peripherals that are logged storage (GPT1, PWM, ports)
  do nothing by themselves.
- The K-line bridge (`openc166-sim serve`) runs in its own process, so you
  cannot yet stop at a breakpoint while gkflasher talks to the ECU.
