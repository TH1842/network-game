#ifndef UI_H
#define UI_H

/* 버튼·입력칸·도형 그리기 도우미 */

#include <SDL2/SDL.h>
#include <stdbool.h>

extern const SDL_Color UI_WHITE;
extern const SDL_Color UI_GRAY;
extern const SDL_Color UI_DARK;
extern const SDL_Color UI_YELLOW;
extern const SDL_Color UI_RED;
extern const SDL_Color UI_GREEN;
extern const SDL_Color UI_ORANGE;
extern const SDL_Color UI_CYAN;

bool ui_point_in(SDL_Rect rect, int x, int y);
void ui_set_color(SDL_Renderer *renderer, SDL_Color color);
void ui_fill_rect(SDL_Renderer *renderer, SDL_Rect rect, SDL_Color color);
void ui_frame_rect(SDL_Renderer *renderer, SDL_Rect rect, SDL_Color color, int width);
void ui_draw_button(SDL_Renderer *renderer, SDL_Rect rect, const char *label, bool selected, bool enabled);
void ui_draw_textbox(SDL_Renderer *renderer, SDL_Rect rect, const char *text, bool focused);
void ui_fill_circle(SDL_Renderer *renderer, int cx, int cy, int radius, SDL_Color color);
void ui_draw_circle(SDL_Renderer *renderer, int cx, int cy, int radius, SDL_Color color, int width);
SDL_Color ui_character_color(int characterId);
const char *ui_character_name(int characterId);

#endif
