#ifndef FONT_H
#define FONT_H

/* 내장 5×7 비트맵 글꼴 (ASCII 대문자·숫자·기호). 소문자는 대문자로 그린다. */

#include <SDL2/SDL.h>
#include <stdbool.h>

#define FONT_CELL_W 6
#define FONT_CELL_H 8

bool font_init(SDL_Renderer *renderer);
void font_free(void);
void font_draw(SDL_Renderer *renderer, const char *text, int x, int y, int scale, SDL_Color color);
void font_draw_centered(SDL_Renderer *renderer, const char *text, int cx, int y, int scale, SDL_Color color);
int font_text_width(const char *text, int scale);

#endif
