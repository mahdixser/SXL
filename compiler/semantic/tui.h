/* SXL TUI - terminal double-buffer renderer + key input.  v1.41.0
 *
 * Design goals: lightweight, smooth, fast.
 *  - double cell grid (draw buffer + what the terminal actually shows);
 *    a frame flush writes only the cells that changed, merging SGR runs
 *  - raw-mode single-read key decoder (arrows, F-keys, ctrl/alt, UTF-8)
 *  - headless driver: SXL_TUI_HEADLESS=1 (or no tty / Windows today)
 *    swaps termios+ANSI for an injected key queue and a screen dump, so
 *    `make test` and CI verify UI logic without a terminal
 *
 * The cell grid is deliberately width-1-per-codepoint (no wcwidth):
 * predictable, allocation-free, and good enough for box/label UIs.
 */
#ifndef SXL_TUI_H
#define SXL_TUI_H

#include <stdbool.h>
#include <stdint.h>

/* special key codes live above the Unicode range */
#define SXLK_SPECIAL 0x110000
enum {
    SXLK_NONE = 0,
    SXLK_ENTER = SXLK_SPECIAL + 1,
    SXLK_TAB, SXLK_BACKSPACE, SXLK_ESCAPE,
    SXLK_UP, SXLK_DOWN, SXLK_LEFT, SXLK_RIGHT,
    SXLK_HOME, SXLK_END, SXLK_PGUP, SXLK_PGDN, SXLK_INS, SXLK_DEL,
    SXLK_F1, SXLK_F2, SXLK_F3, SXLK_F4, SXLK_F5, SXLK_F6,
    SXLK_F7, SXLK_F8, SXLK_F9, SXLK_F10, SXLK_F11, SXLK_F12,
};

/* mouse event codes are packed ints:
 *   code = SXLK_MOUSE_BASE | (action<<28) | (button<<24) | (x<<13) | y
 * action: 0 click, 1 release, 2 scroll. x/y are 0-based cell coords. */
#define SXLK_MOUSE_BASE 0x40000000

/* modifier bits */
#define SXLK_MOD_CTRL  1
#define SXLK_MOD_ALT   2
#define SXLK_MOD_SHIFT 4

bool       sxl_tui_init(void);   /* true = live terminal, false = headless */
void       sxl_tui_end(void);
bool       sxl_tui_active(void);
bool       sxl_tui_headless(void);
void       sxl_tui_set_size(int w, int h);   /* headless tests only */
int        sxl_tui_w(void);
int        sxl_tui_h(void);
void       sxl_tui_clear(int fg, int bg);
void       sxl_tui_put(uint32_t cp, int x, int y, int fg, int bg, int attr);
void       sxl_tui_fill(int x, int y, int w, int h, uint32_t cp,
                        int fg, int bg, int attr);
void       sxl_tui_text(int x, int y, const char *utf8,
                        int fg, int bg, int attr);
void       sxl_tui_box(int x, int y, int w, int h, int style,
                       const char *title, int fg, int bg, int attr);
void       sxl_tui_render(void);
const char *sxl_tui_screen_text(void);  /* '\n'-joined rows (internal buffer) */
void       sxl_tui_inject(const char *keyname); /* headless key queue */
int        sxl_tui_poll_key(int ms);  /* code, 0 = timeout, -1 = EOF */
const char *sxl_tui_key_name(int code);
uint32_t   sxl_tui_key_cp(int code);
int        sxl_tui_key_mods(int code);
void       sxl_tui_mouse(bool on);
void       sxl_tui_sleep_ms(int ms);
void       sxl_tui_set_title(const char *s);

#endif /* SXL_TUI_H */
