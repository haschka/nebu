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

## Interface

nebu shares one interface with [pinsel](https://github.com/haschka/pinsel),
[veda](https://github.com/haschka/veda), [xfiles](https://github.com/haschka/xfiles) and
[netglobe](https://github.com/haschka/global-network): black, white text and `#66ccff`, the
colours of `~/.Xresources`, fvwm and emacs; DejaVu Sans Mono 8 at `Xft.dpi`, with every
length derived from its line height; a top bar with the program's name (in the accent while
the window has the keyboard, white when it does not, like fvwm's borders); a bottom bar
that is the echo area and the minibuffer; emacs keys; and `M-x`, which runs any command by
its name. `F1` lists the keys, `C-h k` says what a key does and `C-h f` what a command does.

## Keys

The keys are emacs's. Meta is Alt or Super. Typing goes into the cursor cell. Once you are
editing a cell, the text keys (`C-f`, `C-b`, `C-a`, `C-e`, `M-f`, `M-b`, `C-d`, `M-d`, `DEL`,
`M-DEL`, `C-k`, `C-t`, `C-y`, and `C-SPC` with `C-w`/`M-w` on the region) work on its text.
Otherwise the same keys work on the grid. A movement key ends the editing.

| key | command | |
|---|---|---|
| `C-f` `C-b` / arrows | forward-char, backward-char / forward-cell, backward-cell | the caret in text, else one cell; arrows always move cells |
| `C-n` `C-p`, `<down>` `<up>` | next-line, previous-line | one cell down / up |
| `C-a` / `C-e` | move-beginning-of-line / move-end-of-line | the start/end of the text, else column `A` / the last filled cell of the row |
| `<home>` / `<end>` | beginning-of-row / end-of-row | column `A` / `Z` |
| `M-f` `M-b`, `M-}` `M-{`, `C-`arrows | forward-word, backward-word, … jump-… | a word in text, else jump to the edge of the data block |
| `M-<` `M->`, `C-<home>` `C-<end>` | beginning-of-buffer, end-of-buffer | `A0` / the last used cell |
| `C-v` `M-v`, `<next>` `<prior>` | scroll-up-command, scroll-down-command | a screen down / up |
| `C-l` | recenter | |
| `M-g g` | goto-cell | a cell (`B500`), range (`C10:D20`), row (`4000`) or column (`F`) |
| `C-s` / `C-r` | isearch-forward / isearch-backward | search what the cells hold and show, as you type |
| `S-`motion | | extends the selection (emacs's shift selection) |
| `C-SPC` | set-mark-command | motion then extends the selection |
| `C-x h` | mark-whole-buffer | select all |
| `C-w` / `M-w` / `C-y` | kill-region / kill-ring-save / yank | cut / copy / paste, as tab-separated text through the X clipboard |
| `C-c w` | copy-values | copy the evaluated values instead of the formulas |
| `C-k` | kill-line | in text, to its end; in the grid, cut the row from the cursor to `Z` |
| `C-d`, `<delete>` / `DEL` | delete-char / delete-backward-char | in the grid: clear the selection / delete the cell's last character |
| `RET` / `TAB` / `<backtab>` | newline / next-cell / previous-cell | move down / right / left |
| `S-RET`, `C-c r` | inject-reference | write a reference to the rest of the selection into the cursor cell (select `B1:B5`, press it, and `B5` becomes `B1:B4`) |
| `C-/`, `C-_`, `C-x u` / `C-?`, `C-M-_` | undo / redo | |
| `C-g`, `ESC` | keyboard-quit | leave a prefix, the minibuffer, the cell, the mark or the selection |
| `C-x C-f` | find-file | open a file or directory |
| `C-x C-s` / `C-x C-w` | save-buffer / write-file | save (atomically) / save under another name |
| `C-c g`, `<f5>` | revert-buffer | read the file again |
| `C-c n` | new-sheet | a new empty sheet |
| `C-c o`, `C-RET` | open-cell-target | open the file or directory named in the cursor cell |
| `C-c i`, `C-S-RET` | insert-file | insert that file into the sheet at the cursor |
| `C-c u`, `C-c ^` | parent-directory | list the directory (browse, then `C-c o`) |
| `C-x C-c` | quit | |
| `<f1>`, `C-h b` | help | the keys, in a pane on the right |
| `C-h k` / `C-h f` | describe-key / describe-function | |
| `M-x` | execute-extended-command | any command by its name |
| `C-x C-=` `C-x C--` `C-x C-0` | text-scale-increase, -decrease, -reset | |
| mouse 1 | | select, drag to extend, click a header to select a row or column |
| mouse 1 on header edge | | resize a column |
| mouse 3 | | write a reference to the selection into the clicked cell |
| wheel, `S-`wheel | | scroll |

Find file, write file, go to, isearch and `M-x` use the minibuffer in the bottom bar, with
the candidates listed above it: `TAB` completes, `C-n`/`C-p` choose, `RET` accepts,
`C-g` quits, and `~` means your home directory.

If there are unsaved changes, actions that would discard them (quit, new, revert, open)
only run when you press them a second time. Write file asks the same before it overwrites
an existing file.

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
