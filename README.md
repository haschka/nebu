# nebu

A minimal, fast spreadsheet for X11. It is a C port of Devine Lu Linvega's
[Nebu](https://git.sr.ht/~rabbits/nebu) (Uxntal), drawn with cairo and pango.
It reads and writes plain CSV (or TSV when the file name ends in `.tsv`).

## Build

Needs a C compiler, `pkg-config`, and the Xlib, cairo and pango development
headers. `configure` checks for all of them.

```sh
./autogen.sh    # only in a git checkout; release tarballs ship configure
./configure     # --prefix=/usr/local by default
make            # builds ./nebu
make check      # headless regression tests
make install
```

On Gentoo, an ebuild is in [haschka/gentoo-overlay](https://github.com/haschka/gentoo-overlay)
(`app-office/nebu`).

## Usage

```sh
nebu [-f font] [-p] [file.csv | file.tsv | directory]
```

- `-f "DejaVu Sans Mono 8"` sets the pango font. The DPI comes from `Xft.dpi`.
- `-p` evaluates the sheet and prints the values to stdout, without X. This is
  handy in scripts: `nebu -p budget.csv | tail -1`.

If the file does not exist, it is created when you save.

## Cells

The grid has columns `A`–`Z` and rows `0`–`9999`. Rows are numbered from 0, as
in the original. A cell holds text, a number, or a **range formula**:

```
A1:B4op
```

| op        | result                                                     |
|-----------|------------------------------------------------------------|
| none, `+` | sum                                                        |
| `-`       | first minus the rest                                       |
| `*`       | product                                                    |
| `/`       | first divided by the rest (`#DIV/0` on zero)               |
| `=`       | 1 if all values are equal, else 0                          |
| `!`       | 1 if each value differs from the next one, else 0          |
| `>`       | 1 if the values are strictly descending, else 0            |
| `<`       | 1 if the values are strictly ascending, else 0             |
| `#`       | number of non-empty cells                                  |
| `"`       | concatenation of the cell texts                            |

Numbers can also be written with Arabic-Indic (`١٢٫٥`) or Persian/Urdu
(`۱۲`) digits. They are displayed in the digits you typed, while formula
results use `0–9`. Arabic and other right-to-left text is shaped and ordered
correctly by pango.

Ranges are read row by row. Arithmetic skips empty and text cells. Comparisons
work on numbers and on text. Formulas may reference other formulas anywhere on
the sheet. Errors (`#CYCLE`, `#DIV/0`, `#NUM`) pass on to every cell that uses
them. Lowercase references (`b1:c4`) and reversed ranges (`C4:B1`) work too.

```csv
,Col1,Col2,Res
Row1,1,2,B1:C1
Row2,3,4,B2:C2
Res,B1:B2,C1:C2,B1:C2
```

## Controls

| key                     | action                                                   |
|-------------------------|----------------------------------------------------------|
| typing                  | append to the cursor cell                                |
| `Backspace`             | delete the last character (or clear a multi-cell selection) |
| `Delete`                | clear the selection                                      |
| arrows, `PgUp`/`PgDn`, `Home`/`End` | move (hold `Shift` to extend the selection)  |
| `Enter` / `Tab` / `Shift+Tab` | move down / right / left                           |
| `Shift+Enter`           | write a reference to the rest of the selection into the cursor cell (select `B1:B5`, press it, and `B5` becomes `B1:B4`) |
| `Esc`                   | collapse the selection to the cursor                     |
| `Ctrl+C` / `Ctrl+X` / `Ctrl+V` | copy / cut / paste, as tab-separated text through the X clipboard |
| `Ctrl+Shift+C`          | copy the evaluated values instead of the formulas        |
| `Ctrl+A`                | select all                                               |
| `Ctrl+G`                | go to a cell (`B500`), range (`C10:D20`), row (`4000`) or column (`F`) |
| `Ctrl+arrows`           | jump to the edge of the data block (`Shift` extends)     |
| `Ctrl+Home` / `Ctrl+End` | jump to `A0` / the last used cell                       |
| `Ctrl+S`                | save (written atomically)                                |
| `Ctrl+Shift+S`          | save as: type a path (Tab completes)                     |
| `Ctrl+O`                | open: type a file or directory path (Tab completes)      |
| `Ctrl+R`                | reload from disk                                         |
| `Ctrl+N`                | new empty sheet                                          |
| `Ctrl+Enter`            | open the file or directory named in the cursor cell      |
| `Ctrl+Shift+Enter`      | insert that file into the sheet at the cursor            |
| `Ctrl+/`                | list the parent directory (browse, then `Ctrl+Enter`)    |
| `Ctrl+Q`                | quit                                                     |
| mouse 1                 | select, drag to extend, click a header to select a row or column |
| mouse 1 on header edge  | resize a column                                          |
| mouse 3                 | write a reference to the selection into the clicked cell |
| wheel, `Shift`+wheel    | scroll                                                   |

Go to, open and save as use a prompt in the bottom bar. `Enter` accepts,
`Esc` cancels, `Ctrl+U` clears the line, and `~` means your home directory.

If there are unsaved changes, actions that would discard them (quit, new,
reload, open) only run when you press them a second time. Save as asks the same
before it overwrites an existing file.

## Differences from the original

Bugs fixed:

- **Circular references crashed it.** The original only checked that a formula
  sits below or right of its range's bottom-right corner, so `F0 = A1:B3` plus
  `B3 = F0:F0` recursed forever. Cycles are now detected and shown as `#CYCLE`.
- **Rows 64–127 were never saved.** The save routine only looked at the first
  64 of the 128 rows to find the sheet size.
- **Wide files corrupted other cells.** A CSV line with more than 8 fields wrote
  into the next row's memory. Fields outside the grid are now dropped, and you
  are told how many.
- **No CSV quoting.** A comma, quote or newline inside a cell broke the file on
  save. Fields are now quoted when needed, and quoted fields load correctly.
  CRLF line endings and a UTF-8 BOM are handled.
- **`Enter` started extending the selection** after you first typed anything,
  because the "inserted" flag was never cleared.
- **The README shows lowercase references (`b01:c01`), but the parser only
  accepted uppercase.** Both work now.
- **Shift+Enter on a single-row selection wrote a formula that referenced
  itself.** It now shrinks the range by a column instead.
- **Cells were capped at 31 bytes.** Input past that was silently dropped.
- **Empty cells counted as `0` in arithmetic, but text cells were skipped.** So
  `A1:B1*` gave 0 when `B1` was empty. Both are skipped now.
- **Division by zero produced a silent empty result.** It is now `#DIV/0`.
- **Unsaved changes were lost** on quit or open without a warning.

Other changes:

- Numbers are IEEE doubles instead of 16.16-ish fixed point with 3 decimals.
  `0.1+0.2` gives `0.3`, and large values do not overflow.
- `=` `!` `>` `<` compare consecutive values as a chain. The original folded
  them, comparing the 0/1 result of one pair with the next value.
- `#` counts non-empty cells. The original counted non-zero ones.
- The grid is 26×10000 instead of 8×128, and columns can be resized.
- The clipboard is the X CLIPBOARD (tab-separated, so it interoperates with
  other spreadsheets) instead of a `.snarf` file.
