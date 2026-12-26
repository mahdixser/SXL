# SXL TUI — Terminal UI System (v1.41.0)

The `tui` builtin module plus the `ui_kit` widget library give SXL a
complete, fast terminal-UI layer — the same program runs live in a
terminal or fully headless for tests and CI.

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
`ProgressBar`, plus `App` (the focus ring over nested containers, the
event dispatch, the main loop). Polymorphic `draw()`/`handle()` — the
kit doubles as the OOP showcase.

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
`{type:"key", key, char, ctrl, alt, shift}` or `None` on timeout.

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
