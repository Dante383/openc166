# The assembler

`openc166` assembles Keil A166 source (or TASKING a166 source, with
`--dialect tasking`) for the C166 and C167 and writes a raw binary, Intel
HEX, Motorola S-records or ELF. It also does the linker's job: several
sources become one program, sections without an address are placed as
Keil's L166 places them, and library modules are pulled in when needed.
So a payload, a loader or a whole firmware goes from source to an image
without a linker or a HEX converter.

[compatibility.md](compatibility.md) is the reference for exact behaviour
and the few places where openc166 deliberately differs from Keil.

## Contents

- [Command line](#command-line)
- [Output formats](#output-formats)
- [Placing sections](#placing-sections)
- [Linking several files](#linking-several-files)
- [What the assembler understands](#what-the-assembler-understands)
- [Python API](#python-api)
- [C API](#c-api)
- [Testing against Keil](#testing-against-keil)

## Command line

```sh
openc166 payload.a66                       # writes payload.bin
openc166 payload.a66 -o out.bin -l out.lst # choose names, add a listing
openc166 payload.a66 -o payload.hex        # Intel HEX
openc166 payload.a66 -o payload.s19        # S-records (S1)
openc166 payload.a66 -o payload.elf        # ELF with DWARF line information
openc166 payload.a66 -g payload.json       # debug information for the debugger
openc166 main.a66 lib.a66 -o payload.bin   # link two source files
```

| Option | Meaning |
|---|---|
| `-o, --output FILE` | output file (default: the first source, with the format's extension) |
| `-f, --format FMT` | `bin`, `hex`, `srec` or `elf` (default: from the output extension) |
| `-l, --listing FILE` | write a listing in Keil's format |
| `-g, --debug-info FILE` | write [debug information](debug-info.md) (JSON) for the simulator and debugger |
| `--cpu c166\|c167` | instruction set (`$MOD167` in the source also selects C167) |
| `--dialect D` | `keil` (default) or `tasking`, for TASKING a166 sources ([tasking.md](tasking.md)) |
| `-c, --control TEXT` | controls read before the sources, e.g. `-c "CASE STDNAMES(reg167.def)"` (may be repeated) |
| `-I, --incdir DIR` | also search `DIR` for `$INCLUDE` files (may be repeated) |
| `--origin ADDR` | address of code outside sections, and the lowest address for sections without `AT` (default 0) |
| `--section NAME=ADDR` | put section `NAME`, which has no `AT`, at `ADDR` (may be repeated) |
| `--class NAME=FIRST-LAST[,...]` | put the sections of class `NAME` in these address ranges, like L166's `CLASSES` (may be repeated) |
| `--reserve FIRST-LAST[,...]` | keep these addresses free of placed sections, like L166's `RESERVE` (may be repeated) |
| `--dpp DPPn=PAGE[,...]` | the data pages the DPPs hold when the program runs, like the `SND` control of TASKING's locator (may be repeated) |
| `--lib PATH` | library module, or a directory of them: linked only when needed (may be repeated) |
| `--base ADDR` | bin: address of the first byte of the file |
| `--fill BYTE` | bin: value of gaps between pieces of code (default `0FFh`) |
| `--record-size N` | hex, srec: data bytes per record (default 16) |

Numbers may be written `0C000h`, `0xC000` or in decimal.

Messages use the format `file:line:column: error A74: ...`, with Keil's
error and warning codes, so they line up with the Keil manual. The exit
status is 0 on success, 1 on assembly errors (no output is written) and 2
for usage or file errors.

## Output formats

The format follows the extension of the `-o` file, or `--format`:

| Extension | Format |
|---|---|
| `.hex`, `.h86`, `.ihx` | Intel HEX |
| `.srec`, `.s19`, `.s28`, `.s37`, `.mot`, `.sx` | Motorola S-records |
| `.elf`, `.axf` | ELF with DWARF |
| anything else | raw binary |

- **Raw binary** starts at the lowest address used, or at `--base`. Code in
  `SECTION CODE AT 0E000H` gives a file whose first byte belongs at
  `0E000H`. Gaps between pieces of code are filled with `--fill`.
- **Intel HEX** holds only the bytes used, with extended linear address
  records (type 04) above 64 KB, as Keil OH166 writes with its `H167`
  option.
- **S-records** use S1, S2 or S3 records by extension (`.s19`, `.s28`,
  `.s37`), otherwise the smallest kind that holds every address.
- **ELF** carries the code, the symbols and a DWARF line table, for
  Ghidra, `readelf`, `objdump` and other tools. The machine is `EM_XC16X`.
  A C compiler's [line markers](compatibility.md#line-markers)
  (`# 42 "main.c"`) put C lines into it.

The listing (`-l`) is Keil's format: address, code bytes, line and source,
then the symbol table and a table of where each section went.

## Placing sections

Sections with an address (`SECTION CODE AT 0E000H`) go there. Sections
without one go, in order of first appearance, to the first free and
suitably aligned place from `--origin` on, as L166 places them by default.
Three options give a memory map, like L166's controls:

```sh
openc166 app.a66 -o app.hex \
    --class FCODE=10000h-1FFFFh \
    --class NDATA=0C000h-0DFFFh \
    --reserve 0F600h-0F6FFh \
    --section VECTORS=0
```

This puts the code of class `FCODE` in flash, the variables of class
`NDATA` in RAM, keeps `0F600H..0F6FFH` free and puts section `VECTORS` at
address 0.

`DGROUP` and `CGROUP` keep sections in one data page or code segment, as
in L166. `BIT` sections and `DBIT` hold bit variables, placed bit by bit.
Register banks (`REGBANK`/`REGDEF`) go in `0FC00H..0FDFFH` as L166 places
them. [examples/sections.a66](../examples/sections.a66) shows the options
together.

## Linking several files

Several source files on the command line are linked into one program, the
way L166 joins the object files of A166. Each file is assembled separately
(a "module"), so a name that is not `PUBLIC` stays private to its file.

- An `EXTERN` name in one file takes the value of the `PUBLIC` or `GLOBAL`
  name in another. A name that no file exports is an error.
- Sections with the same name and class are joined: the parts of a
  `PUBLIC` or `GLOBAL` section follow one another, the parts of a `COMMON`
  section lie on top of each other.
- `--lib FILE` adds a library module, which is linked only if it defines a
  name that the program needs and no other module defines; it may then
  pull in other library modules. `--lib DIR` adds each `.a66` file of a
  directory, so a runtime library can be a directory with one routine per
  file (the C runtime in [runtime/](../runtime/README.md) is built that
  way).
- Linker symbols such as `?SECTION_START?name` and `?SECTION_SIZE?name`
  tell startup code where a section ended up and how big it is.
- Without `-o`, the output is named after the first file. With `-l`, the
  listing has one part per file and a symbol table that names the file
  each symbol comes from.
- Code outside sections starts at `--origin` in every file, so normally
  each file puts its code in sections. `$INCLUDE` looks in each file's own
  directory first.

[compatibility.md](compatibility.md#linking-several-files) has the exact
rules.

## What the assembler understands

- **The whole C166 and C167 instruction set**, with all addressing modes.
  Generic `JMP` and `CALL` pick the shortest instruction that reaches the
  target and shorten forward jumps over several passes, as Keil does.
  Label types (`NEAR`, `FAR`, `WORD`, ...) and the `SHORT` and type
  operators (`FAR x`, `WORD PTR x`) work as in Keil.
- **Keil's expressions**: `HIGH`/`LOW`, `SOF`/`SEG`/`PAG`/`POF`, `BOF`,
  `DATA3`..`DATA16`, character constants, bit addresses such as `PSW.3`
  or `0FD00H.5`, and Keil's rules for label arithmetic.
- **Directives**: `SECTION`/`ENDS`, `PROC`/`ENDP`, `ORG`, `EVEN`,
  `EQU`/`SET`/`BIT`, `DB`/`DW`/`DD`, `DS`/`DSB`/`DSW`/`DSD`,
  `DPPTR`/`DSPTR`/`DBPTR`, `DEFR`/`DEFA`/`DEFB`, `REGBANK`/`REGDEF`,
  `NAME`, `SSKDEF`, `PECDEF`, `TYPEDEC`, `EXTERN`/`PUBLIC`/`GLOBAL`,
  `DGROUP`/`CGROUP`.
- **Segmented mode** (`$SEGMENTED`): `ASSUME`, `DPPn:` prefixes and Keil's
  rules for which DPP an address goes through; extended-SFR checks inside
  `EXTR` sequences.
- **Includes and conditionals**: `$INCLUDE` and `$INCDIR` with Keil's
  search order; `$SET`/`$RESET`, `$IF`/`$ELSEIF`/`$ELSE`/`$ENDIF` and the
  `IF`/`ELSEIF`/`ELSE`/`ENDIF` statements, with Keil's quirks.
- **A built-in `REG167.INC`**, written from Infineon's manuals, so
  `$INCLUDE(REG167.INC)` works without Keil installed.
- **Macros**: `LIT` text replacement; the standard macros (`MACRO`/`ENDM`
  with `LOCAL` labels, `REPT`, `IRP`, `IRPC`, `EXITM`, `&`, `%`); and
  Keil's MPL macro language (`%DEFINE`, `%EVAL`, `%IF`, `%WHILE`, ...),
  checked against Keil's own `START167.A66`. See [mpl.md](mpl.md).
- **Controls**: `$MOD167`, `$CASE`, `$SEGMENTED`, `$TABS`, `$GEN`/`$NOGEN`,
  `$LIST`/`$NOLIST`; other listing-only controls are accepted and ignored.
- **TASKING sources** (`--dialect tasking`): the common part of the m166
  preprocessor (`@SET`, `@EVAL`, `@IF`/`@ELSE`/`@ENDI`, `@DEFINED`),
  TASKING's controls and `STDNAMES` register files. See
  [tasking.md](tasking.md).
- **Line markers** (`# 42 "main.c"`) from a compiler, carried into the
  debug information and the ELF's line table.

Not done yet: OMF-166 object files and libraries (library modules are
sources), and TASKING's m166 macros with parameters (`@DEFINE`), loops and
string functions.

## Python API

```python
import openc166

result = openc166.assemble("""
$MOD167
PROG    SECTION CODE AT 0E000H
        MOV     R4, #0BEEFH
        RET
PROG    ENDS
        END
""")
image = result.image()     # raises openc166.AssemblyError if there are errors
image.base                 # 0xE000, the address of image.data[0]
image.data                 # b'\xe6\xf4\xef\xbe\xcb\x00'
```

- `openc166.assemble(source, *, file_name=None, cpu=None, origin=0,
  include_dirs=(), sections=None, classes=None, reserve=(),
  libraries=(), dialect="keil", controls=())` assembles a `str` or
  `bytes`. `sections` gives addresses for sections without `AT`
  (`{"VARS": 0xF600}`), `classes` address ranges for a class
  (`{"NDATA": [(0xC000, 0xDFFF)]}`), `reserve` ranges that no placed
  section may use. `libraries` gives library modules (paths of files or
  directories, `(name, text)` pairs or a dict), linked only when needed.
  `controls` is a list of controls read before the source, as with `-c`.
- `openc166.assemble_file(path, ...)` reads a file; `$INCLUDE` then also
  searches the file's directory.
- `openc166.assemble_many({"main.a66": text1, "lib.a66": text2}, ...)` and
  `openc166.assemble_files([path1, path2], ...)` link several sources.
- The result has:
  - `ok`, `diagnostics` (each with `severity`, `code`, `message`, `file`,
    `line`, `column`; `str()` gives the usual one-line message), `errors`,
    `warnings`;
  - `chunks` (address and bytes of each piece of code);
  - `symbols` (name to `Symbol`; with several modules the exported one,
    and `all_symbols` holds them all), `symbol(name)` (ignoring case).
    A `Symbol` says which file defines it (`module`) and whether it is
    exported (`exported`);
  - `sections` (name to `Section`: `type`, `align`, `address`, `size`,
    `class_name`, `group`, and `placement`: `"at"`, `"given"` or
    `"located"`);
  - `modules`, `library_modules` (how many of `modules` came from
    libraries), `listing`, `cpu`;
  - `image(base=None, fill=0xFF)`: all code as one block, like the
    command line's binary;
  - `intel_hex(record_size=16)` and `srec(record_size=16,
    address_size=None)`: HEX and S-record text (`address_size` 2, 3 or 4
    picks S1, S2 or S3);
  - `debug_info()`: the [debug information](debug-info.md), which the
    simulator loads with `Simulator.from_result(result)`.

The package loads the library through `ctypes`, so one wheel works with
every Python 3 version from 3.9 on. Set `OPENC166_LIBRARY` to use a
library you built yourself.

## C API

[include/openc166/openc166.h](../include/openc166/openc166.h) declares a
plain C interface, exported by the shared library (`libopenc166.so`,
`libopenc166.dylib` or `openc166.dll`). `oc166_assemble` assembles one
source, `oc166_assemble_many` links several; the same header holds the
[disassembler](disassembler.md#c-api) and the simulator. The header
documents every function; the Python package is a complete binding to
learn from.

## Testing against Keil

`ctest --test-dir build` runs the unit tests, the C API test and the Python
tests, and assembles the examples, checking every byte.

`tests/diff/` compares openc166 with Keil A166 line by line: address, code
bytes, warnings and errors, and the final value of every symbol. Keil is
**not** included; with your own copy:

```sh
KEIL_A166=/path/to/A166.EXE python3 tests/diff/keil_diff.py tests/diff/cases/*.a66
```

- `--image` also links Keil's output with L166 and OH166 and compares the
  whole memory image; `--codes` lists lines where both report an error but
  with different codes.
- Given a directory, it treats each `.a66` file in it as a module, links
  Keil's objects with L166 and compares the linked image and the linker's
  errors:
  `python3 tests/diff/keil_diff.py tests/diff/cases/link/*/`
- Lines marked `; DIVERGES:` are deliberate differences and are skipped.
- `tests/diff/gen_sweep.py build/generated/openc166/isa.json c167 > sweep.a66`
  generates lines that cover the whole instruction set.
- On Linux and macOS Keil runs under Wine.

The test inputs were written for this project. Keil's output is used only
for the local comparison and is never stored in the repository.

`tests/acceptance/minimon.py` rebuilds Infineon's MiniMon from its TASKING
sources and compares the result with its HEX files. MiniMon is not
included: set `MINIMON_DIR` to its directory (the one that holds `MCPROG`
and `Driver`) and `ctest` runs it too.
