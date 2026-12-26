# The simulator

openc166 simulates a C167 and the board around it: the CPU core with its
interrupts, traps and watchdog, the on-chip peripherals that firmware
needs to boot and talk, and the external memory and devices on the chip
selects, described by a [board file](boards.md). It runs the stock
Siemens 5WY19 firmware through its reset self-tests and into its
application, which answers gkflasher on a virtual K-line.

Time in the simulator is a cycle count; nothing reads the host's clock.
So every run is reproducible, a snapshot holds the whole machine, and the
[debugger](debugger.md) can step and run backwards exactly.

The simulator is the C++ core in `src/sim/`, exported through the C API in
[openc166.h](../include/openc166/openc166.h) and the Python module
`openc166.sim`. The plan behind it is in
[debugger-design.md](debugger-design.md).

## Contents

- [Quick start](#quick-start)
- [Command line](#command-line)
- [Python](#python)
- [Boards](#boards)
- [What the core models](#what-the-core-models)
- [Peripherals](#peripherals)
- [K-line and gkflasher](#k-line-and-gkflasher)
- [CAN and SocketCAN](#can-and-socketcan)
- [The 5WY19](#the-5wy19)
- [The 5WY14](#the-5wy14)
- [Status](#status)

## Quick start

```sh
openc166 examples/hello.a66                      # hello.bin, from address 0
openc166-sim run hello.bin --instructions 100000
```

```python
import openc166
from openc166 import sim

s = sim.Simulator.from_result(openc166.assemble_file("examples/hello.a66"))
s.cont(100_000)
print(s.serial_receive())        # b'Hi, C167!\r\n'
```

A firmware image:

```python
s = sim.Simulator.from_file("ca663057.bin", board="5wy19")
s.watchdog_frozen = True
s.set_adc(1, 0x2A0)              # supply voltage, or the boot block resets
s.run_for(0.5)                   # half a second of simulated time
print(s.where(), s.einit_done)
```

## Command line

### `openc166-sim run`

Runs an image headless and reports what it touched that the simulator does
not model.

```sh
openc166-sim run image.bin --board 5wy19 --instructions 5000000 --freeze-watchdog
```

| Option | Meaning |
|---|---|
| `--board BOARD` | a built-in board (`c166`, `c167`, `c167cr`, `c167cs`, `5wy19`, `5wy19_dev`, `5wy14`) or a board file; default `c167` |
| `--instructions N` | how many instructions to run (default 1 000 000) |
| `--break LOC` | stop at an address or symbol (may be repeated) |
| `--symbols FILE` | names exported from Ghidra (JSON or CSV) |
| `--freeze-watchdog` | the watchdog never resets the CPU |
| `--stop-on-reset` | stop at the first watchdog or SRST reset |
| `--trace N` | print the last N instructions before the stop |
| `--pin PIN=LEVEL` | an input pin's level (`P2.10=1`) or a whole port (`P2=0x0400`); may be repeated |

The image is loaded as the board's `$IMAGE`, for the bare-chip boards ROM
on CS0 from address 0. The output ends with the registers and addresses
the firmware used that nothing models yet, grouped by register, with the
first access to each:

```
stopped: none at 028H after 100000 instructions (19.449 ms)
4 unmodelled access(es):
  SFR P3 (00FFC4H)               first read at 000008 (instruction 2), 2 addresses
  SFR DP3 (00FFC6H)              first read at 00000A (instruction 3), 2 addresses
```

That list is the modelling to-do when you bring up new firmware.

If the watchdog or `SRST` reset the CPU during the run, the resets come
right after the `stopped:` line, with the time, the last instruction before
each and whether `EINIT` had run. Evenly spaced resets are flagged as a
loop: the firmware boots, goes wrong and is reset again, which otherwise
looks like a running ECU (as with an image that is missing part of its
code):

```
18 reset(s): 18 watchdog
  watchdog reset at 0.173222 s, pc 08F4EE (instruction 1810331)
  watchdog reset at 0.346445 s, pc 08F526 (instruction 3620676)
  watchdog reset at 0.519668 s, pc 08F526 (instruction 5431021)
  ...
  watchdog reset at 3.118006 s, pc 08F526 (instruction 32586196)
  every 173.2 ms: a reset loop
```

`serve` logs the first five resets as they happen, then a count every
10 seconds.

### `openc166-sim serve`

Runs the ECU in real time and serves its serial port (ASC0) over TCP for
host tools. See [K-line and gkflasher](#k-line-and-gkflasher).

```sh
openc166-sim serve image.bin --board 5wy19 --adc 1=0x2A0 --port 5555
```

| Option | Meaning |
|---|---|
| `--board BOARD` | as for `run`; default `5wy19` |
| `--port N`, `--host H` | where to listen (default `127.0.0.1:5555`) |
| `--raw` | a plain `socket://` stream instead of RFC 2217 |
| `--serial` | a plain serial line, not a K-line: no bus echo and no fast-init handling |
| `--adc CH=VALUE` | an A/D channel input, e.g. `1=0x2A0` (default 200H on every channel; may be repeated) |
| `--pin PIN=LEVEL` | as for `run` |
| `--can [N=]IFACE` | connect CAN controller N (default 1) to a SocketCAN interface, e.g. `--can 2=vcan1` (Linux; may be repeated); see [CAN and SocketCAN](#can-and-socketcan) |
| `--boot-mode` | 5WY19: erase the application signature at `9FFF0H` so the boot block runs |
| `--symbols FILE` | names exported from Ghidra |
| `-v` | log the traffic |

## Python

`openc166.sim.Simulator` is the simulator and the debugger in one object.
This section covers running and feeding it; breakpoints, stepping and
reverse execution are in [debugger.md](debugger.md).

### Creating one

- `Simulator(image_bytes, board="c167", symbols=None)`
- `Simulator.from_file(path, board="c167", symbols=None)`
- `Simulator.from_result(result, board="c167")`: an assembled program
  (`openc166.assemble...`) as ROM from address 0, with its debug
  information loaded, so source lines and labels work.
- `Simulator.BOARDS` lists the built-in boards. It is a context manager;
  `close()` frees it.

### Running

| Call | Runs until |
|---|---|
| `cont(max_instructions=None)` | a breakpoint, watchpoint or other stop, or the limit |
| `run_for(seconds)` | that much simulated time has passed |
| `run_until_cycle(cycle)` | the cycle count reaches `cycle` |
| `step()` | one instruction (an EXT or ATOMIC sequence counts as one) |
| `reset(kind)` | resets: `"power-on"`, `"software"`, `"watchdog"` or `"hardware"` |

Each returns a `Stop` with the `reason`: `"none"` (the limit ran out),
`"breakpoint"`, `"watchpoint"`, `"unmodelled"`, `"powerdown"`, `"idle"`,
`"halted"` or `"undefined"`. `request_stop()`, from another thread or a
callback, ends a run early.

`instructions`, `cycles` and `time` (seconds since power-on) say how far
it got; `einit_done` whether the firmware has run `EINIT`.

### State

- `r[0]`..`r[15]`: the registers of the current bank (`r.all()` reads
  all sixteen in one call); `pc`, `ip`, `csp`, `psw`, `flag("Z")`.
- `sfr["S0BG"]` or `sfr[0xFEB4]`: SFRs and ESFRs by name or address
  (`sfr.many([...])` reads several in one call). SFRs of modelled
  peripherals go through the peripheral: `sfr["T6"]` is the running count,
  and setting `T6CON` from a script starts or stops the timer.
- `read(address, size)`, `write(address, data)`, `read16`, `write16`:
  memory without side effects (a read of `S0RBUF` does not clear
  anything); `write` also patches ROM and flash images.
- `data_address(a)`: the physical address a 16-bit data address goes to
  now, through the DPPs or an active `EXTP`/`EXTS`.
- `describe(address)`: what answers there (`"IRAM"`, `"SFR"`,
  `"CS0:flash"`, ...).
- `save()` and `load(snapshot)`: the whole machine, devices included
  (except devices written in Python).

### Inputs and outputs

| Call | What |
|---|---|
| `serial_send(data, framing_error=False, bit8=False)` | bytes into ASC0, framed at the current baud rate; `bit8` sets the 9th data bit of every byte, for the 9-bit modes 4 and 5 (mode 5 only receives frames that have it set) |
| `serial_break(seconds)`, `fast_init(payload)` | a break, or a KWP2000 fast init followed by `payload` |
| `serial_receive(baud=None)` | what the CPU sent since the last call; with `baud`, only bytes sent within 3 % of that rate |
| `serial_receive_baud()` | the same as `(byte, baud)` pairs |
| `serial_receive9()` | `(value, baud)` pairs with all data bits: in modes 4 and 5 bit 8 is the 9th bit |
| `serial_echo` | the K-line echo: the CPU hears its own bytes |
| `can_send(id, data, controller=1, extended=False, remote=False)` | a frame from another node on the bus of CAN controller 1 or 2; also `can_send(CanFrame(...))` |
| `can_receive(controller=1)` | the `CanFrame`s the controller sent since the last call (`str(f)` is cansend's `7E8#0441...`) |
| `can_bitrate(controller=1)` | the bit rate BTR gives now |
| `set_adc(channel, value)` | a 10-bit A/D input |
| `capcom_edge(channel, rising)` | an edge on a CAPCOM input, for capture modes |
| `capcom_output(channel)` | the level of a CAPCOM output |
| `set_pin("P2.10", level)`, `set_port("P2", value, mask=0xFFFF)` | the external level of input pins; a change on a CAPCOM pin is an edge for its capture mode, P3.0/T0IN and P2.15/T7IN count edges for CAPCOM counter mode, and P3.2/CAPIN triggers the GPT2 capture |
| `pin("P7.0")`, `pins("P7")` | the levels on the pins now: outputs as driven (PWM included), inputs as set |
| `on_ssc(reply)` | `reply(word_sent, p6)` answers each SSC transfer; P6 holds the chip selects |
| `interrupt("S0RIC")` | sets an interrupt request flag |
| `nmi()` | a non-maskable interrupt |
| `attach(cs, read, write, peek=None, poke=None)` | a device written in Python on chip select 0..4: `read(address)` returns a byte, `write(address, value)` takes one |

Host input is logged with its arrival cycle, so reverse execution replays
it exactly. Devices attached from Python are not part of snapshots, so
reverse execution does not replay them. Their `read` and `write` serve the
CPU and PEC transfers; the accesses that must not have side effects
(instruction fetch, PEC pointers, and `read()`/`write()` from a script or
the debugger) go to `peek` and `poke`, and without them read 0FFH and are
ignored. A RAM in Python passes the same functions for both, and code runs
from it only with a `peek`.

### Options and diagnostics

- `watchdog_frozen`: the watchdog never resets the CPU.
- `stop_on_unmodelled`: stop at the first access to a register nothing
  models.
- `unmodelled`: the list of such accesses so far (what, read or write, PC
  and instruction number); `clear_unmodelled()`.
- `resets`: the watchdog and SRST resets since power-on, oldest first, as
  `ResetRecord`s (`kind`, `time`, `cycle`, `instruction`, `pc` of the last
  instruction before the reset, `einit`); the last 4096 are kept and
  `reset_total` counts all of them. A power-on reset clears them, loading a
  snapshot drops the ones after it; `clear_resets()`. Resets a script asks
  for with `reset("watchdog")` or `reset("software")` are listed too.
- `stop_on_reset`: stop at the reset vector after a watchdog or SRST
  reset (`Stop.reason == "reset"`).

## Boards

A board file in JSON says which chip, which devices on which chip
selects, the reset configuration and the default inputs;
[boards.md](boards.md) describes the format. `board=` and `--board` take a
built-in board, the path of a file or the JSON text:

- `5wy19`: C167CS-LM at 24 MHz; an Am29F400BB flash on CS0, seen at 0
  and 80000H, and on CS1 at 100000H, with its command set and the board's
  data line order; nothing on CS2; the 74HC574
  latch in the CS3 window at 0A000H; XRAM1 (0E000H, 2 KB) and XRAM2
  (0C000H, 6 KB) and the CAN1/CAN2 controllers (0EF00H/0EE00H) through
  XPERCON.
- `5wy19_dev`: the 5WY19 development unit: an Am29F800BB (1 MB) and a
  128 KB SRAM (HY628100B, 8-bit) on CS2; see
  [boards.md](boards.md#the-5wy19-development-unit).
- `5wy14` (SIMK41): C167CS-LM at 16 MHz; an Am29F200BB (256 KB) on CS0,
  seen every 40000H (the program at 50000H, the calibration at 48000H, as
  gkflasher reads them) and again on CS1 at 80000H; 8 KB of RAM in the CS2
  window at 0C000H. See [The 5WY14](#the-5wy14).
- `c167cs`, `c167cr`, `c167`, `c166`: the bare chip with the image as ROM
  on CS0, mirrored every image size.

A board file can also give the chip's on-chip mask ROM (`irom`) and other
flash chips (Am29F200BT, Am29F400BT, Am29F800BB/BT as in Bosch ME7.x).

## What the core models

- The whole instruction set, decoded from `src/isa/c166.tbl`. Flags follow
  the instruction set manual; an instruction that writes PSW itself
  (`POP PSW`, `BCLR PSW.3`) keeps the value written, not its flag update.
  They are checked by unit tests, not yet against a real C167 (design §6:
  the MiniMon oracle is the next step).
- The ignored 4th byte of the `reg,#data8` forms (ADDB, ADDCB, SUBB, SUBCB,
  CMPB, XORB, ANDB, ORB, MOVB: opcodes 07H..77H, E7H) is ignored as on the
  chip: the manual writes them `op RR ## xx`, and Bosch compilers put 0FFH
  there. The assembler writes 00H; the disassembler decodes any value and,
  as for every instruction whose text would not reassemble to the same
  bytes, lists a non-zero byte as `DB`.
- Register banks in IRAM through CP; DPP paging; EXTR, EXTP(R), EXTS(R)
  and ATOMIC, which also block interrupts. The debugger steps a sequence as
  one unit.
- System stack with STKOV/STKUN traps. The circular stack of
  SYSCON.STKSZ is **not** modelled: SP moves freely.
- Hardware traps (NMI, stack, UNDOPC, PRTFLT, ILLOPA, ILLINA) with TFR; a
  class B trap aborts the instruction, but side effects already done stay.
- Interrupts by ILVL and GLVL, with PEC for levels 14 and 15. The interrupt
  table is the C167's (`c167_interrupts()`); the ESFR IC addresses of
  CC16..CC31, T7, T8, PWM and XP0..XP3 are from memory of the data sheet
  and should be checked against the firmware's vector use.
- SRST, EINIT, IDLE, PWRDN, SRVWDT, DISWDT. Watchdog at fCPU/2 or /128 with
  WDTREL, and reset flags: power-on sets LHWR, SHWR, SWR; watchdog WDTR,
  SHWR, SWR; SRST SWR. EINIT clears SWR, SHWR, LHWR; SRVWDT clears WDTR.
  SYSCON's configuration bits lock at EINIT.
- Chip selects from ADDRSELx/BUSCONx (BUSACT), with ADDRSEL2 and 4 taking
  priority over 1 and 3.
- The on-chip mask ROM, when the board gives one (`irom`, see
  [boards.md](boards.md#on-chip-rom)), mapped by SYSCON.ROMEN and ROMS1.
- Time: 2 cycles per instruction word, +2 for a taken branch, MUL 10, DIV
  20. No wait states by default. With the `bus_timing` option every data
  access through a chip select costs one bus cycle by its BUSCONx: 2
  states demultiplexed or 3 multiplexed, + 15 - MCTC wait states, + 1 when
  MTTC is 0, + 1 for ALECTL (really one TCL), twice for a word on an 8-bit
  bus; code fetched through a chip select pays what its bus cycle costs
  beyond 2 states per word. On-chip ROM, XRAM, internal RAM and SFRs are
  free. Fetch and data are not overlapped and READY is not modelled.
  With `bus_timing` every instruction runs on the generic executor (the
  pre-resolved fast path and its bursts do not count bus cycles), so it is
  slower. Peripherals schedule events on this clock.
- Every SFR without a model is plain storage, and its first read and first
  write are logged with the PC.

## Peripherals

- **ASC0** in its asynchronous modes: frame timing from `S0BG` and
  `S0BRS`, the transmit buffer and shift register (`S0TBIR`, `S0TIR`),
  receive (`S0RIR`) with overrun and framing errors, loopback. Input from
  the host is a byte stream or a low pulse of a given length (a break),
  which the UART frames at its current baud rate when it samples the stop
  bit. A low pulse is either reported after it ended (`serial_break`)
  or held from now (`serial_hold_low`); while a held pulse lasts, RXD0
  (P3.11 as an input) reads 0, otherwise the idle line reads 1. An echo
  (`serial_echo`, loopback) is received together with the end of its
  transmission. Parity is not checked.
- **CAPCOM**: timers T0, T1, T7, T8 in timer mode (`T01CON`,
  `T78CON`), with reload and overflow interrupts (counter mode is
  clocked by GPT2 T6 overflow/underflow, `TxI=000`, or by selected
  T0IN/T7IN pin edges, `TxI=001/010/011` on T0/T7), and the
  channels CC0..CC31 (`CCM0`..`CCM7`). Compare modes 0..3 interrupt
  at exact match times (mode 1 toggles the channel output, mode 3 sets it
  and the overflow clears it; modes 2 and 3 match once per period); a
  CPU write to `Tx` enables a fresh comparison (UM 16.5).
  Capture modes latch the timer on an input edge from a script
  (`capcom_edge`). Double-register compare mode is not modelled.
- **SSC** as SPI master: transfers timed from `SSCBR`, `SSCTIR` and
  `SSCRIR`, the reply from a script (`on_ssc`) or 0000H.
- **GPT2**: timers T5 and T6 in timer mode (`T5CON`, `T6CON`), counting
  fCPU / 2^(TxI + 2) up or down, with overflow/underflow interrupts
  (`T5IR`, `T6IR`) and the T6 reload from `CAPREL` (`T6SR`), which toggles
  `T6OTL`. Counter and gated modes and T5 clocked by T6 hold the timer;
  the external direction input is not modelled. A selected CAPIN or
  T3IN/T3EUD transition latches T5 into `CAPREL` when `T5SC`=1, clears
  T5 when `T5CLR`=1, and sets `CRIR` (section 10.2.2). The Bosch EDC15
  and ME7 boot ROMs run their scheduler from T6.
- **A/D converter**: single, continuous and scan conversions of 10-bit
  values set from scripts (`set_adc`), 250 cycles each. Setting ADST
  while a conversion runs aborts it and starts again with the new ADCON,
  as the C167CR User's Manual describes. The inputs survive CPU resets;
  only the first power-on sets them to 200H.
- **Flash** on a chip select: the AMD command set (program, erase,
  autoselect, status polling) on the virtual clock; see
  [boards.md](boards.md#flash).
- **CAN1 and CAN2**, the 82527-style full-CAN controllers: 15 message
  objects with the MCR flag pairs (MSGVAL, TXRQ, NEWDAT, MSGLST/CPUUPD,
  RMTPND, INTPND, RXIE, TXIE), acceptance through `GMS`, `UGML`/`LGML`
  and, for object 15, `UMLM`/`LMLM`; standard and extended identifiers,
  remote frames (a transmit object answers one), `INTID` and the XP0/XP1
  interrupt, `TXOK`/`RXOK` and the status change interrupt. A frame takes
  its frame time at the rate `BTR` gives (a quantum is 2 (BRP + 1)
  clocks, times 8 with DIV8X), without stuff bits. Some other node always
  acknowledges, so there are no error frames, error counters, `EWRN` or
  `BOFF`; object 15's double buffer and the port selection in `PCIR` are
  not modelled. Frames from the host are logged like ASC0 input, so
  reverse execution replays them.
- **PWM**: the four channels with `PTx`, `PPx`, `PWx` and its shadow
  latch, counting fCPU or fCPU / 64 (`PTIx`), in edge-aligned and
  center-aligned mode, burst mode (`PB01`) and single-shot mode (`PS2`,
  `PS3`). Each period start loads the shadow and sets `PIRx`, which with
  `PIEx` requests the PWM interrupt. The output is high while `PTx` is at
  or above the shadow and goes to P7.0..P7.3 XORed with the latch.
- **Ports** P0L..P8: an input pin (`DPx` = 0, or an open-drain output
  holding 1) reads its external level, set by `set_pin`/`set_port`, a board
  file or `--pin`; an output reads its latch. P5 is input only. CAPCOM
  compare modes 1 and 3 drive their pins (P2, P8, P1H.4..7, P7.4..7)
  through the port latch. The input functions (CAPCOM capture, T0IN/T7IN,
  GPT1 and GPT2 inputs) see the pin: an edge comes from the outside on an
  input, from a write to the latch on an output (a software trigger, UM
  7.1), or from a `DPx`/`ODPx` change that moves the level. External levels survive CPU resets and are
  part of snapshots. A pin whose level was never set keeps the level it
  last drove as an output (its charge; 0 after a reset). RXD0 (P3.11) is the exception:
  its external level is ASC0's serial line, 1 when idle and 0 while the
  host holds it low (`serial_hold_low`), whatever `set_pin` says.
  `P5DIDIS` and the alternate
  functions of other pins (`TxD0`, the bus on P0/P1) are not modelled.
- **GPT1** on C167: T2, T3 and T4 (UM 10.1) in timer and gated timer
  modes, counting fCPU / 2^(TxI + 3), counter mode on TxIN edges (T2IN
  P3.7, T3IN P3.6, T4IN P3.5) and incremental interface mode on TxIN and
  TxEUD (T2EUD P5.15, T3EUD P3.4, T4EUD P5.14). `TxUD`/`TxUDE` and TxEUD
  set the direction. Wraps set TxIR; T3's toggle `T3OTL`, whose
  transitions clock T2/T4 in counter mode (`TxI=1xx`, the 32/33-bit
  concatenation) and trigger their reload of T3. T2/T4 in reload mode load
  T3 on a T3OTL or TxIN edge (T4 wins when both trigger); in capture mode
  they latch T3 on a TxIN edge. Software changes to `T3OTL` trigger
  nothing. A reserved mode holds the count and its `TxCON` write is logged
  as unmodelled. T3OUT and pin synchronization delays are not modelled.

## K-line and gkflasher

`openc166-sim serve` runs the ECU and serves ASC0 at
`rfc2217://localhost:5555` (pyserial's network serial port; `--raw` gives
a plain `socket://` stream instead). gkbus takes that URL as a serial
K-line port, unchanged, and so does gkflasher:

```sh
openc166-sim serve ca663057.bin --board 5wy19 --adc 1=0x2A0 --port 5556
python3 gkflasher.py -p kline -i rfc2217://127.0.0.1:5556 --id
```

With the stock application this prints "Found! SIMK43 2.0 4mbit", the
calibration `ca663057` / `G7DCMQ1A`, the identification block (boot block
`KR77025242`, program `KR77025161`) and "Immo seems to be disabled".
(gkflasher reads `gkflasher.yml` from its working directory.)

The bridge acts as a K-line interface: the tester's bytes come back to it
as the bus echo, the ECU hears its own transmission, and a break from the
tester is a fast init. pyserial's RFC 2217 client waits for an
acknowledgement of break on and off, which stretches the 25 ms low and the
gap after it to about 75 ms each, too long for the 5WY19; so a break
shorter than 150 ms is replayed as the standard pattern (25 ms low, 25 ms
high, then the tester's next bytes). Simulated time is paced to real time
(a Release build of the library runs the 5WY19 at about 1.3x real time; a
Debug build is too slow for a live tester). Bytes the ECU sends at a baud
rate other than the tester's are dropped.

`--boot-mode` erases the application signature at 9FFF0H in the loaded
image, so `BL_validate_app_launch_or_download` (088000H) runs the boot
block's download loop instead of the application. `--adc 1=...` matters:
the loop resets the CPU while A/D channel 1 (the supply, presumably) reads
below 0C4H.

## CAN and SocketCAN

On Linux, `openc166-sim serve --can N=IFACE` connects CAN controller N to
a SocketCAN interface: frames the ECU sends appear there, and frames
other programs send there reach the ECU. A virtual interface (`vcan`)
needs no hardware:

```sh
sudo modprobe vcan
sudo ip link add dev vcan0 type vcan && sudo ip link set up vcan0
sudo ip link add dev vcan1 type vcan && sudo ip link set up vcan1
openc166-sim serve ca663057.bin --board 5wy19 --adc 1=0x2A0 --can 1=vcan0 --can 2=vcan1
```

```sh
candump vcan0                    # 316, 329, 545 and 2A0 every 10 ms
cansend vcan1 7E0#02010C0000000000
candump vcan1                    # 7E8 [8] 04 41 0C ...: engine speed
```

The serial port is served at the same time. `vcan` has no bit timing:
the controller's `BTR` sets only how long the ECU's own frames take in
simulated time. The bridge moves frames between slices of a few ms of
simulated time, paced to real time, so on a real interface (`can0`) the
ECU's frames go out in small bursts. From Python, the same bridge is
`openc166.canbridge.CanBridge(sim, "vcan0", controller=1)`, polled with
`poll()` between runs.

Windows has no SocketCAN; there `can_send` and `can_receive` are the way
in.

## The 5WY19

### The boot block on the K-line

What the stock boot block does, as the simulator shows it:

- It listens at 250 baud and takes the byte 0E0H as the wake-up: the 25 ms
  low of a fast init is a start bit and five zero bits at that rate. Then it
  switches to 10400 baud and expects StartCommunication within about 24 ms.
- It checks its own echo byte by byte while sending.
- It times the P2 delay before a response by sending a dummy byte at about
  250 kbaud (`S0BG = 2`), which a tester at 10400 baud does not receive.
- StartCommunication answers `C1 EF 8F`; StartDiagnosticSession 85H,
  AccessTimingParameters, ReadEcuIdentification (80H gives the
  `KR77025242--KR77025161--G7DCMQ1A...` block, 8CH the boot block version)
  and TesterPresent work.
- SecurityAccess answers 37H (time delay) for about 10 s after power-on.
  Level 01H uses the key gkflasher computes (for this image the seed 6A79H
  gives D9D7H, which the boot block compares with a copy in flash); level
  0FDH compares with a 4-byte key stored after its seed at 3F60H.
- It also talks KWP2000 over CAN1 at 500 kbit/s (`BTR = 2701H`):
  ISO-TP on 7E0H/7DFH in and 7E8H out (`10 85` answers `50 85`, `1A 8C`
  starts a multi-frame answer). CAN2 gets objects for 0E0H, 0DFH and 0E8H.
- ReadMemoryByAddress of flash needs level 0FDH: at level 01H, which
  gkflasher uses, it answers 33H. gkflasher's automatic identification
  (reading 4 bytes at 90040H, expecting `ca66`) therefore fails in boot
  mode and it offers its manual ECU list. At level 0FDH the same read
  returns `ca663057`.

### The application

With the application signature intact, the reset path calls the
application, which:

- runs its task scheduler from CAPCOM channel CC26 in compare mode 1 on
  T8 (fCPU / 128): the CC26 vector (0E8H) jumps to 0AB7B0H, which sets the
  main loop's flag (0FD64H.4) every fifth call;
- enables compare interrupts on CC4, CC11, CC19, CC21, CC26 and capture
  inputs on CC10, CC13, CC30 (crank and cam, presumably: on P2.10,
  P2.13 and P7.6, which `set_pin` drives), T1 and T8 overflows, ADC, SSC,
  PWM and CAN2 (XP1);
- runs all four PWM channels (`PWMCON0 = 08FFH`, burst mode on 0 and 1)
  and takes the channel 3 period interrupt at level 9, about 300 times a
  second: its handler (0AC034H) loads a new period and width into PP3/PW3
  when the application asks for one;
- talks to its driver chips on the SSC, about 600 words a second, with
  the chip select on P6.7;
- broadcasts on CAN1 (500 kbit/s, `BTR = 3601H`) every 10 ms: 316H,
  329H, 545H and 2A0H, the usual Siemens engine frames, and listens for
  43FH, 1F0H and 153H;
- answers OBD-II on CAN2 (500 kbit/s): requests on 7E0H and 7DFH, answers
  on 7E8H (`01 0C` engine speed, `09 02` the VIN as an ISO-TP first
  frame); objects for 6A0H..6A4H are set up there too;
- answers on the K-line like the boot block (its ReadEcuIdentification
  block lacks the VIN part), and at SecurityAccess level 01H, with
  gkflasher's key, lets ReadMemoryByAddress read 90040H: `ca663057`, which
  gkflasher's table takes for "SIMK43 2.0 4mbit".

### Hardware findings

- External RAM on CS2, on development units only. The startup code moves
  the CS2 window to 90000H for a moment (`ADDRSEL2 = 0904H`, 64 KB, an
  8-bit demultiplexed bus with `BUSCON2 = 052EH`), runs a data bus and
  march test over 91000H..93FFFH, and moves it back to 4 KB at 0FFF000H.
  The application later maps CS2 at 50000H for a while
  (`ADDRSEL2 = 0504H`). Development units have a 128 KB SRAM
  (HY628100B) there, which the `5wy19_dev` board models; production ECUs
  have none, so on `5wy19` the test sets bit 14 of the error word
  (4000H), the accesses are reported as unmodelled, and the firmware
  carries on. In normal running 90000H..9FFFFH is flash (the
  calibration), as the Ghidra project maps it.
- `ADDRSEL1 = 1008H` (1 MB at 100000H) is the flash again: the boot
  loader's RAM flash driver (in XRAM at 0C000H) writes its commands through
  CS1 at the flash address + 100000H and polls the status through CS0.
  The model is one chip on both chip selects (`same_as`).
- The flash's data lines are not wired in order. The driver writes AAH as
  2244H, 55H as 8811H, 80H as 0040H, 30H as 0005H, A0H as 0044H and F0H
  as 0055H, and polls DQ7 as bit 6 and DQ5 as bit 2. That fixes D0, D2, D4,
  D6 (DQ4..DQ7) and which pair of DQ lines D9/D13 (DQ1/DQ3) and D11/D15
  (DQ0/DQ2) drive; the rest of `data_lines` in `5wy19.json` is a guess,
  which nothing the firmware does depends on. A whole KWP programming
  session (erase, download, transfer, exit) runs on the model.
- `ADDRSEL4 = 0FFE0H` (4 KB at 0FFE000H) is programmed but no access to it
  has been seen yet.
- The clock is 24 MHz: the firmware's baud-rate code divides 24000000
  (the design doc said 25).

## The 5WY14

The SIMK41 (`ca660066_amydiwlk.bin`, 256 KB) runs on `--board 5wy14`, and
`gkflasher.py -p kline --id` finds "SIMK41 / V6 2mbit", the calibration
`ca660066` / `J1L0MH0B`, switches to 125000 baud and reads the
immobilizer status. What the firmware gives away:

- fCPU is 16 MHz. The K-line runs at `S0BG = 2FH` (16 MHz / (32 x 48) =
  10417 baud); the boot block's baud table at 28EH gives 9615, 19231,
  38462, 62500 and 125000 baud at 16 MHz and odd rates at any other clock;
  its 1 ms tick is 250 counts of T1 at fCPU / 64. The crystal and PLL factor
  behind it are not known (8 MHz x 2 and 4 MHz x 4 both fit).
- The flash is 256 KB and appears every 40000H. The boot block starts the
  application only if it finds its marks at 50000H and 4FFF0H; with a
  512 KB flash model those read as erased and it stays in its download loop.
- The fast init: like the 5WY19's boot block, the shared K-line handler
  (034DCH) listens at `S0BG = 9C3H`, 200 baud here, where the 25 ms low is a
  start bit and four zero bits: 0F0H switches to 10400 baud (0FDH to 9600).
  The UART has that byte 47.5 ms after the falling edge, 2.5 ms before the
  tester's StartCommunication; the model once completed it at the end of
  the frame, 50 ms, so the first byte was still framed at 200 baud.
- Startup: `ADDRSEL1 = 807H` (512 KB at 80000H), `ADDRSEL2 = 0C1H` (8 KB at
  0C000H), CS3 and CS4 parked at 0FFE000H and 0FFF000H.
- The flash driver writes its commands in the same scrambled order as the
  5WY19's (AAH as 2244H, 55H as 8811H), so the board uses its data lines.
- The application stores 240 bytes at 51000H..510EFH (erased flash, no
  unlock sequence), which the real chip ignores; the simulator lists them
  as writes to the flash.

## Status

The milestones of [debugger-design.md](debugger-design.md):

| # | Milestone | State |
|---|---|---|
| 1 | Debug information | Done. Every byte of the examples maps to a line (python test). |
| 2 | Disassembler | Done. The whole 512 KB stock dump reassembles byte for byte; one data word at 20010H decodes as a `JMPR` that wraps inside its segment, which A166 cannot spell, and stays `DB`. |
| 3 | CPU core, bus, snapshots | Done except the hardware oracle. The stock reset path passes all its self-tests on `5wy19_dev` (error word 0000H); on `5wy19` all but the external RAM test (4000H), as on a production ECU. |
| 4 | Bootloader boots | Done. ASC0, CAPCOM and the ADC are modelled; gkflasher identifies the simulated ECU through `openc166-sim serve`. |
| 5 | Debug core and DAP | Done: breakpoints, watchpoints, stepping, reverse execution, DAP, Ghidra symbols. Keil-syntax conditions are not done (conditions are Python). |
| 6 | Flash model and CAN | Flash done (Am29F400BB, AMD command set, through CS0 and CS1 with the board's data line order: a whole KWP programming session runs). CAN done: both controllers, bridged to SocketCAN; the boot block and the application answer on CAN. gkflasher over `vcan` not yet tried. |
| 7 | Application runs | Mostly done: the stock application runs its scheduler, services the watchdog and answers KWP2000; `gkflasher --id` identifies it; it broadcasts on CAN1 and answers OBD on CAN2. GPT1, GPT2, PWM and the ports are modelled. |
| 8 | Hardware snapshot | Not started. |
