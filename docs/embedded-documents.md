# Embedded RemoteCompose documents (planned, not built)

A program running in glasswork prints an escape sequence carrying a `.rc` document, and the
document shows in the terminal over a rectangle of cells, the way a kitty picture does. Unlike a
picture it can stay live: it animates, keeps its state, and takes touches. Nothing here is
implemented yet; this note records the design agreed on 2026-12-14.

## Why

- A CLI program or agent can print live UI inline: a chart, a progress view, a diff, a form.
- A document's actions can go back to the program as input, so a button in an embedded
  document is a way to answer the program.
- On glasses, an embedded document could later be pulled out of the terminal into its own panel.

## Transport

Same carrier as kitty graphics (see `src/graphics.cpp`): bytes as base64 in an APC sequence,
chunked with `m=1`, optionally deflated (`o=z`), placed at the cursor over `c` × `r` cells or by
Unicode placeholders (U+10EEEE), so it works over ssh and through tmux.

Use a sequence of our own, not a new `f=` value in kitty's protocol: other terminals then pass
over it silently instead of answering with errors. Proposal:

    ESC _ W <keys> ; <base64> ESC \

with the kitty keys that apply (`a`, `i`, `p`, `c`, `r`, `m`, `o`, `q`, `C`, `U`, `z`, `d` for
deletes) and the same replies (`ESC _ W i=…;OK ESC \`). A query (`a=q`) lets a program find out
whether the terminal does this.

## Drawing

Two stages. The first is the fallback of the second.

1. **As a picture.** A second player renders the document to a bitmap, which becomes an
   ordinary terminal picture (`TermImage`). Frozen: no animation, no touch. Works wherever
   pictures already work, including a space that keeps no documents.

2. **As a live layer.** The terminal reserves the cells; the host plays the document in that
   rectangle with a player of its own.
   - In the window: a second player drawing into the window after the terminal's frame.
   - In a space: a new protocol message, "this document, at this rectangle of this panel".
     rcspace already runs one player per panel, so this is a sub-panel. The document is sent
     once and named afterwards, as pictures are (`IMAGE`, `CAN`); a space that does not say it
     can do this gets stage 1.
   - Touches inside the rectangle go to the embedded document, not to the terminal.

Not an option: splicing the document's operations into the terminal's frame. The frame is
rebuilt on every change, so the embedded document's state and animations would reset each time,
and its ids would need renumbering.

## Input back to the program

A document action becomes bytes written to the program, like a mouse report. Proposal: a host
action named `send` whose text is written to the pty, and nothing else. A program that wants
structure reads its own format from that text.

## To settle when building

- **Trust.** `cat` on a hostile file can put a document on screen. Embedded documents get no
  host actions beyond `send`, a size cap (as pictures: the 256 MB quota is too generous here;
  a few MB), and no access to the host's named variables.
- **Scrolling and clipping.** A live layer follows the text as it scrolls (placements already
  do: `graphicsScrolled`, the reflow in `Terminal::reflow`) and is clipped at the grid's edges
  and under the tab bar.
- **Lifetime.** As pictures: gone when its cells are erased, when it scrolls out of the
  history, on reset, and with its tab. A layer of a tab not shown is paused.
- **Frame rate and heat.** A live layer redraws on its own clock; on glasses that costs power.
  Cap it, and pause layers that are scrolled off screen.
- **Size.** The document's own size against the cells asked for: fit, as pictures placed by
  placeholders are.
- **Tabs and the mirror.** Each tab has its own layers (names carry the tab's key, as pictures'
  do). The telemetry mirror would need the layer's document too.

## Order of work

1. The sequence, its parsing and replies; stage 1 (rendered to a picture) through the existing
   picture path.
2. The live layer in the window.
3. The protocol message and sub-panel in rcspace-android; `protocol.h` in rcspace.
4. `send` actions back to the program.
5. A small helper for programs (`gw embed file.rc`) and a test document.
