#include "ui.h"

#include "font.h"

const SDL_Color UI_WHITE = {235, 235, 240, 255};
const SDL_Color UI_GRAY = {130, 135, 150, 255};
const SDL_Color UI_DARK = {30, 34, 44, 255};
const SDL_Color UI_YELLOW = {250, 215, 70, 255};
const SDL_Color UI_RED = {235, 80, 80, 255};
const SDL_Color UI_GREEN = {90, 210, 120, 255};
const SDL_Color UI_ORANGE = {255, 150, 40, 255};
const SDL_Color UI_CYAN = {90, 200, 240, 255};

bool ui_point_in(SDL_Rect rect, int x, int y)
{
    return x >= rect.x && y >= rect.y && x < rect.x + rect.w && y < rect.y + rect.h;
}

void ui_set_color(SDL_Renderer *renderer, SDL_Color color)
{
    SDL_SetRenderDrawColor(renderer, color.r, color.g, color.b, color.a);
}

void ui_fill_rect(SDL_Renderer *renderer, SDL_Rect rect, SDL_Color color)
{
    ui_set_color(renderer, color);
    SDL_RenderFillRect(renderer, &rect);
}

void ui_frame_rect(SDL_Renderer *renderer, SDL_Rect rect, SDL_Color color, int width)
{
    ui_set_color(renderer, color);
    for (int i = 0; i < width; ++i) {
        SDL_Rect r = {rect.x + i, rect.y + i, rect.w - 2 * i, rect.h - 2 * i};
        SDL_RenderDrawRect(renderer, &r);
    }
}

void ui_draw_button(SDL_Renderer *renderer, SDL_Rect rect, const char *label, bool selected, bool enabled)
{
    SDL_Color fill = selected ? (SDL_Color){70, 110, 200, 255} : (SDL_Color){50, 58, 78, 255};
    SDL_Color text = enabled ? UI_WHITE : UI_GRAY;
    if (!enabled) {
        fill = (SDL_Color){40, 44, 54, 255};
    }
    ui_fill_rect(renderer, rect, fill);
    ui_frame_rect(renderer, rect, selected ? UI_YELLOW : UI_GRAY, 2);
    font_draw_centered(renderer, label, rect.x + rect.w / 2, rect.y + (rect.h - FONT_CELL_H * 2) / 2, 2, text);
}

void ui_draw_textbox(SDL_Renderer *renderer, SDL_Rect rect, const char *text, bool focused)
{
    char shown[64];
    bool blink = (SDL_GetTicks() / 500) % 2 == 0;
    SDL_snprintf(shown, sizeof(shown), "%s%s", text, focused && blink ? "_" : "");
    ui_fill_rect(renderer, rect, (SDL_Color){20, 22, 30, 255});
    ui_frame_rect(renderer, rect, focused ? UI_CYAN : UI_GRAY, 2);
    font_draw(renderer, shown, rect.x + 10, rect.y + (rect.h - FONT_CELL_H * 2) / 2, 2, UI_WHITE);
}

void ui_fill_circle(SDL_Renderer *renderer, int cx, int cy, int radius, SDL_Color color)
{
    ui_set_color(renderer, color);
    for (int dy = -radius; dy <= radius; ++dy) {
        int dx = 0;
        while ((dx + 1) * (dx + 1) + dy * dy <= radius * radius) {
            ++dx;
        }
        SDL_RenderDrawLine(renderer, cx - dx, cy + dy, cx + dx, cy + dy);
    }
}

void ui_draw_circle(SDL_Renderer *renderer, int cx, int cy, int radius, SDL_Color color, int width)
{
    ui_set_color(renderer, color);
    for (int w = 0; w < width; ++w) {
        int r = radius - w;
        int x = r;
        int y = 0;
        int err = 1 - r;
        while (x >= y) {
            SDL_Point pts[8] = {{cx + x, cy + y}, {cx + y, cy + x}, {cx - y, cy + x}, {cx - x, cy + y},
                                {cx - x, cy - y}, {cx - y, cy - x}, {cx + y, cy - x}, {cx + x, cy - y}};
            SDL_RenderDrawPoints(renderer, pts, 8);
            ++y;
            if (err < 0) {
                err += 2 * y + 1;
            } else {
                --x;
                err += 2 * (y - x) + 1;
            }
        }
    }
}

SDL_Color ui_character_color(int characterId)
{
    static const SDL_Color COLORS[] = {{220, 60, 60, 255}, {60, 120, 230, 255}, {60, 190, 90, 255}};
    return COLORS[(characterId % 3 + 3) % 3];
}

const char *ui_character_name(int characterId)
{
    static const char *const NAMES[] = {"RED", "BLUE", "GREEN"};
    return NAMES[(characterId % 3 + 3) % 3];
}
