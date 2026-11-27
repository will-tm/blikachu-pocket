#ifndef BLIKACHU_THEME_H
#define BLIKACHU_THEME_H

#include "gfx.h"

extern bool theme_hello_kitty;

#define UI_BG        (theme_hello_kitty ? COLOR_WHITE : RGB565(14, 19, 27))
#define UI_ROW       (theme_hello_kitty ? RGB565(255, 246, 249) : RGB565(28, 36, 47))
#define UI_BAR       (theme_hello_kitty ? RGB565(255, 228, 239) : RGB565(37, 47, 61))
#define UI_FG        (theme_hello_kitty ? RGB565(45, 25, 36) : COLOR_WHITE)
#define UI_DIM       (theme_hello_kitty ? RGB565(98, 68, 81) : RGB565(160, 175, 190))
#define UI_ACCENT    (theme_hello_kitty ? RGB565(188, 20, 87) : COLOR_PIKACHU)
#define UI_ON_ACCENT (theme_hello_kitty ? COLOR_WHITE : COLOR_BLACK)
#define UI_SLEEP_BG  (theme_hello_kitty ? COLOR_WHITE : COLOR_BLACK)
#define UI_HUD_BG    (theme_hello_kitty ? UI_ROW : COLOR_DGRAY)

#endif
