# glasswork

A terminal emulator whose screen is RemoteCompose. A program runs on a pseudo-terminal; its
output drives a VT100 / xterm screen; every change of that screen becomes a complete
RemoteCompose document, which the kobento-libs C++ engine plays in the window.

```
program ⇄ pty ⇄ Terminal (VT/xterm parser, cells) → buildFrame → .rc document → rccore + rcskia → window
```

## Build and run

Needs kobento-libs next to this repository (or `-DKOBENTO_LIBS_DIR=...`), built once so its
Skia, GLFW and miniz downloads can be reused.

```sh
cmake -S . -B build
cmake --build build -j10 --target glasswork
build/glasswork                       # your login shell
build/glasswork -- vim README.md      # any program
build/glasswork --record frames/      # also keep every frame as frames/NNNNNN.rc
```

Options: `--font-size PT` (13), `--size COLSxROWS` (100x30), `--record DIR`, `--cpu`.
`--space HOST:PORT` opens no window: the screens go to an rcspace (`../rcspace`) as a panel
there, and its keys and mouse come back.
The button at the top right of the window shows a connection code (`--share`: at once): a QR
code saying `RCP:HOST[:PORT]/MM`, this computer's address, the port it waits on if not 47910,
and the code's side on the screen in millimeters. Glasses running rcspace read it, connect
here, and show the terminal as a panel, while the window goes on: both show the same screen
and both type into it. The button again (lit meanwhile) takes it back; Esc or a click puts
the code away. While it shows in a space, a second button beside it keeps the screen to the
space (`--in-use`: from the start): the window says "In use" and shows nothing of it, and what
is typed in the window still goes to the terminal.

A path in the terminal's text that can be shown (a PDF, an image, a `.rc` document) is
underlined under the pointer, and a click on it (a tap, in a space) opens the file in a viewer:
a window of its own, or a panel beside the terminal when it shows in a space. Arrows, the
wheel or a click turn a PDF's pages. Addresses are links too, underlined under the pointer and opened in this machine's browser by a
click: web addresses (`http://…`, `https://…`) and short links, `go/somedoc`, `b/123456789`,
`aosp/123456`, opened as `http://go/somedoc` and so on. `--short-links LIST` says which first
parts count, a `#` after those only a number may follow (the default:
`go,g,who,b#,cl#,aosp#,ag#,crbug#,crrev#`); so `b/src/main.c` in a diff and `go/src/fmt` are
not links.

Pictures and files for the program: Cmd-V with a picture on the clipboard and no text (a
screenshot; Cmd-Shift-V: the picture or the files even when there is text), or files dropped
on the window, paste their paths where the program is. In an `--ssh` session they are copied
first to `~/.cache/glasswork/pastes` on the other machine, over the session's connection, and
the paths are those; a pasted picture is kept as a PNG in the same folder of this machine.
Nothing is removed afterwards: what a program was shown may be part of a conversation that is
kept. (On Linux the clipboard's picture is read with `wl-paste` or `xclip`.)

Tabs: Cmd-T opens another (the same program: the shell, or the `--ssh` session, over the
connection the first one made), Cmd-W closes the one shown (the window, with the last),
Cmd-1…9, Cmd-Shift-[ and ], Ctrl-Tab go from one to another. From the second tab on a bar at
the top names them (`--tabs`: from the start): a click shows a tab, × closes it, + opens one;
a space that shows the terminal gets the bar too, and its taps do the same. Each tab's program
runs on while another is shown, and a tab closes when its program ends.

`--send TEXT` types text to the program once it is ready for it: a shell's prompt written and
quiet; with `--ssh`, once the connection is made and the login done (never into a question for a
password), and the other machine's shell has written. `\n` is the Enter key:
`glasswork --ssh devbox --send 'cd proj && jetski\n'`. It goes to the first tab only.

`--title NAME` names the terminal (its window, its panel in a space), whatever its programs
ask for. With `--ssh HOST` the terminal is a session on another
machine (`ssh HOST`, its connection shared), and the file is fetched from there with `scp`
over that connection: nothing to set up on the other machine, whose programs only have to
print the path (absolute, or from the home; in a local session, also from where the program
in front is). While a program has the mouse, Cmd-click opens a path. `--view FILE` is the
viewer alone.

Programs can show pictures in the terminal with the kitty graphics protocol (`kitten icat`,
`chafa -f kitty`, `yazi`, matplotlib's kitty backends…): PNG or RGB(A) pixels, deflated or
not, sent in the command (in chunks too: what works over ssh) or, from a program of this
machine, by a file or shared memory; shown at their size or over the cells asked for, a part
of them too, under or over the text, scrolling with it; deleted by id, number, cell or all.
Also: placements by Unicode placeholders (`U=1`, then U+10EEEE cells colored with the
picture's id: what tmux passes on), placements by another one (`P`, `Q`, `H`, `V`), and
animation (`a=f` frames, `a=a` to run it; a frame is drawn over the one added last, or over
none). A resize that wraps the text again takes the pictures along with their lines.

A document names its pictures (`gw:<id>-<serial>-<frame>`, a bitmap by URL) when whoever plays
it keeps them: the window's own player, which has the terminal's, and a space that said so
(`CAN`), to which each is sent once (`IMAGE`) and forgotten when it is gone. To any other space
each picture goes in every document, as a PNG.

The viewer has a refresh button at its top right (or R, F5): the file is fetched again from
where it came (`--from HOST:PATH`, set for a file of an `--ssh` session) and read anew; a file
of this machine is read again. If that fails the page shown stays, with a word on why.

For testing: `--snapshot FILE --after S` writes the window as a PNG and quits;
`--type 'TEXT@S'` types TEXT S seconds in (`\n \r \t \e \xNN`); `--drag X1,Y1,X2,Y2@S`,
`--click X,Y,N@S`, `--resize COLSxROWS@S` and `--print-selection@S` script the mouse, the
window and the selection. `GLASSWORK_DEBUG=1` prints each
frame's size and build / load times. `--bench N --after S` waits S seconds, then times
each stage of making a frame (parse output, build, engine parse and setup, paint, present)
N times, prints mean / median / p95 / best and quits.

Selection: drag to select, double-click for a word, triple-click for a line (across the rows
it wraps on); hold Shift when the program has the mouse. Dragging past the top or bottom
scrolls the history. Cmd-C copies (wrapped rows join into one line, trailing spaces dropped),
Cmd-A selects everything; typing puts the selection away.

Resizing rewraps: rows the program wrote past the end of are joined back into their lines and
cut again at the new width, in the history too, and the cursor stays on its character. The
alternate screen (vim, top…) is the program's to redraw, and is only cut or padded.

Keys: as a terminal's. Cmd-V pastes (bracketed when the program asks), Cmd-+ / Cmd-- / Cmd-0
change the text size, Shift-Page Up / Down and the wheel scroll back through the history,
Cmd-Q quits.

## A frame

Each frame is one small document (about 6 KB for 100×30 of text), written by `RcWriter`:

- the header, with the window's size in pixels;
- per row, one `DATA_TEXT` with the row's characters;
- runs of one background color as `DRAW_RECT`;
- runs of one look (color, weight, italic) as `DRAW_TEXT_RUN` into the row's text, in Menlo.
  Characters other than ASCII are placed one by one, so a fallback font's glyph keeps to the grid;
- box drawing (light, heavy, double) and block elements as rectangles, so lines meet across cells;
- the selection, as a background under the selected cells;
- underline, strike, the cursor (block, bar, underline, or an outline when the window is not
  focused) and a scroll bar when scrolled back.

Building a frame takes about 0.03 ms and loading it into the engine about 0.4 ms.

## The terminal

`Terminal` implements what full-screen programs use: UTF-8, the alternate screen (47, 1047,
1049), scroll regions, insert / delete of lines and characters, SGR (bold, dim, italic,
underline, blink, inverse, hidden, strike; 16, 256 and 24-bit colors, with `;` or `:`),
the DEC line-drawing set, tab stops, cursor save / restore, DECSCUSR cursor shapes, application
cursor keys, bracketed paste, focus events, mouse reporting (1000, 1002, 1003; SGR 1006 or
the legacy encoding), device attributes and cursor-position reports, OSC 0 / 2 titles, wide
(East Asian, emoji) characters, and 10,000 lines of history. `TERM` is `xterm-256color`.

Not yet: combining marks (dropped), rectangular selection,
OSC 8 hyperlinks, OSC 52 clipboard, sixel or kitty images.
