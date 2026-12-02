# guiltty devlog

## 2026-10-29 — Prologue: pty_lab

_Draft: agent, awaiting user_

**Tried.** Built `lab/pty_lab`, a small C program that opens a PTY with
`openpty`, forks, puts bash on the slave side and prints every byte bash sends
back. It runs interactively or from a script (`./pty_lab 'echo hi' exit`).

**Broke.** The plan expects `\x1b[?2004h` around the prompt, but it never
showed up. It turns out readline on this openSUSE install has
`enable-bracketed-paste off`. With `INPUTRC` pointing at a file that turns it
on, `\x1b[?2004h` appears before every prompt and `\x1b[?2004l` right after
Enter. Also, the openSUSE prompt sets the title with OSC 2 and OSC 1 wrapped in
`\x1b7`/`\x1b8`, not OSC 0.

**Clicked.** The master never returns 0 at the end; on Linux it fails with
`EIO` once the last slave fd closes. With `--keep-slave` the parent keeps
its copy open, bash exits, and the master just goes quiet.

### Prologue questions (draft answers, confirm or correct)

1. **Why must `setsid()` come before `TIOCSCTTY`?** `TIOCSCTTY` only works for
   a session leader that has no controlling terminal yet (`ioctl_tty(2)`).
   After `fork` the child is still in our session and isn't its leader, so the
   ioctl fails with `EPERM`. `setsid()` makes it the leader of a fresh session
   with no terminal, and then it can claim the slave.
2. **What are `\x1b]0;…\x07` and `\x1b[?2004h`?** The first is an OSC
   ("operating system command") 0: set the window and icon title, ended by BEL.
   Here the prompt uses OSC 2 (title) and OSC 1 (icon name) instead.
   `\x1b[?2004h` turns on bracketed paste: the terminal should wrap pasted text
   in `\x1b[200~`…`\x1b[201~` so the shell can tell pasting from typing.
   `\x1b[?2004l` turns it off before the command runs.
3. **Why does `echo hi` come back before its output?** The terminal side
   echoes input the moment it arrives, long before Enter runs anything. In
   canonical mode the kernel's line discipline does it (the `ECHO` flag);
   under readline, bash switches the kernel echo off and echoes the keys
   itself. Either way the echo is written to the master first, and `hi` only
   exists once bash has run the command.
4. **What happens if the parent keeps its slave fd?** The master only sees
   the end (`EIO`) when *every* slave fd is closed. If the parent still holds
   one, bash can exit and the master just goes quiet forever: no EOF and no
   `POLLHUP`. You'd leak a zombie bash and a window that never closes.

### Later

- The NIF should resolve bash's path before forking and call `execve`, since
  `execvp` isn't on the async-signal-safe list.

## 2026-10-29 — MVP 1, steps 1 and 2: PTY NIF, parser v0, screen

_Draft: agent, awaiting user_

**Tried.** Moved pty_lab into `c_src/pty_nif.c`: a NIF resource holds the
master fd and the child pid, and `enif_select` replaces the poll loop. On top
of it, the session: `Pty`, `Screen` and `Parser` under a `rest_for_one`
supervisor, with a pure `Guiltty.Parser` (v0: skip escapes) and
`Guiltty.Grid` (80x24, scroll, pending wrap). `Guiltty.Session.dump(:main)`
prints the screen in iex.

**Broke.** The first run logged `{:error, :echild}` when bash exited. The
BEAM ignores SIGCHLD, so the kernel reaps our children itself and throws
away their exit status. `wait/1` now returns `:gone` for that case, and the
destructor never signals a pid it hasn't just seen alive, since a reaped
pid can be reused.

Elixir 1.20 wants a pin (`^n`) on variables used in binary sizes.

**Clicked.** Exit handling needed no code: the Pty is `significant`, so when
it stops after EOF its supervisor shuts down, and so does the application.

### Later

- Use `pidfd_open` so signalling the child can never hit a reused pid.
- The ignored SIGCHLD means we never learn bash's exit status. Fine for now.

## 2026-10-29 — MVP 1, steps 3 to 7: first light

_Draft: agent, awaiting user_

**Tried.** The renderer: a separate C program with a core (SDL3 window,
port protocol, FreeType atlas) and an OpenGL 3.3 backend behind a struct of
function pointers. The whole grid is one instanced draw call; shaders are
baked in with `#embed`. `Guiltty.Window` runs it as a port with
`{:packet, 4}`, checks the hello's protocol version, sends the setup and
forwards screen updates. Keys come back as TEXT and KEY messages and
`Guiltty.Keymap` turns them into bytes. `mix guiltty` opens a window.

**Broke.**
- `[[nodiscard]]` can't go on function-pointer struct members; GCC warns
  and ignores it.
- Under SDL's offscreen driver, LeakSanitizer reports 128 bytes from an
  unloaded library (Mesa's software EGL). The headless tests run with
  `detect_leaks=0`; on X11 the debug renderer exits with no reports at all.
- A test raced the handshake and sent its bad message before the setup.
  Window now has a `ready` flag, and a renderer whose stdin closes during
  the handshake exits quietly.

**Clicked.** The first frame drew correctly on the first try. And because
the Screen sends every row to a new subscriber, `kill -9` on the renderer
already brings the window back with its contents. That's an MVP 4 feature,
free.

Checked by hand with real X11 key events (XTest): `ls`, `echo`, `cat`,
Backspace, Tab, Ctrl+C on `sleep 100`, Ctrl+D, scrolling with `seq 1 30`,
`exit` closing the window, and closing the window ending bash, with no
leftover processes.

### Later

- The cursor is always drawn, even while a program would hide it (DECTCEM,
  MVP 2).
- The window isn't resizable yet (MVP 2).
- Font and size are fixed (Source Code Pro via fontconfig, 18 px).

## 2026-10-29 — Killing things from Observer

_Draft: agent, awaiting user_

**Broke.** Killing the session supervisor from Observer closed the window
and, in a release, stopped the VM. The old Pty traps exits, so it was still
in `terminate/2` (waiting up to a second for bash) when the root supervisor
restarted the session; the new Pty found `{:main, :pty}` taken
(`already_started`), the restart failed and the root supervisor gave up.
Elixir hides those supervisor reports by default, so it looked like a
silent shutdown.

Also found: after the Screen restarted, the Window stayed subscribed to
nobody and stopped updating. And killing the Registry stopped the app.

**Fixed.** The Pty's `terminate/2` returns at once and a helper process
waits for bash. `Session.start_named/3` waits for a dying previous owner of
a name before registering. The Window monitors the Screen and subscribes
again. The root supervisor is now `rest_for_one`, with the Registry first.
Every kill now recovers; restarting the session also restarts the Window,
so the window closes and reopens.

**Clicked.** To see why a supervisor gave up, remove the logger's primary
filters (`:logger.remove_primary_filter/1`) and the hidden supervisor
reports show up.

## 2026-10-29 — MVP 2: Color

_Draft: agent, awaiting user_

**Tried.** Parser v1 (Paul Williams' DEC state machine, with colon
sub-parameters and caps on everything), a `Guiltty.Terminal` that gives the
commands meaning, and a grid of 10-byte cells with a pen: SGR with 16, 256
and 24-bit colors, cursor movement, erase with back-color-erase, DECTCEM.
The renderer now gets the theme's 256-color palette in the setup message,
resolves each cell's colors itself, and draws in two passes (backgrounds,
then blended glyphs with fake bold, underline and strikethrough). The
window resizes: the renderer reports the new grid, the Screen resizes
without reflow, and `TIOCSWINSZ` makes the kernel send SIGWINCH. Protocol
version 2. `TERM=xterm-256color`, `COLORTERM=truecolor`.

**Broke.**
- Recording fixtures: `/etc/services` doesn't exist on openSUSE (it's in
  `/usr/etc`); `man ls` stops to ask which `ls` (use `man 1 ls`); keys typed
  before `less` is ready get lost and the recording hangs; and the
  recorder's `set -e` swallowed a nonzero exit silently.
- C23: `constexpr` allows one declarator per declaration.
- My live `git log` went through `less`, which draws at the bottom of the
  screen without the alternate screen (mode 1049, MVP 3).

**Clicked.** 13 recorded fixtures, and every snapshot matched pyte (an
independent Python VT emulator) cell by cell: text, cursor, bold,
underline, inverse and colors.

### Later

- MVP 3: alternate screen (1049), DECSC/DECRC, scroll regions, arrow keys.
- `less`'s `ESC[22;0;0t` (save the window title) is ignored.

## 2026-10-29 — Your shell, not bash

_Draft: agent, awaiting user_

**Broke.** guiltty always started bash, because `Pty` hard-coded
`System.find_executable("bash")`. Running zsh with powerlevel10k inside
also showed the prompt's Unicode as `?` (MVP 5's job), and `extop` failed
with "the name guiltty@hs-suse seems to be in use".

**Fixed.** The shell is now `$SHELL`, then the login shell from
`getent passwd`, then bash, then `/bin/sh`.

**Found.** The extop error is guiltty passing its release environment
(`RELEASE_NAME`, `RELEASE_NODE`, `RELEASE_COOKIE`, `BINDIR`, ...) to the
shell. Any Mix release started inside guiltty takes `RELEASE_NODE` from it
and collides; and every program can read the cookie.

**Fixed, too.** The shell no longer gets `RELEASE_*`, `BINDIR`, `ROOTDIR`,
`EMU` or `PROGNAME`. It matters even more for the cluster idea: a cluster
cookie opens every node, so it must never reach a shell. Left alone on
purpose: asdf's `ASDF_INSTALL_*`, `MIX_HOME` and `MIX_ARCHIVES`, which come
from the tool setup, not from guiltty.

## 2026-10-29 — MVP 3: The vim fight

_Draft: agent, awaiting user_

**Tried.** The alternate screen (47, 1047, 1049), DECSC/DECRC and CSI s/u,
scroll regions with IL/DL/SU/SD and a region-aware IND/RI, ICH/DCH, insert
mode, autowrap off, origin mode, REP, DEC line drawing (as ASCII
lookalikes until MVP 5), DECSTR, DECALN, and answers to DA1, DA2, DSR and
CPR. Keys: arrows, Home/End, Insert/Delete, PgUp/PgDn, F1-F12 and Shift+Tab
in normal and application modes, with modifiers. Paste (Ctrl+Shift+V,
Shift+Insert) with bracketed paste. Mouse reporting (1000/1002/1003, SGR
1006 and X10). Window titles from OSC 0/2. The renderer uploads only the
rows that changed. Protocol version 3.

**Broke.**
- My own test assumed 1049 homes the cursor; it doesn't, in xterm or here.
- In `--demo` mode the renderer was writing key events to stdout, which is
  the terminal you started it from (a bug since MVP 1).
- Comparing vim's output with pyte took a while: pyte has several gaps
  (no REP, no CSI s/u, ignores line drawing in UTF-8 mode, chokes on vim's
  probes), and its result changes depending on whether you read its screen
  in between. Bisecting byte by byte found each one.

**Clicked.** 19 fixtures, including two real vim sessions (split, insert,
Ctrl+D/E/Y scrolling); all match pyte where pyte implements the feature.
Live: vim with a split, scrolling one window, then `:qa!` brings the shell
screen back intact; same for less.

**Bosses.** With tmux, htop and btop installed: htop (meters, colors,
arrow keys in application mode, F5 tree view), tmux with three panes
(re-laid out on window resize, `[exited]` and the shell screen back), btop
(layout and truecolor; its graphs are braille, so `?` until MVP 5), and
extop (tabs, quit) all work live. A multi-line paste into zsh stays one
pasted block until Enter. bash needs readline's
`enable-bracketed-paste on`, which this openSUSE has off.

**Clicked, again.** tmux is the better reference: run a program in a
hidden 80x24 tmux pane, record its bytes with `pipe-pane`, and compare
guiltty's screen with `tmux capture-pane`. htop, vim, less, and tmux
itself running inside tmux all match, row for row and cursor included.

Flaky tests: the mouse test slept 300 ms for bash to turn mouse mode on;
it now waits until the Window has seen the mode. Waits for real shells and
renderers went from 2-3 s to 5 s. Even so, one unidentified failure showed
up about once in 100 full runs, and 151 runs of
`mix test --repeat-until-failure 150` passed. Next time it happens, the
first lines of its output say which test it was.

### Later

- Cursor shapes (DECSCUSR), focus events (1004), OSC 10/11 color queries.
- Tab stops (HTS/TBC) are fixed at 8.
- Alt+key isn't sent as ESC + key yet.

## 2026-10-29 — MVP 4: The BEAM advantage

_Draft: agent, awaiting user_

**Tried.** Tabs as sessions under a DynamicSupervisor, with `Guiltty.Tabs`
keeping order, titles and the active tab, and adopting running sessions
if it restarts. The Window became a view: closing it leaves the tabs
running, and the release's `guiltty` command (rel/env.sh.eex) starts the
node as a daemon if needed and opens a window on it. The chaos key
(Ctrl+Shift+K) kills the parser; the Pty notices the second attach, emits
telemetry and sends SIGWINCH (a new `winch/1` NIF), and the window's
border flashes. Backpressure end to end: Pty-to-Parser credits, a
synchronous Screen.apply, and the Window pulling one update per frame the
renderer reports. Config as code with live theme, font and keys.
Telemetry for reads, parses and frames. Protocol version 4.

**Broke.**
- `Task.async` links: a config that raised killed the Config process. A
  monitored, unlinked process fixed it; a test caught it.
- The flaky test from MVP 3 showed its name at last: a test called
  `Session.dump` while the session was restarting and the Screen wasn't
  registered yet. The `eventually` helpers now treat an exit as "not yet".
  31 repeated runs passed after that.
- My first chaos-key run opened vim on a swap-file prompt left by an
  earlier killed vim in my scratch directory.

**Clicked.** Live, through the release: three tabs, vim in one; the chaos
key flashes the halo and vim keeps working (`4Gdd` after it). Closing the
window and running `guiltty` again brings all three tabs back, vim as it
was. Editing the theme in config.exs recolors the open window in about a
second; a bigger font re-lays out the grid and vim follows. A 101 MB `cat`
in one tab took 6.3 s while another tab answered in 6 ms.

**Later the same day.** The chaos key went away after review: a key that
kills part of the terminal is a demo, not a daily-driver feature, and an
accidental press loses bytes in a plain shell. Killing a parser from
`guiltty remote` shows the same recovery (book chapter 12); the halo still
flashes on any parser restart.

**Not verified by me.** `kill -9` on the renderer: the safety checks in
my environment didn't allow it this time. It worked in MVP 1, and the new
Window takes the tabs back through the same path as reattaching.

## 2026-10-29 — MVP 5: Daily driver

_Draft: agent, awaiting user_

**Tried.** Unicode from end to end. The parser decodes UTF-8 and keeps a
character cut in half by a read until the next one. The grid splits text
into grapheme clusters, one per cell, two for wide ones (a cell grew from
10 to 14 bytes: a 32-bit glyph, 16 bits of attributes). Clusters with
several codepoints get ids, and ROWS messages carry their text to the
renderer. Widths come from glibc's own `wcwidth`, baked into a table by a
small C program, so guiltty agrees with `ls` and readline. The renderer
learned fallback fonts (fontconfig), shaping (HarfBuzz), color emoji, and
an atlas that fills as glyphs appear. On top of that: 10,000 rows of
scrollback, search, mouse selection with the X11 PRIMARY and CLIPBOARD,
dead keys and input-method preedit, zoom and HiDPI. Protocol version 5.

**Broke.**
- The first scrollback was a map from row number to row. On a flood of
  short lines it halved the speed. Profiling showed one map update and one
  allocation per line; now rows collect in a list and every 256 become
  one binary. Now 6.6 MB/s with scrollback; MVP 4's grid did 7.0 MB/s
  without any.
- The property test (random emoji, accents and flag halves, cut at random
  places) found that a flag split across reads paired the wrong regional
  indicators. The previous cluster is now segmented again together with
  all the new text, not just its first grapheme.
- A race: scroll back with the wheel, type at once, and the view stayed
  back, because the Window learns the scroll position only from the next
  update. It now also remembers that it moved the view itself.
- Several of my tests were wrong, not the code: `"é"` in source is the
  single codepoint U+00E9, not a cluster; "hello world" wraps at 10
  columns.

**Clicked.** A real `ls` recording of a folder named in Japanese, emoji,
flags and combining accents lines up column for column. On a private X
server with the US-International layout, real key events typed
`echo ¿Qué tal, señor?` with dead keys and bash printed it back. In the
same session, `seq 1 12000` was searched for `5000` almost 7,000 rows
back. A drag selection was copied with Ctrl+Shift+C and pasted back with
Ctrl+Shift+V, and a middle click pasted the PRIMARY selection. The
renderer runs clean under AddressSanitizer with leak checks on.

**Not verified.** A real HiDPI screen (Xvfb with SDL's scale override
doubled the font, as it should) and a CJK input method with a candidate
window (no IBus or Fcitx here). Kanji show as tofu until
`noto-sans-cjk-fonts` is installed. The week as your only terminal is
yours.

### Later

- Width of ZWJ sequences: wcswidth says 6 for 👨‍👩‍👧, guiltty draws 2.
  DEC mode 2027 (grapheme cluster width) would let programs agree.
- Reflow on resize, and joining wrapped rows when copying (selection puts
  a newline at every row end).
- OSC 52 (programs setting the clipboard), OSC 8 hyperlinks, URL detection
  (the MVP's stretch goal).
- Real bold and italic faces instead of the one-pixel smear.
- Box-drawing characters drawn by guiltty instead of the font, so lines
  meet without gaps. (Done on 2026-10-30.)

## 2026-10-30 — powerlevel10k, side by side with Ghostty

_Draft: agent, awaiting user_

**Tried.** Your prompt looked cut in guiltty and whole in Ghostty.
Recording what zsh prints showed why: `░▒▓` at the ends of each segment,
which the font draws as dot patterns, and three Nerd Font icons (openSUSE,
folder, clock) from the Private Use Area. wcwidth says those icons are
one column wide, but they're drawn wider, so guiltty cut them to one cell.
Now guiltty draws block elements, shades and the light and heavy box
lines itself (`sprites.c`), as Ghostty does. An icon followed by a space
can spill into that space. Any glyph from a fallback font that still
doesn't fit is shrunk instead of cut.

**Broke.**
- The first icon fix centered the icon across both cells, which closed
  the gap p10k leaves after the branch icon. Ghostty centers it on its own
  cell and only spills, so guiltty does too.
- Anti-aliased straight lines: a 2-pixel heavy line came out as one solid
  row between two half-transparent ones, and looked double. Straight lines
  are whole pixels now; only the rounded corners are anti-aliased.

**Clicked.** On a private X server, your real zsh with p10k in guiltty
looks like your Ghostty screenshot. A test page of boxes (light, heavy,
rounded), shades, quadrants and eighths joins with no gaps.

### Later

- Double box lines (═ ║ ╔) and dashed ones still come from the font;
  powerline separators (U+E0B0 to U+E0BF) too.

## 2026-10-30 — MVP 6: The window and the config

_Draft: agent, awaiting user_

**Tried.** You asked for Ghostty-style window controls, then chose
something smaller: keep KDE's title bar, keep keybinds instead of buttons,
and make the tabs look better. Tabs are now flat, with thin separators
and a blue accent line under the active one; long titles end in `…`.
Ctrl+, opens the config file in your editor, creating it from the example
first. The renderer does that with `SDL_OpenURL`, since it runs in your
desktop session. The config grew:
- named themes (Dracula, Gruvbox, Solarized, Catppuccin);
- cursor style and blink, which programs can change with DECSCUSR, plus a
  hollow cursor when the window isn't focused;
- window padding, starting size and background opacity;
- which shell to run, and new tabs starting in the current tab's
  directory (`/proc/<pid>/cwd`, then `chdir` in the NIF between fork and
  exec);
- copy-on-select, wheel lines, bold-is-bright.

Protocol version 6.

**Broke.** Little. The hollow cursor didn't show at first on the test X
server: with no window manager, the window never got a "focus lost"
event, because it never had focus. Moving focus away by hand showed it
works. My first book draft said plain vim changes the cursor shape out
of the box. It doesn't; neovim does.

**Clicked.** On a private X server: three tabs in the new style, tabs 2
and 3 opened in the directory tab 1 had `cd`'d into. Changing padding in
the config re-laid out the open window. A program's DECSCUSR turned the
cursor into an underline. A translucent window starts and draws (Xvfb has
no compositor, so the transparency itself is yours to see).

### Later

- OSC 7 (the shell reporting its directory), so `:inherit` follows a
  program that changes directory, not just the shell.
- Opacity changes without reopening the window.

## 2026-10-30 — The tab bar can go at the bottom

_Draft: agent, awaiting user_

`tab_bar: :bottom` in the config. The renderer keeps the bar as row 0
of its cell mirror and only changes where it draws it: the vertex shader
puts row 0 last and the other rows one up, and mouse clicks are mapped
back the same way. The accent line moves to the tab's top edge. Protocol
version 7: one more bit in the OPTIONS flags. Checked on a private X
server: the bar at the bottom, and a real click on tab 1 switched to it.
My first click script never found the window, so it sent nothing; the
bug was in the test, not guiltty.

## 2026-10-30 — Config errors show in the window

_Draft: agent, awaiting user_

A broken config used to show up only in the log, so a typo just looked
like guiltty ignoring you. Now the tab bar shows it in red, as one line
with the file and line (`⚠ config.exs:3: theme: unknown name "drakula"`),
until a save loads. Protocol version 8: the status message carries a
style.

**Broke.** The live test found what the unit tests didn't: start guiltty
with a broken config and the window never appeared. Config tells a new
subscriber about the error at once, the Window passed it to the renderer
before the setup, and the renderer exited on the unexpected first
message. Since the Window restarts when its renderer dies, it crash-looped.
Now nothing but the setup goes out before the handshake. A new test
reproduces it (it fails with the guard removed). Also, the line number
went missing for errors raised while the file runs, when the config sits
inside the current directory: stacktraces name it by a relative path.

## 2026-10-30 — Typos in the config, and settings without checks

_Draft: agent, awaiting user_

You asked whether new settings would warn too. Errors in general did, but
a misspelled name (`curser:`) was silently ignored, and a new setting
without a check would let any value through. Now unknown names are
reported, with a suggestion when one is close (`did you mean :cursor?`),
in every section, `keys:` included. A test feeds every setting a nonsense
value and expects an error; I checked that it fails for a setting added
without a check. Odd shapes like `font: :big` used to crash the Config
process; now they're an error message too. AGENTS.md has a "Config
options" rule: default, check, example line and book row, together.

## 2026-10-30 — A cheatsheet, NvChad-style

_Draft: agent, awaiting user_

Ctrl+Shift+/ shows every key on one page: cards in columns, colored
titles, keys on the right, built from the config so rebinding shows. The
nice part is that it needed no C and no protocol change. Elixir draws it
the way a program would, with cursor moves, palette colors and box
characters, through the same parser and terminal into a grid, and the
Window sends those rows instead of the tab's. Live on a private X server
in Catppuccin, opened and closed with real key presses. Two glitches
caught on the way: keys that didn't fit were cut ("Ctrl+Shift+T…" for
Ctrl+Shift+Tab), so now they get a line of their own; and on a narrow
window the help text ran into the title, so it's left out there.

Later the same day: you pointed out the sheet looked scattered, and it
was: cards went into whichever column was shortest. Now they sit in a
centered grid, rows balanced (6 cards with room for 5 per row are 3 + 3),
every card in a row as tall as the tallest, so tops and bottoms line up.
On an 80-column window the cards narrow a little so two fit side by side.

## 2026-10-30 — A selection that outlived its text

_Draft: agent, awaiting user_

You found it: select something, run `clear`, and the highlight stayed, a
white block over an empty screen. Selections hold row numbers so they
can follow their text through scrolling, and nothing ever dropped them.
Now the Screen remembers the selected text when the mouse lets go, and
drops the selection when the text under it changes, the way Alacritty and
Ghostty do. Comparing the text rather than the rows keeps a selection
that only scrolled. A test selects a line, scrolls it away with `seq`
(still selected), then runs `clear` (gone); it fails without the fix.

## 2026-10-30 — v0.7.0 begins: an installer

_Draft: agent, awaiting user_

v0.7.0 is "let's install and test". First piece: `./install.sh`, which
builds a release into `~/.local/lib/guiltty` (built next to the old one
and swapped in only if the build worked), adds a `guiltty` command, a
menu entry and the icon in every size, and `--uninstall` takes it all
away again. The renderer now names its window's class (`SDL_SetAppMetadata`)
so taskbars match it with the menu entry, and sets its own window icon,
from a BMP because SDL3 reads nothing else. A placeholder logo (`>_`)
waits for the real one; `make icons` makes every size from it. Tried in a
scratch prefix: installed in 3.5 s, the installed copy opened a window on
a private X server with class `guiltty` and a 128x128 icon, and
uninstalling left no files.

Later: your logo arrived as four SVGs (the mark, a favicon, the lockup,
the lockup on a card). The app icon is made from your pieces: the card's
dark rounded square with the mark in its lavender (`logo.svg`). At 16
pixels the cursor bar and the chevron merged into something like "D_", so
16 and 24 come from `logo-small.svg`, just `>_`, a bit bolder. ImageMagick
here refuses SVG (security policy) and rsvg-convert isn't installed, so
`make icons` renders with headless Chromium unless rsvg-convert is there.

## 2026-10-30 — Closing the window quits, unless you ask it not to

_Draft: agent, awaiting user_

You noticed guiltty "started where you left it". It wasn't starting at
all: closing the window had left the shells running (detach, since MVP 4),
and the next window showed the same shells. That's now opt-in:
`on_close: :quit` (default) closes every tab when you close the window,
so the last tab ending stops guiltty, as after the last `exit`;
`on_close: :detach` keeps the old behavior. A renderer crash still just
reopens the window. Checked with an installed copy on a private X server:
asked its window to close the way a window manager does, and the whole
node was gone a moment later.

Later: `on_close` didn't last an hour. Your better idea: quit by default,
and lock just the tabs you want to keep (Ctrl+Shift+L, a 🔒 in the tab
bar). Closing the window closes the unlocked ones; the locked ones keep
guiltty running for the next window. Tried live with an installed copy:
two tabs, one locked, window closed, guiltty still running with just the
locked tab, and the reopened window showed it. The new unknown-name check
caught the example config still saying `on_close`. And the 🔒 came out as
a plain white lock: Source Code Pro has its own, and guiltty used any open
font that covered a character before asking for an emoji font. Now emoji
look for an emoji font first.

## 2026-10-30 — MVP 9: Broadcast

_Draft: agent, awaiting user_

**Tried.** Your idea, typing once into many SSH tabs, with the risk you
spotted: a dropped connection quietly turns a tab into your local shell.
The answer was already in the kernel: every terminal has a foreground
process group (`tcgetpgrp`), and when ssh exits the shell takes it back.
A tab joins the group (Ctrl+Shift+B) only while ssh or mosh-client is in
its foreground, and that process is remembered. Before every keystroke,
and once a second, every tab is checked; if one changed, nothing is sent
anywhere and the bar says `⚠ broadcast paused: tab 2 disconnected`. Host
names come from ssh's command line in /proc. Tabs owns the group, next to
the tab list and the locks.

**Broke.** No sshd here, so the live test used a copy of `cat` named
`ssh` (the kernel names a process after its file), which "drops" on
Ctrl+D. My first live run looked like a failure: a keystroke meant for
nowhere went through. My own script had pressed Ctrl+Shift+B once too
often and taken the tab out of the group. The test for the race between
the check and the write isn't possible: the gap is real but microseconds,
and it's written down in chapter 18 instead.

**Clicked.** Two tabs broadcasting, a third left alone; one tab's "ssh"
ends; the next keystroke goes to nobody; the bar turns red with ⚠ on the
lost tab.

### Later

- A tiled view of the group, to watch every server's output at once.
- Flag tabs whose output differs from the others (a failed command on one
  server).

Later: you had to `ssh localhost` to put your own machine in the group.
Now a local tab can join on purpose: the first Ctrl+Shift+B says it's
local, a second within three seconds adds it, marked 🏠. It isn't
checked, because there's no connection to lose and every local command
takes the foreground. The second press is what keeps a tab whose ssh just
died from slipping in as "local".

## 2026-10-30 — MVP 10: Vulkan

_Draft: agent, awaiting user_

**Tried.** A second backend behind the seam that's been waiting since
MVP 1: same cells, same two instanced draws, same shaders (ported to
Vulkan's GLSL, compiled to SPIR-V by glslc, baked in with `#embed`). What
GL's driver does quietly is code now: picking a GPU that can present to
this window, a swapchain rebuilt when the window resizes, two frames in
flight with fences and semaphores, the atlas uploaded through a staging
buffer with layout barriers around the copy. Vulkan is the default; if it
can't start, the Window starts the OpenGL renderer in its place and says
so in the bar. To test it without a screen, the renderer learned to
replay recorded port messages and save a screenshot.

**Broke.** The first run under the validation layers found one error:
`discard` compiles to "demote to helper invocation" for Vulkan 1.3, which
must be switched on even though every 1.3 GPU has it. The fallback first
watched for "died before its hello", which never happens: the renderer
says hello before it makes its window. The real sign is "died before
drawing a frame". RADV can't present on Xvfb (no DRI3), so live tests
there run on lavapipe, and RADV was tested on an offscreen surface.

**Clicked.** OpenGL and Vulkan, from the same recording: 0 of 359,476
pixels differ, on the RX 6600 and on lavapipe. Four live resizes under the
validation layers: not one message.

### Later

- Only redraw dirty rows into each frame's cell buffer (today every frame
  copies all cells: a few hundred KB, not worth the bookkeeping yet).
- MAILBOX present mode for lower latency where the driver has it.
- A Wayland run (only X11 has been tried).

## 2026-10-30 — A changelog, and install instructions for someone else

_Draft: agent, awaiting user_

You asked for a changelog and an install guide for people who don't have
Elixir yet. `CHANGELOG.md` covers every tag from v0.1.0 to v0.10.0, put
together from the tags, the commits and this devlog. Two entries I had
filed by memory were wrong, and git corrected them (`working_directory`
came in 0.6.0, not 0.7.0). The README now goes from nothing to an
installed guiltty: a table of what to install and why, one command each
for openSUSE, Fedora, Ubuntu and Arch, then `./install.sh`. The package
names for the three I can't try were checked against their package
sites. Two traps found that way: Ubuntu 26.04's Elixir is 1.18 (too old),
and the NIF needs `erl_nif.h`, which Ubuntu ships separately in
`erlang-dev`.

Writing it for a stranger found a real bug: on a fresh Elixir, `mix
deps.get` stops to ask about installing Hex, and telemetry needs rebar3.
install.sh hides that output, so the install would have hung silently.
It now installs both itself (`mix local.hex --force --if-missing`).
Also fixed: four chapters and the overview still named `guiltty_gl` as
the renderer.

Not tried: a full install on a clean machine, or Elixir 1.20 on an
older Erlang/OTP than 29.

## 2026-10-30 — Tabs like the website mockup

_Draft: agent, awaiting user_

A mockup for the website drew guiltty's tabs nicer than guiltty draws
them: just the title, lots of air, no numbers, no `│` between tabs. You
asked for that look as pure style, without touching sizes. So
`build_tab_bar` now pads each title with two cells on each side and
drops the number, the separator and the bold on the active tab. The bar
is still one cell row, so the grid math and mouse clicks are untouched.

What we gave up: the numbers were the only hint for Ctrl+Shift+1..9 (I
first told you no such keys existed; they do). The mockup's other trick,
a taller bar with the text centered and a gap under it, needs the bar to
stop being a grid row, and stays for later.

### Later
- A taller tab bar with centered text and a gap under it, like the
  mockup (its own pixel height instead of cells row 0).

## 2026-10-30 — Ligatures

_Draft: agent, awaiting user_

You asked whether guiltty does ligatures (it didn't), and then for them
in 0.11.0. The reason it didn't: every cell is shaped alone, so HarfBuzz
never sees `-` and `>` side by side, and the font's rules never fire.

The fix is a second pass over each row. Runs of ASCII punctuation in one
style are shaped together with the primary font, and every glyph is
compared with the character's plain one. JetBrains Mono turned out to
keep one glyph per character: `->` becomes an empty spacer and a
`hyphen_greater.liga` that draws the whole arrow back over the first
cell. "Different from the plain glyph" catches that and the classic
one-glyph ligature alike. Each span then goes into the atlas the way a
wide character does, N slots side by side, so the backends, the shaders
and Elixir didn't change. The only protocol change is a flag bit in
OPTIONS (version 9).

You picked: on by default, the cursor doesn't break a ligature, and only
punctuation is checked (letters would mean shaping every word on every
update). What clicked: `fonts_render` already drew multi-character text
across several cells, so drawing a ligature needed no new code.

Not tried: Fira Code (not installed), and how it feels while typing.
Tests use JetBrains Mono and skip themselves without it.

## 2026-10-30 — Security, step 1: hardened builds and two analyzers

_Draft: agent, awaiting user_

v0.12.4 is the security MVP: guiltty won't be as fast as Ghostty, but its
C should be very hard to break. Step one was the cheap layers.

Every C file is now built with the hardening flags from the OpenSSF
guide (FORTIFY_SOURCE=3, the stack protector, stack-clash protection,
CET, zeroed locals, PIE, full RELRO, no executable stack). `readelf`
shows them in the binaries. The new warnings found one thing: an
ignored `chdir` in the forked child, which GCC doesn't let a `(void)`
cast hide.

`make analyze` runs GCC's `-fanalyzer` and Clang's analyzer. Between
them they found four things. GCC: `block()` indexed its quadrant table
with only a lower bound on the character (safe only because its one
caller checked), and a false fd leak in `--replay`. Clang:
`shape_run` trusted `fonts_ligatures`, in another file, to stay inside
the run, and `decode_cell` left colors unset if a read could fail.
Nothing crashed, but each was safe only because of code somewhere else.
All fixed, and each analyzer found what the other missed.

Also decided: distribution stays on for the launcher, but locked down
(a later step), and the performance ideas wait.

### Later
- Speed: a launcher that doesn't boot two VMs (pidfile + FIFO, or a
  small C client on a Unix socket): about 4 s to open today, about
  0.7 s cold and near-instant warm after.
- Throughput benchmarks and profiling; upload only the rows that
  changed.

## 2026-10-30 — Security, step 2: fuzzing, Valgrind, and a launcher race

_Draft: agent, awaiting user_

Two fuzz targets now hammer the renderer's input. `fuzz_framing` is the
`{:packet, 4}` reader; `fuzz_messages` is the whole message path,
`read_setup` then `apply_message` and `draw`, the real code included
whole, with the GPU swapped for a backend that checks what it's asked
to draw. A fuzz input is a replay file, so any crash replays in the real
renderer. Ten minutes each: 248 thousand message inputs and 8.5 million
framing inputs, no crash. Writing the harness found a real bug first:
the renderer used `SDL_GetWindowSizeInPixels`'s results without checking
it had succeeded, in five places.

The first run "found" a leak that wasn't one: fontconfig keeps some
pointers as encoded offsets, so LeakSanitizer can't follow them. The fix
excuses exactly that path, which needs full stack traces, at about half
the speed. Valgrind was expected to drown in Mesa noise; it reported
nothing at all, on both renderers.

Then you benchmarked against alacritty and ghostty and `hyperfine
guiltty` failed with status 1. Two things were going on. Alacritty's
times are how long each window stayed open; guiltty's launcher hands the
window to a background node and returns, so the numbers don't compare.
And the launcher had a race: if the window closed while it was talking
to the node, it reached a node that was shutting down, and failed. A
test that closes the window at different moments during a launch caught
it (2 failures in 8 with the old launcher, 0 in 16 with the new one).
The new launcher returns as soon as it has started a node (that node
opens its own window), and if a running node can't open a window, it
waits for it to finish and starts a new one.

### Later
- Several windows, each with its own tabs (today `guiltty` raises the
  one window).

## 2026-10-30 — Security, step 3: the PTY NIF audit

_Draft: agent, awaiting user_

The NIF read well: sizes checked, everything copied before `fork`, only
async-signal-safe calls in the child. The audit still found five things,
none of them ever seen to happen, which is the point.

The worst was signals by pid. The BEAM ignores SIGCHLD, so the kernel
reaps a shell the moment it exits, and its pid is free. The reaper task
did `wait` (running), then `kill(pid, SIGKILL)`: if the shell exited
between the two and its pid went to another tab's shell, that one died.
It needs a pid to come round in milliseconds, out of 4 million, so it's
rare, but it's the kind of thing that happens once and can't be
explained. The child is now held as a pidfd, which means that one
process forever; once it's gone, signals fail with ESRCH.

The rest: a lock per pty (the Pty process and the reaper task can call
into the same resource from two threads), `close` marking the pty closed
before the BEAM gets round to closing the fd, a `read` that could have
handed out a stale buffer tail if shrinking it ever failed, `kill`
accepting any number as a signal, and an instant where the PTY fds
weren't close-on-exec (now `posix_openpt(O_CLOEXEC)` and `TIOCGPTPEER`).

I first described the close race as wider than it was: the old
`pty_stop` did mark the fd closed, just a few instructions after closing
it, on another thread. Checking that against the old code before
handing over is what caught it.

New tests throw junk at every argument (StreamData's `term()`), call a
closed pty and a dead one, hammer one pty from sixteen processes while
one closes it, and count the BEAM's open files after fifty open/close
cycles. Against the old NIF, only the signal-range test fails: the races
can't be provoked on demand.

## 2026-10-30 — Security, step 4: what programs can make guiltty do

_Draft: agent, awaiting user_

The good news first: guiltty answers only four queries, all with text it
makes itself. No title reports, no clipboard for programs, no window
operations. A property test now feeds thousands of random escape
sequences and checks every answer is one of those four shapes.

Two real findings. The first: answers nobody reads. I expected the
kernel to hold them, and in line mode it does (it discards what doesn't
fit). In raw mode it refuses them instead, so they waited in the Pty: a
program sending 300,000 queries left 2.7 MB behind, three times what it
sent, with no limit. A server over ssh could run guiltty out of memory
that way. Answers now go through `Pty.answer/2`, which keeps whole
answers while the backlog is under 64 KB. The first version of the cap
let one batch through on top (73 KB), because a single read of queries
makes about 190 KB of answers at once; the test caught it.

The second: tab titles could wear guiltty's own markers. A server
calling itself "📡 prod" would look like a tab in the broadcast group.
Titles now lose the markers, bidi controls (Elixir itself refuses those
in source code, I found out trying to test it) and control characters,
and are made valid UTF-8.

Also: `RESIZE` from the renderer is capped at 4096 x 4096, its own limit.

## 2026-10-30 — Security, step 5: closing the network door

_Draft: agent, awaiting user_

The launcher reaches the running guiltty over Erlang distribution, and
distribution's only lock is the cookie: whoever has it and can reach the
port can run anything as you. Three things were wrong. The node listened
on every interface. The cookie was on the VM's command line, `-setcookie
47UYX...`, which `ps` shows to every user (it was even in the log). And
the COOKIE file was 0644, saved only by a 0700 home folder.

Now the node is `guiltty@127.0.0.1` and listens only there
(`inet_dist_use_interface` in vm.args, for the launcher's nodes too).
The cookie comes from `~/.erlang.cookie`: Mix's start script passes
`--cookie` in four places, so a release step in mix.exs removes them, and
fails the build if Mix ever writes the script differently. Checked on a
test release: no cookie in /proc/PID/cmdline, the port on 127.0.0.1
only, a wrong cookie gets `pang`.

The surprise was speed. The race test from step 2 suddenly "failed":
closes at 0.9 s and later found no window. They were landing after the
launcher had finished: a warm `guiltty` now takes 0.8 s instead of 2.5 s,
because the short name made Erlang look up a hostname that doesn't
resolve, on every call. The test now tells closes during a launch (21 of
them, all fine) from closes after.

That's all five steps. MVP 12 is ready for its loot and the tag.

## 2026-10-30 — Multi window, step 1: desks

_Draft: agent, awaiting user_

You asked for windows that are 100% independent. The one window was
built in deep: a global `Tabs` with the tab list, the active tab, the
locked set and the broadcast group, a Window registered under one name,
and `open_window` that raised it. Tabs could already attach several
windows, but they'd all have shown the same tabs.

So each window is now a *desk*: a little supervisor with its own Tabs
and its own Window, rest_for_one, ending when its Tabs ends. Sessions
stay where they were, under one global supervisor, but with ids unique
across desks (`System.unique_integer`) and their desk's id stored as the
Registry value, so a Tabs that crashes takes back its own sessions and
nobody else's. "guiltty stops when the last tab closes" used to be Tabs
being significant; with many Tabs that can't work, so a small
`Lifeline` watches the desks and is the significant one.

The Window barely changed: it's told which Tabs is its own and passes
it along. Most of the diff is that, and the tests following suit.

Not done yet: a closed window's locked tabs keep running in their desk,
but nothing opens it again. That and Ctrl+Shift+N are step 2.

## 2026-10-30 — Multi window, steps 2 and 3: windows that come back

_Draft: agent, awaiting user_

With desks in place, the rest was mostly deciding what "a window comes
back" means. A window closed with locked tabs leaves its desk running
with no Window: its Window child is still in the supervisor, just not
running, which `Supervisor.which_children` reports as `:undefined`. The
next `guiltty` finds the oldest such desk and gives it a new window.
Replacing the child, not restarting it: the new launch may come from
another display, and the old child spec remembers the old one.
Ctrl+Shift+N skips all that and asks for a fresh desk.

One test turned flaky along the way: the PTY fd-leak test counted the
BEAM's open files before and after and wanted them equal. The new desk
tests leave reaper tasks behind that close their pidfds a moment later,
so the count sometimes *dropped* during the test. A leak can only make
it grow, so the test now waits for the count to settle and checks it
didn't go up.

v0.13.0 is ready: book chapter 21 has the story, with the real Registry
of two windows (desk 1 owning sessions 2 and 5, desk 3 owning 4).

## 2026-10-31 — v0.14.0: Performance

_Draft: agent, awaiting user_

The rule for this one was: measure, then fix what the numbers say,
without changing what guiltty is. So first `make bench`: the parser and
grid alone, and a real shell `cat`-ing into a real window. Scrolling text
went through the grid at 0.8 MB/s.

The profile pointed at small things. A fifth of the time was building a
set of all forty row numbers on every line feed, to say "every row
changed"; now that's `:all`. Then batching: `seq` reaches the grid as
thousands of print, CR, LF, and each one shifted the whole screen and
saved one row; now plain lines are laid down together and the screen
scrolls once. The first try barely helped, and counting calls showed
why: a read that ended mid-line left the cursor mid-row, and the whole
next read gave up on the fast path. Then trimming scrollback rows: a
binary search instead of `longest_common_suffix`, and rows that scroll
straight off are made short from the start. 0.8 became 4.4 MB/s.

An equivalence test (fast path vs one command at a time, on random
lines) caught a difference no one would have seen: the newest scrollback
rows were trimmed one way and full width the other. Fixed anyway; the
test is what makes the fast path safe to keep.

The Vulkan renderer now uploads only changed rows, per frame in flight,
like OpenGL. To test it, replays now draw a frame per update, the way a
live window does, and thirty small updates must end on the picture of
one whole update; a planted bug (only the current slot marked stale)
fails it. Honest number: at 120x40 this saves microseconds.

Boot: almost all of a cold start is the VM itself (~0.35 s bare, the JIT
compiling every module it loads). Interactive mode loads modules as
they're used: ~100 ms sooner to the first frame.

You kept the launcher out of scope, so it's still ~0.7 s of a cold start.

### Later
- A launcher that doesn't boot a VM (pidfile + FIFO).
- Colored lines in the batch path (following SGR inside a batch).
- A faster parser scanner.

## 2026-10-31 — v0.15.0: Client and server

_Draft: agent, awaiting user_

You didn't want a pidfile and FIFO in shell ("a workaround"), and the
honest answer was that the launcher was already shell, booting a second
VM to ask "are you running?". So it's now the Emacs way: a C client of
about 200 lines that decides nothing, and an Elixir process,
`Guiltty.Launcher`, on a Unix socket in a folder only you can open.

The interesting part was the race that had broken twice. While the last
window closes, the old node still holds the name `guiltty@127.0.0.1`,
and a node started with `-name` then can't start. The fix moved the name
out of the boot: the release starts without distribution, and
`Guiltty.Distribution` takes the name once it's free. That needed epmd,
which a node only starts by itself when named at boot; tried on a
private epmd port first (`econnrefused`), so guiltty starts it. The
Launcher is the last child, so it closes first when guiltty stops, and
until then answers "shutting down" so the client asks again.

On a release, through a link like the installed one: cold launch 0.71 s
to the window (was 1.33), warm 85 ms (was ~0.9 s). 24 launches right
after closing the window: 24 windows. The command itself returns in
4 ms when guiltty runs.

A small surprise in the tests: a line over the socket's 4 KB limit gets
the connection closed before the error can be sent. Fine for a hostile
client; but the C client would then have read it as "shutting down" and
retried for 5 s, so it now leaves out any display value over 1 KB.

### Later
- A systemd user service, server mode (no window at boot, stay running).
- Turning distribution off entirely (only `stop` and `remote` use it).

## 2026-10-31 — v0.15.0, continued: server mode and the service

_Draft: agent, awaiting user_

You asked for the rest of the Emacs model: start guiltty first, then
use the client. Server mode is small: `GUILTTY_SERVER=1` leaves out the
boot window, and Lifeline doesn't stop when the last desk ends.
`./install.sh --service` writes a systemd user unit for it (checked with
`systemd-analyze verify`), stops and restarts it around updates, and
removes it on uninstall.

Tested on a release run the way systemd runs it (foreground, no
DISPLAY): no window at boot, a window from the client in 15 ms, still
running after the last window closed, warm again after, and SIGTERM
gives a clean exit 0, so systemd won't restart it.

Testing it found a real gap: windows get their display from the
request, but the shells in their tabs only had the node's environment,
and a service started before the desktop has no DISPLAY. `xdg-open` from
a tab would have failed. A desk now passes its window's display
variables to its tabs' shells.

Two more for the service, after asking what wouldn't work with it. Tab
shells inherited systemd's environment, whose PATH is the system's only:
on openSUSE `~/.local/bin` comes from `/etc/profile`, read by login
shells only, so `guiltty` itself wasn't found in a tab. Server mode now
starts shells as login shells, the `login(1)` way, with a dash in front
of the name (`-zsh`); checked that openSUSE's `/etc/zprofile` sources
`/etc/profile`, so zsh gets it too. And the client now sends its folder
(`getcwd`, not `$PWD`), so a new window's first tab starts where you ran
`guiltty`, in both modes.

Then taken back out: server mode, `install.sh --service` and the login
shells. Weighing it plainly, the service saves about 0.6 s on the first
window after login, and costs a different environment in every tab:
systemd's, not your session's. Each gap could be patched (the display,
login files), but every patch is something a user would have to debug
when a tab behaves unlike any other terminal's. You'd rather pay 0.7 s
once and have shells that behave like everyone else's. Chapter 23 keeps
the reasoning under "Why there's no service". Kept from that work: the
first tab starts in the folder you ran `guiltty` in, and a window's
display reaches its tabs' shells.

## 2026-10-31 — A tab's PATH

_Draft: agent, awaiting user_

Benchmarking the warm launch from inside guiltty hung: hyperfine waited
for a window that never came. The socket answered, the log showed no
request, and running `guiltty` by hand in that tab printed Mix's usage
text. The tab's PATH started with the release's own folders, which
`erlexec` puts in front when the VM starts, and every shell inherited
them, so `guiltty` meant the release's start script. Until v0.15.0 that
script *was* the launcher, which is why nobody noticed. Shells now get
PATH without those two leading folders. And `time_to_window.sh` prints
what the command said when no window comes, so the next failure of this
kind explains itself.

## 2026-10-31 — Checking what the docs claim

_Draft: agent, awaiting user_

**Tried.** Went through the README, AGENTS.md, the CHANGELOG and the book
looking for anything a reader could call out as untrue. The first one
was the intro itself: "Elixir, with a little C". Counting lines said
otherwise: about 6,500 lines of Elixir and 5,600 of C (plus 320 of
shaders). The renderer alone is 4,500. "A little C" stopped being true
somewhere around fonts and the second GPU backend.

**Broke.** Nothing in the code, but several sentences said more than was
measured: Vulkan "pixel for pixel" (true for one recorded session, and
the test allows 1 in 1000), windows "completely independent" (they share
one BEAM, so a NIF crash takes them all), a config that "can't crash
anything" (it can call `System.halt/0`), Fira Code ligatures (never
tried), "complete" install commands for four distributions (one tried),
"any desktop has OpenGL 3.3", a client of "about 200 lines" (245) that
"starts in a millisecond" (never measured alone).

**Clicked.** Saying where something was measured costs a few words and
makes the number worth more, not less. The README now says up front
what guiltty has been tried on and that it's slow at heavy output: a
critic can't "discover" what the first paragraph already admits.

## 2026-10-31 — Older Elixir and Erlang

_Draft: agent, awaiting user_

**Tried.** A friend couldn't install guiltty: `mix.exs` asked for Elixir
1.20, and he has 1.18 or 1.19 on Erlang/OTP 26. Nothing in guiltty
needed 1.20; it was just the version it was written on. So asdf put
Erlang 26 and 28 and Elixir 1.18 and 1.19 next to the usual ones, and the
whole suite ran in a copy of the project on each pair. Everything
compiled without a warning.

**Broke.** Two tests, on OTP 26. One was real: a line too long for the
socket comes out of OTP 26's `gen_tcp` in 1,460-byte pieces instead of
as `:emsgsize`, so the Launcher waited 2 s and said "request incomplete".
It never read more than it should, but it now says "line too long" at
once. The other was the test's fault: the flood test waited for
`FLOOD-DONE`, which the shell had already echoed as part of the command.
It had been racing the echo all along, and a slower run finally lost.

**Clicked.** "Requires 1.20" was a claim like the ones fixed this
morning: what was true was "written on 1.20". The floor is now Elixir 1.18
on OTP 26, tested, and the book says how to test it again.

## 2026-11-01 — v0.16.0, tab comforts

_Draft: agent, awaiting user_

**Tried.** Six small things, picked because each one leans on something
guiltty already had: asking before closing a busy tab (the foreground
job that broadcast already checks), a dot or a bell on tabs with news
(BEL, and the Screen knowing whether anyone views it), moving and
renaming tabs (Tabs' list, search's text input), clearing the
scrollback (`ESC [ 3 J`'s code), and `GUILTTY_RENDERER`. No C, no
protocol change: the marks are characters in the tab titles.

**Broke.** Twice. First, nothing was ever marked. `quiet_until`
started at 0, and the BEAM's monotonic clock was around -576 billion
ms, so "now >= 0" was never true. Monotonic time is only for
differences. Second, on paper: every resize would have lit up every tab,
because every shell redraws its prompt on SIGWINCH. Output in the first
second after a resize doesn't count now.

**Clicked.** "Is this tab busy?" was already answered by the kernel:
the shell leads its own process group, so anything else in the
foreground is a job it started. On openSUSE that job's name for vim is
`vim-nox11`, the real file behind the link.

### Later

- Ask before closing the *window* when a tab is busy. The window manager
  closes it and the renderer exits, so there's no window left to ask in;
  it would need the renderer to catch the close request first.
- An environment panel (Ctrl+Shift+E, like the cheatsheet, with a search
  line): what the tab's foreground program started with, from
  `/proc/<pid>/environ`. A shell's own `export`s never show up there.
- Shell integration (OSC 133): jump between prompts, copy the last
  command's output.
- Keep names and marks when Tabs restarts (today a crashed Tabs takes its
  sessions back, but not their names).

Later the same day: updating from inside guiltty stopped halfway. The
script stops guiltty, which closes the tab it runs in, and the kernel's
SIGHUP took the script down before the swap. Lucky it was before: one
line later, the old release was already deleted and the new one not yet
in place. Now the script checks whether guiltty's VM is among its
ancestors; if so, it ignores SIGHUP, writes to a log and reopens guiltty
at the end. And the swap is two renames, so a guiltty is always
installed. Tested inside a guiltty on a private X display.

## 2026-11-01 — Tab styles

_Draft: agent, awaiting user_

**Tried.** Four more ways to draw the tab bar (powerline, rounded,
minimal, separators), flat staying the default, and five tab colors in
the theme. The bar is just row 0 of the renderer's cells, so a style is
characters and colors chosen in one C function; no shader changed.
Unset colors are derived from the theme per style, so switching themes
still recolors everything.

**Broke.** Nothing on screen, but on paper twice. Putting the new bytes
in OPTIONS would have changed SETUP's layout and made every recorded
session unreadable; a separate TAB_STYLE message leaves them valid. And
the powerline arrows live in the private use area, where guiltty widens
Nerd Font icons followed by a space: an arrow would have stretched over
two cells. Glyphs guiltty draws itself are now never widened.

**Clicked.** Drawing the arrows per pixel, by distance to the edge,
gave anti-aliased slopes and a flat side that fills its column, so they
meet the next block exactly, in the tab bar and in powerline prompts.
Vulkan and OpenGL agreed on every style to the pixel.

## 2026-11-02 — Why `cat` is slow, and a second NIF

_Draft: agent, awaiting user_

**Tried.** A 1.1 GB log (colors, accents, ✓, 漢字, 🚀 on most lines)
`cat`-ed into three terminals: 11 s, 17 s, and guiltty 4 min 36 s,
about 4 MB/s, exactly the ceiling chapter 22 measured. `cat` itself
used 3% of a CPU: the PTY backpressure works, guiltty is just reading
slowly.

**Broke.** The guess was the parser; the profile said otherwise. The
parser alone ran at 57 MB/s; parser and grid together at 3.3 MB/s. A
quarter of the time was `String.graphemes/1`, then interning and width
lookups, one character at a time. The ASCII fast path existed, but only
for a run that is ASCII from end to end, and one `ü` sends the whole
line down the slow road.

**Clicked.** You decided guiltty is Elixir *and* C, so a second NIF was
allowed. The trick that keeps it small: two codepoints whose grapheme
break property is "Other" always break apart (UAX #29, GB999). So C
doesn't segment anything; it turns runs of "Other" codepoints into cells
and hands everything that might join back to Elixir, cut where a break
is certain. Measured alone: 108 MB/s, against 23 MB/s for the Elixir
path. A test feeds it every codepoint there is, each between two
letters, and checks it agrees with `String.graphemes/1` and
`Unicode.width/1`. The table generator's first output called 가 wide
instead of joining: `Regex.run` drops a trailing optional group that
didn't match, so every single-codepoint line of the Unicode file was
skipped. The test would have caught it; the spot check did first.

**Then wired in.** Grid sends non-ASCII text through the NIF and writes
its cells a row at a time, wrapping a wide character whole. A property
test prints random text both ways, into narrow grids, at random columns,
in insert mode, in several prints, and wants identical grids; it caught
a planted wrap bug. The log stream: 3.8 to 7.6 MB/s in a real window.
Twice, not five times: now no single thing dominates the profile.

You asked whether this needs OTP 29. It shouldn't, so the suite ran on
OTP 26, and it failed: one codepoint, U+11A3A, joined the next letter in
Unicode 15.0 and not since. The table now takes the union of the four
Unicode versions OTP 26 to 29 use. Both pass.

### Later

- A libFuzzer target for the text NIF (random bytes, checked against
  the same equivalence), with the renderer's.
- The NIF allocates 14 bytes of scratch per input byte on every call;
  a fixed buffer, flushed when full, would make that constant.

## 2026-11-02 — The small things, and a profiler that fibs

_Draft: agent, awaiting user_

**Tried.** The real-window test came back: the 1.1 GB log in 1 min 46 s,
down from 4 min 36 s. Then four small things the profiles pointed at:
the parser's text runs found in C, the ASCII check and ASCII cells in
C, and a cell's attrs read with a binary match.

**Broke.** Moving `text_run` into C made the parser *slower*, 55 to
44 MB/s: it was now a NIF call at every step, even when the next byte
was ESC and the answer was 0. Checking for a control byte in Elixir
first, and calling C only when text starts, made it 63 MB/s.

**Clicked.** The gains were smaller than promised: full-screen redraws
+55%, scrolling +10%, the colored stream not at all, though `attrs_at`
had been "16%" of it. `tprof` times every call, and that timing costs
about what a small function costs, so a function called a million times
looks several times bigger than it is. And the desktop is noisy: the
same code measured 3.9 and 4.7 MB/s a minute apart. Best of 15, old and
new code taking turns, was the only way to get numbers worth writing
down. Colored text's real cost is every short colored word rebuilding
its whole row; that's the batch path's next job.

## 2026-11-05 — Broadcast's honest limits

_Draft: agent, awaiting user_

**Tried.** Three things about broadcast that felt like bugs. zsh's
autosuggestions didn't carry over to the other tabs; neither did ↑
through history; and once, typing reached only the tab I was looking at.
We weighed copying the completed line to the other tabs, sending the
command on Enter, and a key that sends the selection. Each one needs
guiltty to know where a remote shell's command line starts, and only the
shell knows that.

**Broke.** Nothing in the code, but the ideas did. Every key *was*
reaching every tab. A suggestion, a completion or a history entry is
written by each server's own shell, from its own history and files.
Same keys in, different lines out. tmux and ClusterSSH have the same
limit. So the book now says it plainly (chapter 18, "Known issues"), and
the plans went to the bin rather than to "Later".

**Clicked.** For the third one, reading the code found no path that
reaches the active tab and skips the rest. The likely suspect is a
*frozen* ssh: still running, so the guard is happy, but its connection
is dead, and keys sit in its buffers. `ServerAliveInterval` turns a
frozen ssh into an exited one, which the guard does catch. Along the
way, one real bug: a config error outranked "⚠ broadcast paused" in the
bar, so a paused group could look like a broken one. Now the warning
wins. Fixed in v0.17.1. The original "stops working" isn't reproduced
yet.

## 2026-11-05 — v0.18: pictures in a grid of characters

_Draft: agent, awaiting user_

**Tried.** yazi shows image previews, and in guiltty it showed nothing.
The first thing was to watch it: run yazi on a pseudoterminal, play the
terminal, and record what it writes. It asks four questions at startup
(who are you, can you draw Kitty graphics, how big is a cell, and DA1
last), and when the answers say yes, it sends each picture as base64
chunks in `ESC _ G` strings, placed with the cursor and deleted with
`a=d,d=A`. That recording became the test fixture, and the plan: the
cell size in pixels first (RESIZE carries it now, the kernel's
`ws_xpixel` too), then the parser keeping APC strings, then
`Guiltty.Graphics` holding images and placements as plain terms, then
three new port messages, libpng in the renderer, and an image pass in
both backends.

**Broke.** My recorder answered yazi's questions in the wrong order, and
yazi decided there were no graphics: it stops listening at DA1's answer,
so anything after it is lost. A real terminal answers in order; mine
didn't. I also built sixel support halfway, until the call was to drop
it: every program that draws images prefers Kitty graphics, and one
protocol is half the code to review and to trust. And a test of mine
expected an image two rows above the screen to show; it was one row
tall, so correctly it didn't.

**Clicked.** Images scroll for free. A placement stores its line as
"row plus how far the screen had scrolled", so a line feed only bumps a
counter, and only while some image is placed. And deciding *where* in
pixels happens in the renderer, every frame, from cells: zoom in and the
picture moves and grows with the text. The first screenshot of yazi in
guiltty, taken by recording the port messages of a headless run and
replaying them, showed the preview right where yazi put it.

## 2026-11-05 — v0.18.1: kitten icat, and reading the spec too strictly

_Draft: agent, awaiting user_

**Tried.** yazi showed pictures, `kitten icat` showed nothing, not even
an error. Recording it with `script` inside a headless guiltty showed
why it was quiet: it asks which way it may send an image (in the escape
sequence, a temp file, shared memory), gets yes only for the first, and
sends the pixels inline with `q=2`, "tell me nothing".

**Broke.** It repeats `a=T,q=2` on every chunk. The spec says later
chunks carry only `m=`, so guiltty read each chunk as a new image and
threw the previous ones away; the last piece alone wasn't valid zlib,
and `q=2` swallowed the error. Kitty, the reference, accepts it.

**Clicked.** When the protocol's author's own client and own terminal
agree on something the spec doesn't say, that's the protocol. Now a
chunk goes on the transfer in progress unless it names another action
or another image. A 240 KB recording of icat on a noisy JPEG is the
test: the smallest picture icat splits into chunks.

## 2026-11-06 — v0.19: split panes, and a tab that's no longer a session

_Draft: agent, awaiting user_

**Tried.** Several shells in one tab. The plan was decided up front: a
pane is a whole session, unchanged; a tab becomes a layout of them (a
tree, `Guiltty.Layout`, pure functions with a property test that every
cell is a pane's or a separator's); and the renderer keeps drawing one
grid, because the Window stitches the panes together in Elixir
(`Guiltty.Window.Compose`). Keys from Ghostty and Terminator:
Ctrl+Shift+O and E to split, Ctrl+Shift+arrows to move around. Broadcast
joins a whole tab, so four ssh panes take the same typing side by side.

**Broke.** The first draft of the stitching read a pane's rows before
its first update had come, and crashed every window on startup. And a
bench run said everything got 30% slower. It hadn't: the commit before
the change, built in a copy and run right after, gave the same numbers.
The machine was slower that afternoon. Comparing against the book's old
figures, not against the old code, would have sent us chasing nothing.

**Clicked.** Making a tab's id the id of its first session meant a tab
of one pane looks exactly like a tab used to, so every old caller and
test kept working while everything under it changed. And clusters: each
pane numbers its multi-codepoint characters from the same first id, so
two panes' emoji would collide in the renderer's one table. Renumbering
them window-wide, and only in panes that have any, kept the one-pane
case free.

## 2026-11-06 — v0.19.1: keys for every layout, borders with a look

_Draft: agent, awaiting user_

**Tried.** Two reports from using v0.19. Ctrl+Alt+arrows, the keys for
moving between panes, never reached guiltty: XFCE switches workspaces
with them, and moves windows with Ctrl+Shift+Alt+arrows, so both pane
keys moved to Ctrl+Shift and Alt+Shift. And on a Latin American keyboard
the cheatsheet key couldn't be pressed at all.

**Broke.** The second one is how key bindings work: a punctuation key is
named by what it types *without* Shift, in your layout (SDL's keycode).
On LatAm `/` is Shift+7 and `=` is Shift+0, so `ctrl+shift+/` and
`ctrl+=` match no key there. Reading the layout file in
/usr/share/X11/xkb/symbols/latam showed it, and showed one more gap: the
+ key, which LatAm has on its own, couldn't be named, because + joins
the parts of a key name.

**Clicked.** Letters are the same on every layout, so the cheatsheet got
Ctrl+Shift+H (help); `plus` names the + key, so zoom in works as "Ctrl
and +" on both. The pane border got a look of its own (solid, dashed,
double or none; thin or thick) and two theme colors, the same way the
tab bar's colors work: unset, derived. Thick is box drawing's heavy
line: twice the thin one, 2 pixels at 16 px on a normal screen.

### Later

- Once, nvim-tree (NvChad) showed its folder rows without the arrow and
  folder icon, the names shifted about four cells left, in a half-screen
  window. Not reproduced since, neither by hand nor headless with the
  same config, font and renderer; yazi, Emacs Treemacs and nvim-tree all
  draw the same Nerd Font icons fine. Suspect: a redraw nvim made after a
  resize or zoom. If it comes back: `GUILTTY_RECORD=/tmp/nvim.msgs
  guiltty`, reproduce, replay the file.

## 2026-11-08 — v0.20.0, step 1: measuring before fixing

_Draft: agent, awaiting user_

**Tried.** The plan for v0.20.0 is to make guiltty a terminal you can rely
on every day, so the first step was finding out how far it is from one.
There's no certificate for "OSC compliant", so "done" became: keep every
promise `TERM=xterm-256color` makes, behave like xterm where it matters, and
write the results down with the failures explained. A test now holds one
case per sequence, and accounts for every capability in the terminfo entry.
esctest2 and ucs-detect run inside a real session with no window: the suite
is the session's "shell", and the real Parser and Screen answer it.

**Broke.** `OSC` turned out to mean only the title: 0 and 2 work, and
everything else is dropped. Custom tab stops never worked, and neither did
back tab, both of which the terminfo entry promises. C1 controls sent as
UTF-8 print as text. Twice the bug was in the harness: the summary took the
first failed test for the totals, and `mgc` passed "by accident", because
clearing margins nobody can set does nothing. Xvfb turned out not to be
installed, so xterm's own numbers are still missing.

**Clicked.** esctest said 412 failures, which looks terrible, but 361 of them
are timeouts: it reads the screen through a checksum guiltty doesn't answer,
so it never finds out whether the rest was right. Implementing that one
report will tell us more than anything else could. The test that fails when a
known gap starts working is a nice trick too: the list can't go stale.

### Later

- ucs-detect scores wide characters at 31.5%, and VS-15 at 0%: worth
  finding out how much is guiltty and how much is glibc's width table.
  (Found out, below: it's glibc's table, on purpose.)

## 2026-11-08 — v0.20.0: everything else in one go

_Draft: agent, awaiting user_

**Tried.** Every slice at once, since you'd rather test it all together: C1
controls, DCS, reports, tab stops, margins, rectangles, selective erase, character
sets, colors, the clipboard, links, prompts, focus, synchronized output, Alt and
Ctrl, the Kitty keyboard protocol, a memory limit per tab, and reflow. esctest went
from 112 to 449 passing. Every one of the 79 left has a reason, listed in chapter 10.

**Broke.** Quite a lot, usefully. The reflow property test found that making a
window shorter had always thrown away rows, which no one had noticed. Reading SGR
closely found that an underline color turned on blink and bold. Reading the keymap
found that Alt never worked as Meta, so Alt+B typed a b. The safety property made
me look again at XTGETTCAP, which echoed back whatever it was asked: an answer
arrives as if you typed it, so that had to go. The first C1 check made the parser
10 to 19% slower, by compiling a search pattern per run of text. Moving the check
into the C scanner, which already looks at every byte, made it free. And the grid's
16 attribute bits ran out, with the renderer using the top three for itself, so it
now masks them as a row arrives.

**Clicked.** One bit paid three times: "this row wrapped" is what reflow needs,
what xterm's reverse wrap needs, and it costs one rewrite per wrap. Pure functions
paid off again: all of this was tested without a window, and esctest ran against a
real session with no window at all. ucs-detect's low scores turned out to be
guiltty agreeing with glibc rather than with ucs-detect's newer table, which is what
programs use to lay out text, so chasing the score would have made things worse.

**Later the same day.** First real test, in a real window: dragging it wider and
narrower stacked up copies of the prompt. Reflow split the full-width prompt row in
two, and zsh, redrawing on SIGWINCH, moved up the one row it knew about. The tests
had only ever resized bash with a short prompt. Reproduced with a real zsh and a
prompt filled to the edge; now the prompt's rows aren't rewrapped while the shell is
at its prompt, which `Pty.busy` already knew.

**And again.** Still broken when dragging the edge sideways, because the test waited
600 ms between sizes and a drag doesn't. zsh printed at a width already gone. The
shell now hears the size once it has settled, and the grid remembers the prompt's
rows through a drag. It only reproduced with a prompt that takes time to build, as
powerlevel10k's does, so the test's prompt now does too. The same round found that a
new test was opening real links in the real browser: it now sends them down a drain.

**vttest, the next day.** Its first screens looked broken, with the bottom row shifted
and running off the frame. That turned out to be my advice: I'd said "at least 80
columns", and vttest needs exactly 80. Driving it from a script and reading the
screens found one real gap (DECREQTPARM) and one small one (ISO Latin-1 as a
character set). The rest was right, which after esctest is what you'd hope, but it's
good to see it the way a person would.

**Right click, and the old versions.** Right click with text selected now copies it
and pastes it at the prompt. Writing its test showed the helper from the link test was
wrong: it left the real renderer running behind a swapped port, whose next message
crashed the Window. The suite passed anyway, because the crash came after the checks.
It now stops the renderer from inside the Window. Elixir 1.18.4 on OTP 26 passed, apart
from one race in a test: vim's redraw after a resize can wipe the answer it's waiting for.

**tmux.** Its feature list said `margins,rectfill`: reporting a VT520 means tmux now
draws with code only test suites had run. It holds up: panes side by side, floods,
clears, resizes, the mouse, the clipboard, focus, copy mode, detach, vim in a pane.
htop and mc too.

### Later

- Kitty keyboard flags 4 (alternate keys) and 16 (text as codepoints).
- Styled and colored underlines (`4:3`, `58`): styles draw as one line, and the
  color is read and dropped; a cell has no room for it.
- Colors for bold and the like (OSC 5), ISO protected areas (ESC V).
- Copy a command's output with OSC 133's C and D marks.
- A fairer xterm baseline: this openSUSE build's checksums match none of esctest's
  settings, so its numbers aren't a score.
- Styling a window's padding with a program's default background (OSC 11).

## 2026-11-09 — The AI key

_Draft: agent, awaiting user_

**Tried.** A key that opens an AI tool. The first idea was a prompt built into
guiltty, which would have meant an HTTP client, a chat screen, and API keys to look
after. Then it was clear a pane already runs any program, so the feature is a key and
a setting, and it works with whatever tool you like.

**Broke.** A tool that's starting up can't take a paste yet, and doesn't say whether
it understands bracketed paste. Pasting too soon would put a line break where Enter
goes, and that would send a half-finished question. So the text waits for the mode, and
loses its line breaks if the mode never comes.

**Clicked.** The rule that decides the design is what it doesn't do: nothing on your
screen goes to an AI unless you select it. The key started as a joke, Ctrl+Shift+A+I,
built as a sequence, A then I. It worked, and made every Ctrl+Shift+A wait 1.5 seconds
to find out if an I was coming. So it's Ctrl+Shift+A now, and the sequences went with it.

## 2026-11-09 — Clickable URLs (v0.22.0)

_Draft: agent, awaiting user_

**Tried.** `mix phx.server` printed `http://localhost:4000` and Ctrl+click did
nothing. guiltty only opened links a program had marked with OSC 8, and almost
nothing marks its links. Alacritty and Ghostty solve this the same way: run a pattern
over the text under the pointer. Hold Ctrl and the URL is underlined; click and it
opens. guiltty does that now. It's all Elixir, and the renderer and its protocol
don't change: `OPEN_URL` was already there, and so was the underline bit.

**Broke.** The first test said the URL started a column later than it did. I'd
miscounted the columns in my own test. The code was right. The regex also cut itself
short: `~r{...}` ends at the first `}`, and the pattern lists `{|}` as characters a
URL can't hold. It uses `~r'...'` now.

**Clicked.** Nothing about the URL is stored. The pointer's position is the only
state; every update looks again at whatever text is there, so output that scrolls
or redraws under the pointer can't leave a wrong underline behind. A URL that wraps
is found because a row already knows it wrapped (the bit reflow added in 0.20.0), and
a wide character before the URL stays right because cells are matched by byte
offset, not by column.

### Later

- Show the underline as soon as Ctrl goes down, not on the next mouse move (the
  renderer reports the mouse only when it moves; Ghostty also watches the modifiers).
- A hand pointer over a link (`SDL_SetCursor`; a protocol message).
- Alacritty's keyboard hints (Ctrl+Shift+O labels every URL on screen).
- More schemes (`ssh:`, `git://`, `magnet:`) once there's a safe way to hand them to
  the desktop.

## 2026-11-09 — Select all, and the AI key moves (v0.22.1)

_Draft: agent, awaiting user_

**Tried.** Ctrl+Shift+A is Select All in every editor, so the AI key gave it up
and moved to Ctrl+Shift+Space. Key names had no way to say "space" (a key name is
split on `+`, and every single character is its own key, but not the space), so
`space` joined `plus` as a named key. Select all builds the same selection a drag
would, from the oldest row of scrollback down to the last row with text, and then
does what letting go of the mouse does: the primary selection, as `copy_on_select`
says. Both paths now share one function for that.

**Broke.** Elixir wasn't on the machine when the change was written (the switch to
asdf was half done), so the code waited for its first run. When it came, everything
passed on the first try. Two test expectations had been wrong before that, caught by
re-reading them, not by running them: the row arithmetic with `scrollback: 4`, and a
helper that joins rows with `\r\n` where the selection gives `\n`.

**Clicked.** The end of "all" isn't the bottom of the screen. A shell leaves empty
rows under its prompt, and taking them puts blank lines at the end of every paste,
so the selection stops at the last row with text.

## 2026-11-10 — The laptop AI key, and more themes (v0.22.2)

_Draft: agent, awaiting user_

**Tried.** A friend pointed out that new laptops come with an AI key of their
own, so it should open guiltty's AI pane too. The key turns out to be a trick:
no key code existed for it, so the keyboard presses three old keys at once,
Left Shift, Left Super and F23. Almost no keyboard has an F23, so nothing else
sends that chord. guiltty's key names knew neither Super nor anything past F12,
so the parser gained `super` and F13 to F24, and `"super+shift+f23"` joined the
default `ai` list. The cheatsheet shows it as "AI key", not as a chord nobody
would recognize.

**Broke.** Nothing in the code. F13 to F24 aren't numbered after F12 in SDL
(they follow USB's order), so they need their own starting point. Once Super
is a modifier that bindings check, Super+Ctrl+Shift+T stops opening a tab,
which is the right behavior, but it is a change. One run of the suite had a
failure that the next two runs didn't repeat, and its name wasn't captured.

**Clicked.** The renderer already sent every modifier bit, Super included, so
no C changed: the key reached Elixir all along, and only the names were missing.

**Themes.** Five more joined the five built in: Nord, Tokyo Night, One Dark,
Catppuccin Latte (the first light one, to see that the tab bar holds up when
the background is the bright side; it does, because its colors are mixed from
the theme's own text and background) and one of guiltty's own. That one starts
from the icon: its near-black, its lavender and its light gray. The lavender
became magenta, the cursor, the tab accent and the focused pane's border, and
the other hues were softened to sit beside it. Until now, a named theme could
only give the 16 colors; now one can also set its tab and border colors, and
a config's own colors still win.

Then `guiltty` became the default, taking over from Tomorrow Night, which
stays as a named theme. Two tests had quietly assumed that the default left
the tab and border colors to the renderer. They now say what the default
sets. The example config starts on `guiltty` too: Ctrl+, creates your config
from it, and opening the config shouldn't change how the window looks.

## 2026-11-10 — The password lock (v0.23.0)

_Draft: agent, awaiting user_

**Tried.** Ghostty shows a little lock where you type a sudo password, so you
know the terminal is listening even though nothing appears. guiltty wanted the
same. The surprise is that nobody ever tells the terminal "this is a password".
It has to work it out from the line discipline's settings: a program reading a
secret turns `ECHO` off and leaves `ICANON` (line editing) on. Full-screen
programs, and readline at bash's own prompt, turn both off, so that one pair of
flags tells them apart. A single `tcgetattr` on the master reads it, and the
`Pty` asks after every batch of output and every keypress. Only a change
travels on: Screen, Window, then one spare bit in the cursor byte of ROWS
(protocol 14), and the renderer draws a padlock over the cursor's cell for
that frame.

Showing a `*` per character was the other idea. It was dropped because the
terminal can't see the kernel's line buffer: backspace, Ctrl+U and Ctrl+W would
make the stars lie. sudo can already do it properly, with `Defaults pwfeedback`.

**Broke.** The first screenshot of the lock came out empty: the test grid was
two rows, and the renderer's window was three, so it dropped the update as
"meant for an old size". Nothing was wrong with the lock; the test had asked
for a window size the renderer couldn't make.

**Clicked.** You ask the *master* for its settings and the kernel answers with
the *slave's*, the ones sudo set: for a PTY master, `tty_mode_ioctl()` looks
at the other end. A test proves it rather than trusting the comment: after
`stty -echo` the answer is `:secret`, and the typed `hunter2` never comes back
out of the master. The lock is a sprite like the box lines, and it needed a
character to be looked up by, so it borrows U+10FFFF, the last codepoint
there is, which text never uses.

## 2026-11-10 — A purple version (v0.23.2)

_Draft: agent, awaiting user_

**Tried.** `guiltty version` printed plain text, while the logo writes "guil"
in white and "tty" in purple. The answer doesn't come from Elixir or the C
client: the client hands `version` to the release's start script, which echoes
it. That script sources `env.sh` first, so `env.sh` answers `version` itself
and exits before the script's own plain answer.

**Clicked.** A colour belongs on a terminal and nowhere else. `[ -t 1 ]` asks
whether standard output is one, so `guiltty version | cut -d' ' -f2` still gets
a clean number, and `NO_COLOR` turns it off for anyone who'd rather not.

## 2026-11-10 — A v in the version (v0.23.3)

_Draft: agent, awaiting user_

**Broke.** `guiltty version` said `guiltty 0.23.2`, while every tag and commit
says `v0.23.2`. The release only knows the bare number (`RELEASE_VSN`, from
`mix.exs`), so the "v" is added where `env.sh` prints it, in both the purple
and the plain answer, so a pipe and a terminal agree.

## 2026-11-11 — Copy the last output (v0.24.0)

_Draft: agent, awaiting user_

**Tried.** Two things from the "Later" lists, both about not losing work.
Ctrl+Shift+G copies the last command's output. guiltty already used the
shell's OSC 133 A marks to jump between prompts; now C ("Enter was pressed")
and D ("it ended") give each command's output a first and last row. The other
one, asking before the close button closes a window with a busy tab (a new
CLOSE message, protocol 15), was built and then rolled back: it didn't feel
right in use, so the close button still closes at once and the protocol stays
at 14.

**Clicked.** Output marks are row numbers like everything else in the
scrollback, so reflow and old output that scrolls away were already handled
the way they are for prompts.

**Later the same day.** A rewind (scrub a tab back through time) was
weighed and dropped: even with snapshots that share unchanged rows, a busy
full-screen tab would fill any memory budget in a minute. A list of
smaller things went in instead, and three came out once measured:

- Copies join rows where a line only wrapped, so Ctrl+Shift+G gives a
  long compiler error back as one line. One existing test had pinned the
  old newline; it now checks the copy is the same at any width.
- Ctrl+Shift+G guesses when the shell marks only prompts, and says it's a
  guess.
- A Keeper process per desk holds the tab layout in an ETS table with an
  heir, so a crashed Tabs comes back with its splits, names and locks. The
  first try crashed on the `ETS-TRANSFER` message that arrives with the
  table: Tabs had no clause for it.
- ✓ and ✗ on background tabs, from OSC 133 D's exit status.
- Ctrl+Shift+J, link hints. Ctrl+Shift+O was taken (split right), so J,
  for jump. The first test expected two links and found four: echoing a
  URL prints it twice, once on the command line.
- Idle Screen and Parser processes hibernate after 5 s: 161 KB to 39 KB
  and 278 KB to 1 KB of heap on a tab that had printed 300,000 lines.
- A watchdog on `:erlang.system_monitor/2`.

What measuring removed: `fullsweep_after` (no dead binaries piling up),
`off_heap` message queues (backpressure keeps every queue at one chunk),
and a faster scratch buffer in the text NIF (the whole NIF is 8% of the
non-ASCII path; the buffer could save 1 to 2% at most). "Only redraw dirty
rows" in an old Later list turned out to be done already, in both backends.

After the bonfire, protocol 15: ATTENTION (`SDL_FlashWindow` until the
window is focused, after a command of `attention_after` seconds or more)
and POINTER (a hand over a link). On the offscreen driver used by the
tests, `SDL_FlashWindow` isn't supported; the renderer logs it and goes on.
The renderers' replay under ASan shows a 128-byte leak from an unknown
module, but the seed from before the change shows the same leak, so it
comes from the driver, not this.

Then a way to look inside: the release now carries `runtime_tools`,
loaded, never started. Observer, run from any Erlang with `-hidden`,
attached to the installed v0.24.0 and its System tab crashed at once:
Observer gathers its data by calling `observer_backend` on the node it
shows, and that node didn't have it. Against a plain node that has it,
the same command opens and stays up. Dev-only Observer was considered and
dropped: the guiltty worth inspecting is the one running all day.

### Later

- Hints for OSC 8 links, not only URLs in plain text.
- Two-line prompts still fool the guess in Ctrl+Shift+G; a B mark (end of
  prompt) would fix it for shells that send B.

## 2026-11-12 — Three laptops, no guiltty: a precompiled release

_Draft: agent, awaiting user_

The laptop was reinstalled three times today, with Fedora, Ubuntu and
Arch, and get.sh got guiltty onto none of them. Looking back, the
script was never the real problem. Building guiltty needs GCC 15, SDL3
and Elixir 1.18, and Ubuntu 24.04 ships none of the three. The README
already admitted that the full build had only been tried on openSUSE.

So the answer is to stop building on the user's machine. `make dist`
builds the release once, in a Debian 12 container, and packs it as a
10 MB tarball. Debian 12 because glibc only runs programs built for the
same glibc or an older one: build on an old one and every newer system
can run the result. Clang 20 from apt.llvm.org for C23, and SDL3 built
from source and linked in statically, so Ubuntu's missing SDL3 package
doesn't matter.

The first tarball passed on Ubuntu, Fedora and Arch and failed on
openSUSE, the one distribution guiltty had always worked on. hexpm's
prebuilt Erlang links ncurses' libtinfo dynamically, and openSUSE's
libtinfo has no symbol versions: `undefined symbol: strfnames, version
NCURSES6_TINFO_5.0.19991023`. Fedora's only printed a warning. The fix
was to build Erlang in the container with libtinfo linked in statically
(delete the `.so` development link, and the linker has only the `.a`
left). That made the tarball 29 MB, of which 56 MB unpacked was
beam.smp's debug symbols. Stripped, it's back to 10 MB.

Now dist/build.sh reads every binary's NEEDED list and fails the build
if anything turns up beyond libc, libm, zlib, the C++ runtime and the
desktop libraries. The tarball then ran in fresh containers of all five
distributions: ERTS started, both NIFs loaded, and both renderers drew
the replay fixture on Mesa's software drivers. Debian 12 was the
exception for Vulkan headless, because its lavapipe has no headless
surface.

Next: one install.sh that downloads this tarball (get.sh goes away), and
a GitHub Actions workflow that runs `make dist` when a tag is pushed.

Later the same day, the rest. get.sh is gone. One install.sh decides
what to do from where it finds itself: piped from curl, it downloads
the tarball; next to an unpacked `release/`, it installs that; in a git
checkout, it builds. A tarball install first runs `ldd` over the
renderers and the VM, turns every `not found` into the distribution's
package name, and asks before running the `sudo` command.

The tests were bare containers of the five distributions, with install.sh
run from the tarball, piped from a file, with a damaged download, with
no terminal, and in a checkout with no tools. Two real bugs turned up.
openSUSE's minimal image has no awk, so the library check printed
nothing and the install went ahead without the libraries. It's plain
bash now, and an ldd that fails stops the script. And on Arch, my test
setup ran `pacman -Sy` and got a half-upgraded system whose pacman
couldn't load its new OpenSSL. install.sh had the same `pacman -S` in
it, and that may well be the "package conflicts" from this morning's
Arch install. It's `pacman -Syu` now.

The tarball also carries its neighbours' licenses now (Erlang, Elixir,
SDL3, ncurses, telemetry), since it ships their code. A GitHub Actions
workflow builds it when a tag is pushed, runs the five-distribution
check, and publishes the release with the CHANGELOG section as its notes.
That workflow is the one piece no one has run yet: it only runs on
GitHub.

### Later

- Cache the Docker layers in the release workflow: every tag rebuilds
  Erlang and SDL from scratch, about ten minutes.
- An aarch64 tarball.
- Try `make dist-check`'s distributions on real desktops, not only
  headless.

## 2026-11-13 — The first release on GitHub (v0.26.0)

_Draft: agent, awaiting user_

The commit and the tag went up, and nothing happened. GitHub listed the
workflow as active, the repository's Actions settings allowed everything,
and yet there wasn't a single run. The tag push had simply produced no
run. Deleting the tag on GitHub and pushing it again (`git push origin
:v0.26.0`, then `git push origin v0.26.0`) did it: the run started at
once and went green in about 15 minutes, building Erlang and SDL from
scratch, passing the five-distribution check and publishing the release
with the CHANGELOG section as its notes.

Then the real one-liner, in a fresh Ubuntu 24.04 container: it found
v0.26.0 as the latest release, downloaded it, installed the four missing
libraries, and `guiltty version` answered. Next is real desktops in VMs.

## 2026-11-13 — OpenGL is not an error (v0.26.1)

_Draft: agent, awaiting user_

The VMs all worked: Manjaro first try, then the rest. The one thing that
looked wrong was the tab bar on Manjaro saying "Vulkan couldn't start".
Nothing was broken. The VM's virtual GPU has an OpenGL driver and no
Vulkan one, and Manjaro doesn't even install the Vulkan loader without a
Vulkan driver. guiltty fell back to OpenGL exactly as designed, then
announced it like a failure. Now only the log says so, as a notice, and
install.sh stopped warning about a missing Vulkan loader too.

The rule is to run the suite on the oldest supported versions (Elixir
1.18.4, OTP 26) before a tag that touches Elixir code. That run gave 11
failures, and they weren't new: v0.25.0 as committed gave the same 11.
Since v0.24.0, the Keeper that holds the tab layout through a crash
created its ETS table with `heir: self()`. That's the two-element form,
and OTP 26 only knows `{:heir, pid, data}`. On OTP 26 every desk failed
to start, so a source build there never opened a window. The tests had
been saying so for two versions; nobody ran them on 26. The precompiled
release carries OTP 29 and never had the problem.

Later, asked whether any bug was still pending, the one I had mentioned
turned out to be real and worse than I'd said. I had assumed the release
needs glibc 2.36 because it's built on Debian 12, and that install.sh
just didn't check. A first measurement said 2.34, which was wrong too.
Ubuntu 22.04 then showed what's really going on: everything installed,
and the PTY NIF refused to load. It calls `pidfd_open`, whose glibc
wrapper is 2.36. install.sh only ran `ldd` on the renderers and the VM,
never on the NIFs, so it couldn't see it. Now it checks every binary,
picks out "version `GLIBC_2.36' not found" lines and stops before
installing anything. Its first message said "this system has ?", because
`ldd --version | head -n 1` under pipefail counts head's early exit as a
failure. `getconf GNU_LIBC_VERSION` answers with no pipe. `make
dist-check` now also makes sure Ubuntu 22.04 is refused.

The workflow got a "Run workflow" button for the next time a tag push
starts nothing. The README now has a manual install, both the tarball
with its own install.sh and every step by hand, and the by-hand steps
were run as written in a fresh container.

Adding wget to the docs turned up one more bug. The README already
offered `wget -qO- …/install.sh | bash` for Ubuntu's desktop, which has
no curl, but install.sh then downloaded the release with curl and
stopped: "curl is needed". A small `fetch` function now uses curl when
it's there and wget otherwise. Tested with wget alone, in an Ubuntu
container serving the tarball over a local HTTP server, since wget
can't read file:// URLs.

## 2026-11-15 — The AI heard the broadcast (v0.26.3)

_Draft: agent, awaiting user_

Two tabs in a broadcast group, one of them with the AI pane open beside
it. Type `hostname`, press Enter, and the servers answered, and so did
the AI: it got `hostname` as a prompt. Nothing was misrouted. Joining a
tab joins every pane of it, by design, so a tab split in four types
into four servers. The AI pane is a pane of the tab like any other. Its
program isn't ssh, so the first Ctrl+Shift+B said "this tab is local",
and the second press, the one meant for joining your own machine on
purpose, added the AI along with everything else as a local pane.

The fix is small because the two halves already knew what they needed
to. Tabs owns the group but doesn't know what an AI pane is; the Window
opened that pane and remembers it in `ai_panes`. So the Window passes
them along as `except:` and Tabs leaves them out before anything else
happens. An AI in a tab of its own has nothing left to join, and gets a
message instead of a silent nothing.


Later the same day, two linters, run once each and not kept. Credo
found no bugs: one warning (the grid struct has 75 fields, on purpose)
and 35 suggestions, mostly "nested too deep" at a limit of 2 and "too
complex" on the key encoding and Kitty graphics tables, which are long
because the protocols are. Three small things were worth fixing: a
`with` clause that did nothing, a `cond` that was an `if`, and an
assignment inside an `if`'s condition. Dialyzer found one real bug:
moving a tab with none active did `nil - 1` before the line meant to
check for nil, so the check could never work. It's unlikely to happen,
since Tabs stops when its last tab does, but now nil simply moves
nothing. Its other findings were about `Mix`, which isn't in its table
of known modules.

## 2026-11-16 — New defaults (v0.26.4)

_Draft: agent, awaiting user_

Two defaults changed: the font is 12 instead of 18, and the tabs are
powerline instead of flat. Both live in `Guiltty.Config.defaults/0`, so
the change is two values there, the example config, and one config test
that pinned `:flat` as what an empty config gives. Anyone who liked the
old look sets `tab_style: :flat` or `font: [size: 18]`.

## 2026-11-16 — guiltty from a shell (v0.27.0)

_Draft: agent, awaiting user_

The question was whether guiltty could be controlled from the command
line, the way tmux and kitty can: `guiltty tab --new`, `guiltty pane
--split-right`. Almost everything needed was already there. The socket
the `guiltty` command uses to ask for a window already checked who was
asking and served each connection in its own process. Every key already
ended in a call to `Guiltty.Tabs`. What was missing was a second kind of
request, and a way to say *which* pane.

The which-pane part was the real design question. A key knows: it's the
focused pane. A command typed in a shell might come from a background
tab, or another window, or a shell that isn't in guiltty at all. The
answer is tmux's: every shell gets `GUILTTY_PANE`, its pane's id, and
the client sends it along. The environment is the one thing that's sure
to follow a command from the shell it was typed in, through make or a
script, to the client. When that pane is gone (a tmux started in it
outlives it), the answer is an error, never a guess, since guessing
wrong on `tab --close` can't be undone.

The client still decides nothing. It sends the words as `ARG=` lines and
prints the `out:` lines that come back; `Guiltty.Command` parses and
runs them, so a new command will never need a new client. The only
words the client knows are `release` and `version`, which have to work
with no guiltty running: the old `guiltty stop` is now `guiltty release
stop`, and the bare words belong to the commands.

One thing came up during testing: `window --list` prints tab titles,
and a title is whatever a program sets, ssh'd servers included. Printed
raw, an escape sequence in a title would run in the terminal that asked
for the list. The server now turns control characters into `?` before
any line goes out.

The protocol went to version 2, so for once the old question 5 of
chapter 23 really happens: right after updating, a still-running
v0.26 guiltty refuses the new command until its windows close.

Later the same day, while this was still uncommitted, the window
running the agent that wrote it got closed by accident. The work had
just finished, but it made the point: an agent's conversation lives
only in its process. So the tab the AI key opens is now locked while
the tool runs. The lock had to come off again when the tool exits, or
a plain shell tab would keep guiltty alive with no window. Tabs keeps
these locks apart (`held`, pane => tab), and a lock you set or clear
yourself is never undone.

### Later
- A reopened window doesn't know its old AI pane: the tab comes back,
  but the AI key opens a second tool instead of going to the first.
  (A Window that crashes and restarts has the same gap.) Tabs could
  remember which panes are the AI's, as it remembers `held`.
- Ask before closing a window with something running in it, like the
  busy-tab check: the renderer would catch SDL's close request and ask
  Elixir first (a protocol change).
- `guiltty tab --new -- htop`: run a program in the new tab or pane.
- `guiltty pane --focus` with no direction, to bring a pane (by
  `--pane ID`) and its tab to the front.
- `guiltty window --close`, and a `--json` for `window --list`.
- Shell completion for the commands (bash, zsh, fish), generated from
  `Guiltty.Command`'s table.

## 2026-11-16 — Which pane am I in? (v0.27.1)

_Draft: agent, awaiting user_

With a tab split, only the lit separator said which pane had the focus,
and with two panes side by side the one separator borders both. Three
ideas in one afternoon, and the third stayed.

First, a lighter background for the focused pane. It worked: a new
renderer message told the core which rectangle to shade as it read each
row. But zoomed in, the shade stopped short of the window's edge, since
the padding and the leftover pixels there belong to no cell. Fixing that
took a second clear in both backends. By then a protocol message, two
backends and a setting were going into "which pane am I in".

Second, a frame: every pane a card, the focused one boxed in all round.
That one was almost free in code, since the frame is just four more
separators, but it cost two columns and two rows of every split tab.
Neither convinced, and both were rolled back before being committed.

Third, dimming the other panes, as tmux, Ghostty and WezTerm can. The
renderer already drew dim text (SGR 2: the text color mixed halfway to
the background), so Compose sets that bit on the other panes' cells as
it stitches them into the window, and that's all. No C, no protocol, no
cells lost, and the backgrounds and the window's edges don't change. The
amount isn't adjustable (it's the renderer's half way), which is the
price of not touching the renderer. On by default; `pane_border:
[dim_inactive: false]` turns it off.

Also from today: the launcher tests broke when run inside a v0.27.0
guiltty, because the shell's own `GUILTTY_PANE` reached the client and
the server rightly said that pane wasn't its own. The test helper now
leaves it out unless a test sets one.

## 2026-11-16 — A config at install time (v0.27.2)

_Draft: agent, awaiting user_

`install.sh` now offers to put the example config in
`~/.config/guiltty/config.exs`, and to replace one that's already there. The interesting part was
*when* to ask: run from a guiltty tab, the script loses its terminal the
moment it stops guiltty, so the question is asked before that and the
file is copied after the new release is in place, from that release.

Two choices worth noting: `--yes` creates a missing config but never
replaces an existing one, and no terminal means no config rather than
an error, because a config is optional and shouldn't be able to stop an
install. Testing it, the loop over "yes new", "no existing" and so on
failed mysteriously until it turned out the shell running it was zsh,
which doesn't split an unquoted `$args` into words.

## 2026-11-16 — Bars that dance (v0.28.0)

_Draft: agent, awaiting user_

The question was "can guiltty do something with the Spotify I'm
listening to?". There were two readings: know /what/ is playing (MPRIS
over D-Bus: the title in the tab bar, play/pause keys), or react to the
/sound itself/. We went with the sound: sixteen bars at the right of the
tab bar that move with whatever the speakers play.

The pieces fell into place quickly once one fact was clear: the tab bar
is cells, and guiltty already draws the block elements ▁ to █ itself.
So the bars needed no shader and nothing new in either backend, just
sixteen cells chosen by height. All the new work is in getting the
numbers.

Those come from a new little program, `guiltty_audio`, behind a port.
It asks PipeWire for the default sink's monitor (`stream.capture.sink`),
passively so it never keeps the speakers awake. Every 1600 samples (30
times a second) it runs a Hann window and a home-made radix-2 FFT, and
sums the bins into half-octave bands. It loads PipeWire with `dlopen`
rather than linking it, so the release still needs only libc and libm
from it, the same trick SDL uses for its audio backends. In Elixir,
`Guiltty.Audio` owns the port, and windows listen through a `Registry`
with duplicate keys. That was the most "BEAM" moment of the day: the
registration belongs to the registry, not to Audio, so a crash of
Audio doesn't lose its listeners, and a window that ends is forgotten
without a line of code.

What broke: the first test said a 100 Hz tone lit band 2, not band 1.
The bins had been rounded down, so 93.75 Hz landed in the band above
it. A bin belongs where its centre is: `ceil` on both edges. The test's
own expectation for 8 kHz was wrong too (band 14, not 13). Writing the
edge table into the book chapter is what caught it. And calling
`listen/0` twice registered a process twice, so every level arrived
twice: `listen/0` is idempotent now.

Valgrind on the live helper reports leaks, all in libdbus, which
PipeWire's realtime module opens and never closes. The `--raw` path,
which is all ours, is clean.

Not yet tried: what the bars look like with real music. The ranges
(-62 to -12 dB, 3 dB per octave of tilt, a tenth of a bar's fall per
frame) are educated guesses, and `guiltty_audio --print` is the quick
way to tune them.

### Later

- "Now playing" in the tab bar, or keys for the player: both would mean
  MPRIS over D-Bus (tried and dropped, see above), and live updates
  would mean subscribing to the players' PropertiesChanged signals.
- Make the bars' look a setting: band count, colors (a gradient), or
  the bars across the whole bar as a background.

Later the same day: after trying it with real music (levels mostly at
55–65% of the bar, peaks up to 90%, nothing stuck at the top), the
verdict was "useless for dev purposes, but cool", and the visualizer
went on by default. `visualizer: false` turns it off.

Then a try at controlling the player: keys and a `guiltty media`
command for play/pause, next and previous, over MPRIS, with a small
D-Bus client written in Elixir from the specification. It worked against
the bus, but the first real try with Firefox on YouTube showed the
catch: next and previous do nothing on a lone video, and Firefox took
play/pause, answered fine, and kept playing, because its MPRIS was tied
to another tab than the one making sound. A key that only sometimes
works isn't worth the 500 lines, so it was taken out again: guiltty
keeps the bars and leaves the player to GNOME's own media keys.

Then, with a pile of tabs open: the bars vanished and the tabs ran off
the right edge. Both came from the same loop in `build_tab_bar`: tabs
were drawn at full width until the edge, and the bars got whatever was
left, which was nothing. Now the bars' room is kept first, titles all
shrink together (24 columns down to 6), and past that the bar scrolls
around the active tab with " ‹22 " and " 11› " counts at the ends. A
click on a count goes to the next hidden tab, which needed no new click
code: the count simply borrows that tab's columns. On the way, a tab
that wasn't drawn kept its old columns, so a click there switched to a
tab you couldn't see. A replay test with a magenta accent checks the
bars are there with 40 tabs; turned off, it fails with 0 bar pixels.

And the bars' room is now fixed while the visualizer is on. Before, it
came and went with the sound, and with many tabs every title jumped a
column or two when a song started. The renderer only knows "bars" or
"no bars", so `Guiltty.Audio` now sends 16 zeros as soon as the helper
says hello, and the empty message only when the helper stops. A window
that opens later is told the current levels when it starts listening,
and keeps them until its renderer has said hello.

Pausing YouTube froze the bars mid-height. The fall-off only runs when
samples arrive, and a paused stream doesn't get you silence from
PipeWire, it gets you nothing: the graph stops for a sink nobody plays
into. The helper now has a timer on PipeWire's own loop, armed only
while the bars are up: after 150 ms without a buffer it feeds hops of
zeros until they're at rest. A faint 0.3 s tone through `pw-play` shows
it plainly: without the timer the last message is 105 forever; with it,
105 93 67 42 16 0.

## 2026-11-17 — The bar that floated (v0.28.1)

_Draft: agent, awaiting user_

A screenshot showed it: with the tab bar at the bottom there was a band
of background under the bar, 25 pixels on a window where the padding is
6. The other 19 were the leftover: cells come in 20-pixel slices, a
window is rarely a whole number of them tall, so the grid rounds down
and whatever doesn't fit falls off the end. The renderer draws from the top-left
corner, and the bar is just the last row, so the leftover landed under
it.

With the bar on top this is what you want: the bar hugs the top and the
leftover sits under the last line of text, where nobody looks. At the
bottom, the bar should hug the edge like a status line. So now only the
bottom bar moves down by the leftover (`bar_gap`), in both vertex
shaders. The Vulkan push constants had 8 bytes of padding before the
cursor color, so the new field fits without the block growing.

To see it without resizing a window by hand, a replay sets up a window
for padding 6 and then asks for padding 9: same window, one row fewer,
and 15 pixels to spare. The GL and Vulkan screenshots agree to the
pixel, apart from one pixel of anti-aliasing, and the top-bar one looks
the same as before.

That wasn't the end of it. Even sitting on the edge, the bar still had
the window's padding around it: 6 pixels of background below and on the
left, and more on the right, where the columns that don't fit are left
over. It read as a box floating in the window rather than a bar. The
cells can't fix that, because the bar is a grid row and has to keep the
grid's columns, or the tab text stops lining up with the terminal. So
the backends now fill a band in the bar's color first, edge to edge, and
the bar's cells are drawn over it. In GL that's a `glClear` limited by
the scissor box; in Vulkan, `vkCmdClearAttachments`, which clears a
rectangle without leaving the render pass.

Which only moved the problem: now the band was the bar's color, but the
tabs and the visualizer were still one cell tall inside it, floating
6 pixels above the edge. The fix was to stop giving the bar any padding
on its edge side. The padding belongs to the grid; the bar is pinned to
the edge (`bar_y`), and the shaders move just that row there
(`bar_shift`, negative for a bar on top). The band shrank to one cell
and only covers the sides now. `cell_at` became simpler for it: is the
point in the bar's row? A tab. Anything else is the nearest grid row.

Last, the visualizer's right end: it stopped a space, the padding and
the leftover columns short of the edge. The shader already knows
everything needed to close that (the window's width, the origin, the
cell size, the column count), so it only had to be told where the right
end of the bar starts (`bar_right`). That took the Vulkan push block's
last spare four bytes. The status, when there is one, rides along to
the edge with it.

Then the mirror image: with powerline tabs, the first tab's color
stopped 6 pixels short of the left edge. The same `bar_right` column
splits the bar in two, so the tabs before it now move left by the
padding, in the same shader line. The tabs no longer sit exactly over
the grid's columns, but nobody lines up a tab title with a letter in
the terminal. `cell_at` had to learn it, though: on the bar row, a
column is counted from the window's edge, not from the padding.

And then, with split panes, the gap showed up somewhere new: the line
between two panes stopped short of the bar, because the grid's padding
and the leftover now sat between them. Pinning the bar to the edge had
only moved the gap inward. The fix was to pin the grid to the bar as
well, and send the padding and leftover to the grid's far side. That
turned out to be the simpler model: one function, `grid_y`, says where
grid row 0 starts, and everything else (the shader's origin, images,
the clip, the input-method box, clicks) asks it. The bar lands exactly
where the rows put it, so `bar_shift` from earlier today went away.
Two image tests had worked out the cell height as "the image's top
minus the padding"; with the grid now right under the bar, it's just
the image's top.

That left the far side: the padding and the leftover still sat between
the grid and the window's other edge. I tried stretching the edge row
into it, as Ghostty's `window-padding-color = extend` does: backgrounds
fill the strip and glyphs repeat their edge pixel row, so a `│` reaches
the edge. It worked, but the stretched row looked stretched, and a
small gap on the far side bothers nobody. It came out again.

## 2026-11-17 — Two more knobs from the shell (v0.29.0)

_Draft: agent, awaiting user_

`guiltty ai --set-command`, `ai --set-position`, `tab-bar --set-position`
and `tab-bar --set-style`. The style names come from `Config.tab_styles/0`,
so the command and the config file can't disagree about them.
The first question was whether they should write `config.exs`. They
don't: the file is Elixir you write by hand, and rewriting one key
without losing comments or layout is its own project. So they work as
`theme --set` does, an override in `Guiltty.Config` until the file
changes. Most of the work was already done: a window that gets a new
config sends the renderer its options, and the renderer already knew how
to move the bar when the file changed.

The values are checked where the words are parsed, with the same rules
as the config file, because `Config.override/2` trusts its caller. An
`ai` action changes one part of the `ai` setting, so setting the program
doesn't reset where it opens.

## 2026-11-23 — Your own keys (v0.30.0)

_Draft: agent, awaiting user_

Started as an afternoon of "what else could guiltty do": macOS (no:
Linux only), BSD (no), hot code upgrades (a nice trick, but every
release would pay for it), OTP pieces we don't use yet. What came out of
it was smaller and more useful: `exec`, a list of keys that each run a
program.

Most of it was already there. The AI key is a special case of exactly
this, so the code that opens a program beside you or in a tab became
`open_program/3`, shared by both. The new parts were a window that starts
with a program instead of the shell (`first_tab:`, passed from Lifeline
through the Desk to Tabs), and `:background`: no pane at all. That one
runs through a plain Erlang port, owned by a task under a new
`Task.Supervisor`, so the Window doesn't have to keep track of programs
it started.

Two things broke on the way. A port's `env` only adds to the VM's
environment, so "give it a shell's environment" first meant also
handing it `RELEASE_COOKIE`, the key to the node. Now every VM variable
a shell wouldn't get is unset explicitly. And a missing start folder
doesn't make `Port.open` raise: the port's helper prints to guiltty's
own stderr and the program "exits 2", which made a useless error notice.
It starts in your home instead.

The config refuses a key that's taken, by guiltty or by another entry,
and says by what. Bindings are tried in order, so the alternative was
one of them silently never working. Ctrl+Shift+V counts as taken though
no setting names it: the renderer turns it into a paste first.

Trying it on real keys turned up three things. `extop` worked from one
guiltty and was "not found" from another: a folder that `~/.zshrc` adds
to `PATH` reaches every shell you type into, but not a guiltty started
from the GNOME launcher, which never read `.zshrc`. The fix is the full
path, and now the docs say so. Ctrl+Shift+U only printed an underlined
`u`: that's IBus's key for typing a character by its code, taken before
guiltty ever sees it. And every program tab was called "shell", because
the title comes from the program and extop never sets one. A session
now carries the program's name, shown until the program names itself.

### Later
- A config check that warns when a key is one IBus takes (Ctrl+Shift+U).
- `send: "text"` in an `exec` entry: type a string into the pane instead
  of running a program.
- Key chords (`ctrl+a` then `g`).
- The AI key's program lookup could use `Exec.find/1` too, so `guiltty`
  in its command would mean your command, not the release's script.

## 2026-11-23 — v0.30.1: five small fixes

_Draft: agent, awaiting user_

A day of paying off "Later" lists instead of adding features.

The AI key and the config editor still looked their programs up with
`System.find_executable`, the VM's own PATH, where the release's `bin`
comes first. So `guiltty` in an `ai` command was the release's start
script. Both now use `Exec.find/1`, like the `exec` keys.

The AI pane was remembered only by the Window, and a Window is exactly
the part that goes when you close it. The locked AI tab came back with
the window, but the AI key opened a second tool beside it. The map
moved into `Tabs`, which outlives windows and saves to the Keeper's
table. The first version recorded it with a second call after the
split. That left a gap: the window could hear about the new pane before
hearing it was the AI's, and a key pressed then would open another one.
Passing `ai: key` with the split, the way `hold: true` already travels,
closed it.

Ctrl+Shift+G guessed one row early under a two-line prompt. Shells that
send OSC 133 B say where the command line starts, so guiltty now keeps
those rows and starts the guess there.

The underlined `u` from this morning became a notice: a key IBus takes,
bound in `keys` or `exec`, gets one line in the tab bar when the
environment says IBus is the input method. It can't be a config error,
because without IBus the key works.

The text NIF stopped allocating 14 bytes per input byte on every call. A
14 KB buffer on the stack, flushed when full, does the same work. Two
things clicked. A wide character's two cells must never land in
different pieces, so the buffer is closed early when only one slot is
left. And the hardening flag `-ftrivial-auto-var-init=zero` zeroes that
buffer on every call whatever the code says; that costs about a
microsecond, not worth weakening a hardening flag for. `make bench`
showed no change in speed. The gain is memory, not time, and the book
says so.

### Later
- A fuzz target for the text NIF, now that its buffer has an edge to hit.

## 2026-11-23 — v0.31.0: zoom, read-only panes, fullscreen

_Draft: agent, awaiting user_

Two ideas came first and were dropped. A wallpaper behind the text was
cheap to build, since the renderer already decodes PNGs for Kitty
images, but its costs added up: readability, a pass to keep working in
two backends, and a new JPEG library in five distributions. It's
something other terminals already have, and you said you wouldn't use
it. A Yakuake-style dropdown ran into Wayland: no app may grab a global
key, place its own window or stay on top, and GNOME has no layer shell.
Doing it properly meant forcing X11 for that window. So the question
became which modes work the same on XFCE and on Wayland with no
workaround, and four did.

Zoom turned out to be one map and one function. The layout tree never
changes: Tabs keeps `zoomed: %{tab => pane}`, and `shown/2` decides what
the window sees. The Window and Compose didn't need to know, apart from
one filter, because Compose fetches a rect for every pane it's told
about. The subtle part was which rects to use for what. "The pane to the
left" has to come from the real layout, or moving the focus while zoomed
would find nothing. Sizes have to come from what shows, so the hidden
panes keep their old size and nothing reflows when the zoom ends.

Read-only is a guard in the Window's two write paths. Typing and paste
flash a message saying how to undo it, since the pane looks like any
other; mouse reports are dropped quietly. A broadcast also skips these
panes, in Tabs. What guiltty itself sends the program (its answers to
cursor reports, focus reports) still goes, on purpose.

Fullscreen and the start state were the only renderer changes. The
start state rides in two spare bits of the options byte, which SETUP
already carries before the window exists. The renderer makes the window
at its normal size first and asks for the state before drawing, so
unmaximizing comes back to columns x rows. Fullscreen is an empty
message, a toggle, because the desktop can change it too. Protocol 17.

Then the commands: `guiltty pane --zoom`, `--unzoom`, `--read-only`
and `--writable`. They say what they want, like `tab --lock`, because
running a toggle twice from a script undoes it. Writing their docs
caught a mistake of the first draft: it said scripts could still type
into a read-only pane through `guiltty pane`, but no command types into
a pane at all. What really still reaches the program is guiltty's own
traffic: answers to its questions and focus reports.

### Later
- Hide the tab bar when there's one tab (it was on the list, left out).

## 2026-12-01 — guiltty's own title bar, part 1: be a Wayland window

_Draft: agent, awaiting user_

New machine: Manjaro, with niri and dux-shell instead of GNOME. guiltty
came up with a plain white bar on top, while Alacritty next to it had a
dark one that matched the desktop. The first guess was libdecor (the
library SDL uses to draw a title bar on Wayland) picking a light theme,
so we tried niri's `prefer-no-csd` and SDL's switch to turn libdecor
off. Neither did anything, and the reason was that the guess was wrong.
Looking at the running renderer settled it: its sockets went to
`/tmp/.X11-unix/X0` and libdecor wasn't even loaded. guiltty was an X11
window, and the white bar was XWayland's frame.

SDL's own binary had the answer in a string: on a compositor without
the `wp_fifo_v1` protocol, SDL 3.4 prefers XWayland "for GPU performance
reasons". GNOME has the protocol; niri doesn't (a twenty-line Wayland
client listing the registry showed it). Lesson: check what's running
before explaining it.

The plan, chosen after: guiltty draws its own title bar everywhere, as
its own row on top, with SDL kept (borderless window, a hit-test for
dragging and resizing). Part 1 is just making sure that window is a
Wayland one: the renderer names the drivers, "wayland,x11", when
there's a Wayland session, and `SDL_VIDEO_DRIVER` still overrides it.
The Vulkan build needs `vulkan-headers`, which the new machine didn't
have yet.

### Later
- A config setting for the title bar (`:guiltty`, `:system`, `:none`),
  if drawing it always turns out wrong somewhere (a tiling setup).

## 2026-12-01 — guiltty's own title bar, parts 2 to 4: draw it, move with it, buttons

_Draft: agent, awaiting user_

The title bar turned out to fit the renderer's oldest idea: everything
on screen is a row of cells. It became one more row of the cell mirror,
the last one, so no other row changed its number, and the vertex shader
learned to put that row at the window's top. The tab bar already had
the trick it needed (its right end drawn against the window's edge), so
the close button sits in the corner the same way the visualizer does.
The icons are sprites, like the box-drawing lines: the first version had
a square whose top and bottom looked dimmer than its sides, because the
square sat between pixels. Snapping it to whole pixels fixed it.

Moving the window was the part to understand rather than write. On
Wayland a program can't move its window; it can only ask the compositor,
during a click, with that click's serial. SDL keeps the serial, so
guiltty hands SDL a hit-test callback and SDL asks at the right moment.
Reading SDL's source showed the catch: SDL keeps the press for itself,
so a double click on the bar never reaches guiltty, and the release
arrives with no press. The mouse code now drops releases it never saw
pressed.

Two replay tests measured the cell height as "where the grid starts",
which is now two cells down. All the other tests passed unchanged.
The Vulkan tests only run when `vulkaninfo` works (it's in vulkan-tools),
so on this machine they need `--include vulkan`.

### Later
- Double click on the title bar to maximize, and a right-click window
  menu (`xdg_toplevel_show_window_menu`): both need the press SDL keeps.
- `ProgramsTest` setup returns `{:skip, ...}`, which ExUnit 1.20 rejects:
  without tmux, mc or screen installed those 13 tests fail instead of
  skipping.

## 2026-12-01 — the logo in the title bar

_Draft: agent, awaiting user_

Ghostty-style buttons were on the table (round window controls, a new
tab button, a menu); for now it's just the logo at the left. It's the
first picture guiltty draws for itself rather than for a program, so it
reuses the image path from chapter 26: the 256-pixel PNG baked in with
`#embed`, scaled down on the CPU to exactly the size it's drawn at, and
drawn last in the frame, outside the grid's clip. The first try at
the size check had it backwards (it only made the texture if one already
existed), which a screenshot caught before anything else did.

### Later
- Ghostty-like header bar: round window controls, a new tab (+)
  button, a menu (☰). The menu needs a popup drawn in cells.

## 2026-12-01 — two title bar sizes

_Draft: agent, awaiting user_

`title_bar: :large` asked for buttons bigger than a row of text, which
the cell grid can't draw: a glyph is one cell tall. So the buttons left
the glyph atlas and became pictures, like the logo, drawn on the CPU at
exactly their size by a new file, `chrome.c`, that holds everything the
title bar shows that isn't text. The sprite buttons from earlier today
are gone. Each button gets two pictures, unlit and lit, so a hover only
swaps which one the next frame uses.

The title text stays a row of cells; in the large bar the shader moves
that row down to the middle (`title_y` took the place of `title_right`,
which nothing needed once the buttons weren't cells). The first large
icons came out bold, 2 pixel lines on an 8 pixel icon; half the circle
and the font's own thickness looked like GNOME's.

The setting rides in a spare bit of the OPTIONS flags: protocol 18.

## 2026-12-01 — no title bar at all

_Draft: agent, awaiting user_

On niri the bar only gets in the way: windows tile, and keys move and
close them. `title_bar: :none` turned out to be almost free, because
fullscreen already hides the bar. The renderer now keeps two flags:
the setting, and whether the bar is shown right now. Fullscreen can only
hide a bar the setting allows.

The tempting version, handing the frame back to the desktop with
`SDL_SetWindowBordered`, would have brought back the very bar we got rid
of: on niri without `prefer-no-csd`, libdecor draws one. So the window
stays borderless. Bit 6 went into protocol 18, which isn't committed
yet, so the version didn't move.
