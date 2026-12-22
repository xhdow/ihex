# ihex

English | [简体中文](README.zh-CN.md)

**An interactive, terminal-based hexdump tool — jump, search, value parsing, in-place editing and export.**

`ihex` prints a file the way `hexdump` does (hex on the left, ASCII on the right), but instead of dumping
everything at once it keeps a screen-sized *batch* in view and reads the rest on demand, so multi-gigabyte
files open instantly. On top of that it adds vi-style navigation and a command line: jump to an arbitrary
offset, search for bytes or strings, interpret the bytes under the cursor as integers, mark regions, edit
bytes in place and write them back, or export them to a file.

![screenshot.png](./screenshot.png)

## Features

- **Lazy batch loading** — never reads the whole file; a 64 KiB block cache feeds the visible screen only.
- **Classic hex + ASCII view** with reverse-video cursor, **yellow background with black text for marked
  regions** and **red background with black text for unsaved changes** (both high contrast).
- **In-place editing** — `:set` overwrites bytes at the cursor; the argument's **prefix** picks the meaning
  (byte values, `&v` register fill, `-s` string, `-f` file); the changes stay in memory, highlighted until
  `:save` writes them back.
- **Dedicated help page** — `:help` / `:?` opens a full-screen, scrollable help page (`Esc` / `Enter` / `q` closes it).
- **Vi-style command line** at the bottom-left (`:` to enter, `Esc` to cancel).
- **Flexible jumps** — absolute, relative, end-of-file, marks, register, or the integer stored at the cursor.
- **Search** — ASCII strings (case-insensitive) or raw hex bytes; stops at end of file / start of file with a notice, and `n` / `Alt+n` repeat.
- **Value parsing** — status bar shows the byte, `int16`/`int32` (signed or unsigned) under the cursor,
  with switchable big/little endian.
- **Register `v`** — store a value once, reference it later as `&v` in several commands; the status bar keeps
  showing `v` and its distance from the cursor.
- **Marks** — highlight any byte range, jump between them, clear them.
- **Non-interactive dump** — `-n <length>` prints a byte range as plain hexdump output and exits,
  ready for pipes and scripts.
- **Export** — `:export` writes a byte range from the cursor into a standalone file.
- **UTF-8 decoding** of arbitrary byte ranges, with code points and invalid-byte reporting.

## Build

Requirements: C11 compiler, CMake ≥ 3.16.

On Alpine, you need to install `musl-dev` additionly.

```sh
git clone https://github.com/xhdow/ihex.git
cd ihex
cmake -S . -B build
cmake --build build
```

The binary is `build/ihex` (`build/ihex.exe` on Windows).

## Usage

```text
usage: ihex [-o <offset>] [-n <length>] [-s <lines>] <file>
```

| Option | Description |
| --- | --- |
| `-o, --offset <off>` | Start offset, decimal or `0x` hex (default `0`); in interactive mode the cursor starts here |
| `-n, --length <len>` | **Non-interactive**: dump `<len>` bytes from `<offset>` to stdout, then exit |
| `-s, --step <n>` | Lines moved per `↑`/`↓` press (default `1`) |
| `-h, --help` | Print the built-in help |

### Non-interactive mode

With `-n` the program skips all terminal handling and behaves like a plain `hexdump`:
plain text on stdout, no ANSI escapes, safe to pipe or redirect. Both the offset and the
length accept decimal or `0x`-prefixed hex, and a range that runs past the end of the file
is clamped (a warning is printed to stderr).

```sh
ihex -o 0x1000 -n 64 firmware.bin        # 64 bytes starting at 0x1000
ihex -n 128 data.bin > head.hex          # first 128 bytes
ihex -o 4096 -n 0x100 data.bin | less    # length in hex works too
```

```text
00001000  4D 5A 90 00 03 00 00 00  04 00 00 00 FF FF 00 00  |MZ..............|
00001010  B8 00 00 00 00 00 00 00  40 00 00 00 00 00 00 00  |........@.......|
00001020  00 00 00 00 00 00 00 00  00 00 00 00 00 00 00 00  |................|
```

## Key bindings

| Key | Action |
| --- | --- |
| `↑` / `↓` | Move the cursor by `step` lines |
| `←` / `→` | Move the cursor by 1 byte |
| `PageUp` / `PageDown` | Scroll one screen |
| `Home` / `End` | Start / end of the current line |
| `s` | Toggle signed / unsigned for `int16`/`int32` in the status bar |
| `e` | Toggle big / little endian |
| `v` | Store the cursor offset into register `v` |
| `n` / `Alt+n` | Search next / previous match (`N` also works for previous) |
| `:` | Enter command mode |
| `/` | Enter command mode pre-filled with a search |
| `q` | Quit; warns first when there are unsaved changes (`q!` discards them) |
| `Ctrl-C` | Quit immediately |

## Commands

Enter command mode with `:`, type a command, press `Enter` to run it, `Esc` to cancel.

| Command | Description |
| --- | --- |
| `goto <offset>` | Jump to an offset (see [goto syntax](#goto-syntax)) |
| `/<pattern>` | Search forward; alias: `search <pattern>`, `find <pattern>` |
| `set <arg>` | Overwrite data at the cursor; the argument's prefix picks the meaning (see [set syntax](#set-syntax)); stays highlighted until saved |
| `save [file]` | Write the changes back to disk; by default into the current file, otherwise save the whole file elsewhere |
| `export <length>` | Export `length` bytes from the cursor to `offset_<length>.ihex` |
| `mark <length>` | Highlight the `length` bytes starting at the cursor |
| `unmark` | Remove the mark containing the cursor |
| `v [value]` | Set register `v`: no argument = cursor, `&i4` = integer at cursor, otherwise a literal |
| `utf8 <length>` | Decode `length` bytes after the cursor as UTF-8; invalid and control bytes are shown as `\xNN` |
| `help`, `?` | Open the full-screen help page (`↑` `↓` `PgUp` `PgDn` `Home` `End` scroll, `Esc` / `Enter` / `q` closes) |
| `q`, `quit` | Quit; warns first when there are unsaved changes, `q!` discards them |

### set syntax

`set` overwrites data starting at the **cursor**; it never grows the file. The changes are kept in memory and
rendered with a **red background and black text** until `:save` writes them back (the header then shows
`modified=N`).

The argument's **prefix** picks the meaning; without a prefix it is parsed as byte values:

| Input | Meaning |
| --- | --- |
| `:set x656667` | Continuous hex bytes `65 66 67` (an odd digit count gets a leading `0`: `x656` → `06 56`) |
| `:set x65 x66 x67 100 x85 77` | Hex and decimal mixed; each value must be in `0..255` |
| `:set &v` | Fill the mark under the cursor with the **low byte** of `v` (the cursor must be inside a mark) |
| `:set -s abcdef` | Write the bytes of the string itself (ASCII / UTF-8 as typed) |
| `:set -f <file>` | Overwrite with the content of `<file>`; if it does not fit in the remaining space the command fails and nothing is modified |

**Names and strings that contain spaces must be quoted** (`"` or `'`):

```text
:set -s "hello world"
:set -f 'my patch.bin'
```

Extra text after a prefixed argument is rejected instead of being silently dropped, and an unknown
`-xxx` prefix reports the usage instead of being mistaken for a file path.

### save

| Input | Meaning |
| --- | --- |
| `:save` | Write the changes back into the current file and clear the highlight |
| `:save <file>` | Save the whole file (with the changes) under another name; **the original file stays modified**, so the highlight is kept |

A `set` that would run past the end of the file is rejected instead of being truncated.
The old `save <length>` is now `export <length>`.

### goto syntax

| Input | Meaning |
| --- | --- |
| `10`, `0x10` | Absolute offset (decimal / hex) |
| `+10`, `-10` | Relative to the cursor (`+0x10` works too) |
| `$`, `&&` | End of file (last byte) |
| `&v` | The value stored in register `v` |
| `&+m`, `&-m` | Start of the next / previous mark |
| `&i1` `&i2` `&i4` | **Signed** integer (1 / 2 / 4 bytes) read at the cursor |
| `&u1` `&u2` `&u4` | **Unsigned** integer read at the cursor |

Out-of-range results are clamped to the file, negative results clamp to `0`.
`&i*` / `&u*` are read using the current byte order (`e` toggles it).
The numeric arguments of `export`, `mark` and `utf8` also accept `&v`, e.g. `export &v`.

### Search

| Input | Meaning |
| --- | --- |
| `:/0xFF8899` | Search for the byte sequence `FF 88 99`; an odd number of digits gets a leading `0` (`0xF` → `0x0F`) |
| `:/abc` | Search for an ASCII string, **case-insensitive** |
| `n` / `Alt+n` | Repeat the last search forward / backward |

Searches do not wrap: a forward search stops at the end of file and a backward search at the start of file,
reporting that it stopped. The last pattern is remembered and reused by `n`.

## Status bar

```text
[COMMAND] 0x00002000   72 'H'  i16=21072 i32=1213486920  v=4096 d=+4096  [LE][s]
```

| Field | Meaning |
| --- | --- |
| `[NORMAL]` / `[COMMAND]` | Current mode — kept first so it survives line truncation |
| `0x00002000` | Cursor offset (hex) |
| `72 'H'` | Byte under the cursor, **decimal**, plus its printable character |
| `i16` / `u16` | 2-byte integer at the cursor, signed / unsigned |
| `i32` / `u32` | 4-byte integer at the cursor, signed / unsigned |
| `v` | Value of register `v` |
| `d` | `cursor − v`, i.e. how far the cursor has moved past `v` |
| `[LE]` / `[BE]` | Current byte order (`e` to toggle) |
| `[s]` / `[u]` | Signed / unsigned display (`s` to toggle) |

Fields that do not fit because the file ends under the cursor are shown as `--`.

## Examples

```text
:goto 0x1f00          jump to an absolute offset
:goto +32             move 32 bytes forward
:goto &&              jump to the end of the file
:goto &+m             jump to the next mark
:goto &u4             treat the 4 bytes at the cursor as an offset
:v 4096               put 4096 into the register
:goto &v              jump to where the register points
:utf8 24              decode the next 24 bytes as UTF-8
:/0xFF8899            search for a byte sequence
:/IHEX                search for a string, ignoring case
:mark 64              highlight the next 64 bytes
:unmark               clear the highlight under the cursor
:v 16                 remember 16 bytes
:export &v            export them to offset_16.ihex
:set x414243          write 41 42 43 at the cursor (red/black highlight)
:set x65 100 x85 77   hex and decimal mixed
:set &v               fill the mark under the cursor with v's low byte
:set -s "hello world" write a string (quote values with spaces)
:set -f patch.bin     overwrite from the cursor with patch.bin's content
:save                 write the changes back into the current file
:save backup.bin      save the whole file elsewhere, keep the original dirty
:help                 open the full-screen help page
```

## How it works

- **Screen buffer** — the terminal is queried for its size and exactly one screen (header, data rows,
  command line, status bar) is rendered per frame with ANSI escapes; rows are clipped to the visible width
  (wide CJK characters count as two columns) so the display never wraps.
- **On-demand batches** — visible bytes are served from a 64 KiB block cache; seeking outside the block
  re-reads only that block, so memory stays constant regardless of file size.
- **Change buffer** — `:set` writes into a list of in-memory ranges (merged when they touch) instead of
  rewriting the file; rendering, searching and reading all overlay it, and `:save` flushes those ranges
  back to disk and drops the highlight.
- **Input** — raw terminal input on both Windows (`ReadConsoleInput`, VT output) and POSIX (`termios`),
  with arrow keys, `Alt` combinations and the vi-style command line.

## Platform support

| Platform | Notes |
| --- | --- |
| Windows | Windows 10 or later; console VT processing and UTF-8 code page are enabled at startup |
| Linux / macOS | `termios` raw mode with ANSI escapes |

## Project layout

```text
src/
  main.c       entry point, command parsing, key handling, non-interactive dump
  hexview.c    block cache, rendering, marks, search, integer reads
  term.c       terminal setup, key decoding, frame output
  sb.c         string builder used to assemble frames
```
