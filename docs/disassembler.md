# The disassembler

The disassembler turns C166 and C167 machine code back into assembly. It
has two outputs:

- a **listing**: address, bytes and instruction, with SFR, bit and symbol
  names, for reading code;
- **source**: the whole image as an A166 module that openc166 assembles
  back to exactly the same bytes, for patching firmware at the source
  level.

It shares its instruction table (`src/isa/c166.tbl`) with the assembler
and the simulator, so the three agree on every encoding. The stock 512 KB
Siemens 5WY19 dump reassembles byte for byte.

## Listings

```sh
openc166-sim disasm image.bin --base 0x80000 --start 0x88046 --count 40
```

| Option | Meaning |
|---|---|
| `--base ADDR` | address of the first byte of the file (default 0) |
| `--start ADDR` | first address to show (default: the base) |
| `--count N` | instructions to show (default 64) |
| `--symbols FILE` | names from Ghidra: a JSON export from [`tools/ghidra/ExportOpenc166Symbols.py`](../tools/ghidra/ExportOpenc166Symbols.py) or a CSV export of the Symbol Table window |

```
$ openc166-sim disasm hello.bin --count 8
000000  A55AA5A5     DISWDT
000004  E65A5000     MOV     S0BG, #50H
000008  AFE2         BSET    P3.10
00000A  AFE3         BSET    DP3.10
00000C  E6D81180     MOV     S0CON, #8011H
000010  7FB6         BSET    S0TIR
000012  E005         MOV     R5, #0
000014  F6F500F6     MOV     0F600H, R5
```

- SFRs, ESFRs and their bits get their `REG167.INC` names (`S0BG`,
  `P3.10`, `S0TIR`). Inside an `EXTR` sequence, short addresses are
  extended SFRs and are named as such.
- Relative and absolute branches show their target address.
- With `--symbols`, a label line is printed before each address that has a
  name.
- Two bytes that are not an instruction come out as `DW`. The listing does
  not know which bytes are data; it decodes whatever it is pointed at.

## Source that reassembles

```sh
openc166-sim disasm image.bin --base 0x80000 --source > image.a66
openc166 image.a66 -o rebuilt.bin --base 0x80000
cmp image.bin rebuilt.bin
```

`--source` writes the whole image as one module:

```
$MOD167
$SEGMENTED
$NOMACRO
S_0FE24 DEFR 0FE24H
SEG0 SECTION CODE AT 0E000H
        MOV     R2, #DATA16 0E014H
        MOV     R3, #DATA16 0F600H
        ...
SEG0 ENDS
        END
```

- One `CODE` section per 64 KB segment, in `$SEGMENTED` mode, with
  `$NOMACRO` so that nothing in the text is taken for a macro call.
- Immediates are written with explicit sizes (`#DATA16`) so the assembler
  picks the same encoding, and registers that have no name get a `DEFR`
  (`S_0FE24`) so they can be written at all.
- An instruction that no A166 spelling encodes to the same bytes stays as
  `DB`, and the count of those goes to standard error. In the 5WY19 dump
  there is one: a data word at `20010H` that decodes as a `JMPR` wrapping
  around its segment.

The source is the starting point for a patch: change it, reassemble, and
`cmp` or a HEX diff shows exactly what you changed.

## Python API

```python
from openc166 import sim

data = open("hello.bin", "rb").read()
for ins in sim.disassemble(data, 0x0000, count=4):
    print(hex(ins.address), ins.size, ins.text, ins.target)

text, fallbacks = sim.disassemble_module(data, base=0)
```

- `sim.disassemble(data, address=0, *, count=None, names=True,
  cpu="c167")` returns a list of `Instruction`: `address`, `size`, `text`,
  `target` (the branch target, if it is fixed) and `data` (the bytes).
  `names=False` writes numbers instead of SFR and bit names; `cpu="c166"`
  leaves out the C167's EXT and ATOMIC instructions.
- `sim.disassemble_module(data, base=0, *, cpu="c167")` returns the
  reassembling source and the number of instructions kept as `DB`.
- `Simulator.disassemble(address=None, count=1)` disassembles memory as the
  simulated CPU sees it now (see [debugger.md](debugger.md)).

## C API

[include/openc166/openc166.h](../include/openc166/openc166.h):

- `oc166_disassemble(bytes, size, address, flags, text, text_size,
  &target)` decodes one instruction and returns its length (2 or 4), or 0
  for bytes that are not an instruction. The flags are `OC166_DIS_C166`,
  `OC166_DIS_NO_NAMES`, `OC166_DIS_REASSEMBLE` (text that assembles back to
  the same bytes) and `OC166_DIS_ESFR` (inside an `EXTR` sequence).
- `oc166_disassemble_module(bytes, size, base, flags, &fallbacks)` returns
  the whole image as source; release it with `oc166_free()`.
- `oc166_sfr_address`, `oc166_bit_address` and `oc166_sfr_name` translate
  between `REG167.INC` names and addresses.
