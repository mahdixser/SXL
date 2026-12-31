#ifndef SXL_TUI_H
#define SXL_TUI_H

#include <stdbool.h>
#include <stdint.h>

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

#define SXLK_MOUSE_BASE 0x40000000

#define SXLK_MOD_CTRL  1
#define SXLK_MOD_ALT   2
#define SXLK_MOD_SHIFT 4

bool       sxl_tui_init(void);
void       sxl_tui_end(void);
bool       sxl_tui_active(void);
bool       sxl_tui_headless(void);
void       sxl_tui_set_size(int w, int h);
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
const char *sxl_tui_screen_text(void);
void       sxl_tui_inject(const char *keyname);
int        sxl_tui_poll_key(int ms);
const char *sxl_tui_key_name(int code);
uint32_t   sxl_tui_key_cp(int code);
int        sxl_tui_key_mods(int code);
void       sxl_tui_mouse(bool on);
void       sxl_tui_sleep_ms(int ms);
void       sxl_tui_set_title(const char *s);

#endif
