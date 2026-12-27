# SXL TUI — Terminal UI System (v1.41.0)

The `tui` builtin module plus the `ui_kit` widget library give SXL a
complete, fast terminal-UI layer — the same program runs live in a
terminal (Windows 10+ included) or fully headless for tests and CI.

## v1.45.0 additions

- **Mouse drag**: motion with a held button is delivered as the
  "drag" action (SGR `?1002` + the Windows `MOUSE_MOVED` records).
  `App._mouse` routes drag and wheel events to the topmost widget over
  the pointer without changing focus.
- **ScrollBar thumb drag**: dragging centers the thumb on the pointer
  and maps it to `src.top`, keeping the selection in view.
- **Table wheel**: wheel up/down moves the selection one row (no focus
  needed — pointer events require visibility only; keyboard still
  requires focus).
- **App.on_resize(self, w, h)**: fired when the terminal size changes;
  overlays with `center()` re-center automatically. `tui.set_size(w, h)`
  overrides the headless grid size for layout tests.

## v1.44.0 additions

- **Windows console input rework**: keys AND mouse now arrive through
  `ReadConsoleInputW` (`KEY_EVENT`/`MOUSE_EVENT` records) instead of
  the VT input mode — the mouse works on the classic console too and
  the keyboard no longer depends on Windows 10 input VT. Output stays
  VT (`ENABLE_VIRTUAL_TERMINAL_PROCESSING`); alt+letter encodes like
  the Unix path; wheel/press buttons follow the SGR conventions.
- **ScrollBar(x, y, h, src)**: a vertical scrollbar bound to a Table —
  trough `│`, thumb `█` sized by visible/total and positioned by
  `top`; clicks above the thumb page up, below it page down, on the
  thumb keep. Not focusable: the App mouse dispatch scrolls without
  stealing focus.

## v1.43.0 additions

- **Render**: unchanged rows are skipped with one memcmp per row
  instead of a per-cell scan (byte-identical output verified on a live
  pty; static UIs skip nearly every row each frame).
- **Table(x, y, w, h, headers, rows)**: columns split evenly across
  `w`; header in bold over a `─` separator; Up/Down/PageUp/PageDown/
  Home/End scroll with `top`, Enter and row-clicks fire `on_select`
  (`current_row()` reads the selection).
- **Modal(w, h, title)**: a centered overlay `Panel` — `show()`/
  `hide()`/`center()`; add content like any Panel; paint last.
- **MenuBar(x, y, titles, items)**: a REVERSE bar; Left/Right switch,
  Enter/Down or a title click opens the plain dropdown, Up/Down move,
  Enter or an item click fires `on_select` (then read `.cur`/`.item`),
  Escape closes.
- **App overlay pass**: widgets with `is_overlay = True` (MenuBar,
  Modal) draw after all normal widgets so their dropdowns/dialogs sit
  on top.

## v1.42.0 additions

- **Mouse support (POSIX terminals)**: `tui.mouse(True)` enables SGR
  tracking; `poll_key` then returns dicts like
  `{type:"mouse", action:"click"/"release"/"scroll", button, x, y}` with
  0-based cell coordinates. `App` dispatches clicks to the topmost
  widget containing the point and focuses it if focusable; Button and
  List handle clicks, Checkbox toggles.
- **Windows 10+ live console**: the same ANSI/VT code path as Unix is
  driven through `ENABLE_VIRTUAL_TERMINAL_PROCESSING` +
  `ENABLE_VIRTUAL_TERMINAL_INPUT` with a UTF-8 output code page; older
  consoles fall back to the headless driver automatically. (Mouse
  events on the classic Windows console are not wired — keyboard is
  full VT.)
- **New widgets**: `Checkbox(x, y, label, checked)` — space/Enter/click
  toggles; `RadioGroup(x, y, options, selected)` — Up/Down/Home/End,
  Enter/click fires `on_select`.

## Two layers

**`import tui` — the renderer (C, in `compiler/semantic/tui.c`)**

Double-buffered cell grid: the program draws into the back buffer,
`tui.render()` flushes only the cells that changed (diff-based, SGR runs
merged) — full-screen updates stay cheap and flicker-free. Raw-mode key
decoder (arrows, F1–F12, Home/End/PgUp/PgDn, ctrl+letter, alt+key,
UTF-8). Colors: 16 standard + 256-color palette, `-1` = terminal
default. Attributes: BOLD, DIM, UNDERLINE, REVERSE. Border styles:
BOX_LIGHT, BOX_HEAVY, BOX_ROUNDED, BOX_ASCII.

**`import ui_kit` — widgets (pure SXL, built with classes)**

`Widget` → `Label`, `Panel` (container), `Button`, `Input`, `List`,
`ProgressBar`, `Checkbox`, `RadioGroup`, plus `App` (the focus ring
over nested containers, the event dispatch, the main loop).
Polymorphic `draw()`/`handle()` — the kit doubles as the OOP showcase.

## Headless mode

With `SXL_TUI_HEADLESS=1` (or when stdout is not a tty, e.g. CI), the
renderer runs against a deterministic 80×24 grid with an injectable key
queue:

```python
import tui
tui.init()                      # returns False = headless
tui.text(2, 1, "Hello", tui.CYAN, tui.DEFAULT, tui.BOLD)
tui.render()
rows = tui.screen_text().split("\n")
assert rows[1][2:7] == "Hello"
tui.inject("Enter")
ev = tui.poll_key(20)           # ev.key == "Enter"
```

## API

`tui` module: `init() end() headless() width() height() size() clear(fg,bg)
put(x,y,ch,fg,bg,attr) text(x,y,s,fg,bg,attr) fill(x,y,w,h,ch,fg,bg)
box(x,y,w,h,style,title,fg,bg,attr) render() poll_key([ms]) inject(name)
screen_text() sleep_ms(ms) title(s)` — `poll_key` returns a dict
`{type:"key", key, char, ctrl, alt, shift}` or a mouse dict
`{type:"mouse", action, button, x, y}` or `None` on timeout.

`ui_kit`: `Widget(x,y,w,h)` — `set_color(fg) contains(px,py) draw()
handle(ev)`; `Panel.add(child)`; `Button(label, on_click)`; `Input(value)`
with Left/Right/Backspace/Home/End; `List(items)` with `current()`;
`ProgressBar(value)`; `App(title)` — `add(w) run([keys], max_frames)`,
Tab = the next focus, Escape/ctrl+c/q = quit.

## Example

`sxl_modules/tui_demo.sx` — a task manager: type a task, add it with a
button, navigate the list, complete items, watch the progress bar.

```bash
sxl run sxl_modules/tui_demo.sx                       # live
SXL_TUI_HEADLESS=1 sxl run sxl_modules/tui_demo.sx    # deterministic
```
