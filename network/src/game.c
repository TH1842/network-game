#include "game.h"

#include "font.h"
#include "ui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int S(float v)
{
    return (int)lroundf(v * VIEW_SCALE);
}

void game_screen_to_map(int sx, int sy, int *mx, int *my)
{
    *mx = (int)lroundf((float)sx / VIEW_SCALE);
    *my = (int)lroundf((float)sy / VIEW_SCALE);
}

void game_init(Game *game, GameMode mode, int myId)
{
    memset(game, 0, sizeof(*game));
    game->mode = mode;
    game->myId = myId;
    for (int i = 0; i < MAX_ROOM_PLAYERS; ++i) {
        game->faceX[i] = 1.0f;
    }
    game->predFace.x = 1.0f;
}

/* ---------- 내 캐릭터 예측 ---------- */

static const Snapshot *latest_snap(const Game *game)
{
    return game->snapCount > 0 ? &game->snaps[game->snapCount - 1] : NULL;
}

static const SnapPlayer *find_player(const Snapshot *s, int id);

static const SnapPlayer *latest_me(const Game *game)
{
    const Snapshot *s = latest_snap(game);
    return s != NULL ? find_player(s, game->myId) : NULL;
}

static float my_speed(const Game *game)
{
    const SnapPlayer *me = latest_me(game);
    return MOVE_SPEED * (me != NULL && me->speedMs > 0 ? SPEED_BUFF_MUL : 1.0f);
}

static float clampf_(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

/* 클릭 즉시 로컬 목표를 바꾸고, 서버에 보낼 순번을 돌려준다 */
int game_local_move(Game *game, int mx, int my)
{
    uint32_t now = SDL_GetTicks();
    game->moveSeq++;
    game->sentMs[game->moveSeq % SEQ_HISTORY] = now;
    game->marker.x = clampf_((float)mx, 0.0f, MAP_W);
    game->marker.y = clampf_((float)my, 0.0f, MAP_H);
    game->markerMs = now;
    if (game->predicting) {
        game->predTarget = game->marker; /* 서버와 같은 규칙으로 맵 안으로 제한 */
        game->predMoving = true;
    }
    return game->moveSeq;
}

/* 점멸도 서버와 같은 규칙으로 바로 보여 준다. 쿨타임 중이면 false */
bool game_local_blink(Game *game, int mx, int my)
{
    const SnapPlayer *me = latest_me(game);
    uint32_t now = SDL_GetTicks();
    Vec2 at = {(float)mx, (float)my};
    if (!game->predicting || me == NULL || !me->alive || me->blinkCdMs > 0 || now - game->localBlinkMs < 1000) {
        return false;
    }
    game->predPos = map_blink_target(game->predPos, at);
    game->predTarget = game->predPos;
    game->predMoving = false;
    game->localBlinkMs = now;
    return true;
}

/* 매 프레임 내 캐릭터를 서버와 같은 이동 규칙으로 움직인다 */
void game_update(Game *game, float seconds)
{
    if (!game->predicting || !game->predMoving) {
        return;
    }
    Vec2 before = game->predPos;
    game->predMoving = map_step_toward(&game->predPos, game->predTarget, my_speed(game) * seconds);
    float dx = game->predPos.x - before.x;
    float dy = game->predPos.y - before.y;
    float len = sqrtf(dx * dx + dy * dy);
    if (len > 0.01f) {
        game->predFace.x = dx / len;
        game->predFace.y = dy / len;
    }
}

/* 스냅샷이 오면 예측 위치를 서버 위치에 맞춘다.
 * 서버가 내 마지막 클릭까지 적용했다면, 서버 위치를 지연 시간만큼 앞으로 굴린 곳과 비교해 오차를 조금씩 줄인다. */
static void reconcile(Game *game, uint32_t now)
{
    const SnapPlayer *me = latest_me(game);
    Vec2 sp;
    if (me == NULL || !me->alive) {
        game->predicting = false; /* 사망 중에는 예측하지 않는다. 부활하면 서버 위치에서 다시 시작 */
        return;
    }
    sp.x = (float)me->x;
    sp.y = (float)me->y;
    if (!game->predicting) {
        game->predicting = true;
        game->predPos = sp;
        game->predTarget = sp;
        game->predMoving = false;
        game->lastAck = me->moveSeq;
        return;
    }
    if (me->moveSeq > game->lastAck) {
        if (me->moveSeq <= game->moveSeq && game->moveSeq - me->moveSeq < SEQ_HISTORY) {
            float sample = (float)(now - game->sentMs[me->moveSeq % SEQ_HISTORY]);
            game->latencyMs = game->latencyMs <= 0.0f ? sample : game->latencyMs * 0.8f + sample * 0.2f;
        }
        game->lastAck = me->moveSeq;
    }
    float ex = game->predPos.x - sp.x;
    float ey = game->predPos.y - sp.y;
    if (me->moveSeq >= game->moveSeq) {
        /* 서버 위치를 지연 시간의 절반만큼 같은 규칙으로 앞으로 굴린다 */
        Vec2 ahead = sp;
        float remain = clampf_(game->latencyMs * 0.5f, 0.0f, 200.0f) / 1000.0f;
        float speed = my_speed(game);
        while (remain > 0.0f) {
            float dt = remain > 0.01f ? 0.01f : remain;
            if (!map_step_toward(&ahead, game->predTarget, speed * dt)) {
                break;
            }
            remain -= dt;
        }
        ex = game->predPos.x - ahead.x;
        ey = game->predPos.y - ahead.y;
        if (ex * ex + ey * ey > PREDICT_SNAP_DIST * PREDICT_SNAP_DIST) {
            game->predPos = ahead;
        } else {
            game->predPos.x -= ex * PREDICT_CORRECT;
            game->predPos.y -= ey * PREDICT_CORRECT;
        }
    } else if (ex * ex + ey * ey > PREDICT_SNAP_DIST * PREDICT_SNAP_DIST * 2.25f) {
        game->predPos = sp; /* 아직 반영 안 된 클릭이 있어도 너무 멀면 서버를 따른다 */
    }
    if (!map_position_free(game->predPos)) {
        game->predPos = sp; /* 보정으로 벽에 걸치면 서버 위치로 */
    }
    {
        /* 보정으로 목표에서 밀려났으면 다시 목표로 간다 (벽에 막혀 있으면 game_update에서 곧 멈춘다) */
        float tx = game->predTarget.x - game->predPos.x;
        float ty = game->predTarget.y - game->predPos.y;
        if (!game->predMoving && tx * tx + ty * ty > 1.0f) {
            game->predMoving = true;
        }
    }
}

/* ---------- 수신 ---------- */

static int geti(char **f, int n, int i)
{
    int v = 0;
    if (i < n) {
        parse_int(f[i], &v);
    }
    return v;
}

static bool parse_snapshot(Snapshot *s, char **f, int n)
{
    int b;
    memset(s, 0, sizeof(*s));
    if (n < 5) {
        return false;
    }
    s->tick = geti(f, n, 1);
    s->timeLeftMs = geti(f, n, 2);
    s->suddenDeath = geti(f, n, 3) != 0;
    s->playerCount = geti(f, n, 4);
    if (s->playerCount < 0 || s->playerCount > MAX_ROOM_PLAYERS) {
        return false;
    }
    b = 5;
    for (int i = 0; i < s->playerCount; ++i, b += 16) {
        SnapPlayer *p = &s->players[i];
        if (b + 15 >= n) {
            return false;
        }
        p->moveSeq = geti(f, n, b + 15);
        p->id = geti(f, n, b);
        p->team = geti(f, n, b + 1);
        p->character = geti(f, n, b + 2);
        p->x = geti(f, n, b + 3);
        p->y = geti(f, n, b + 4);
        p->hp = geti(f, n, b + 5);
        p->alive = geti(f, n, b + 6) != 0;
        p->respawnMs = geti(f, n, b + 7);
        p->qCdMs = geti(f, n, b + 8);
        p->blinkCdMs = geti(f, n, b + 9);
        p->speedMs = geti(f, n, b + 10);
        p->attackMs = geti(f, n, b + 11);
        p->protectMs = geti(f, n, b + 12);
        p->kills = geti(f, n, b + 13);
        p->deaths = geti(f, n, b + 14);
    }
    s->projCount = geti(f, n, b++);
    if (s->projCount < 0 || s->projCount > MAX_PROJECTILES) {
        return false;
    }
    for (int i = 0; i < s->projCount; ++i, b += 4) {
        s->projs[i].id = geti(f, n, b);
        s->projs[i].owner = geti(f, n, b + 1);
        s->projs[i].x = geti(f, n, b + 2);
        s->projs[i].y = geti(f, n, b + 3);
    }
    s->itemCount = geti(f, n, b++);
    if (s->itemCount < 0 || s->itemCount > MAX_ITEMS) {
        return false;
    }
    for (int i = 0; i < s->itemCount; ++i, b += 4) {
        s->items[i].id = geti(f, n, b);
        if (b + 1 >= n || !item_type_parse(f[b + 1], &s->items[i].type)) {
            s->items[i].type = ITEM_HEAL;
        }
        s->items[i].x = geti(f, n, b + 2);
        s->items[i].y = geti(f, n, b + 3);
    }
    s->teamCount = geti(f, n, b++);
    if (s->teamCount < 0 || s->teamCount > MAX_ROOM_PLAYERS) {
        return false;
    }
    for (int t = 0; t < s->teamCount; ++t, b += 2) {
        int team = geti(f, n, b);
        if (team >= 0 && team < MAX_ROOM_PLAYERS) {
            s->teamScore[team] = geti(f, n, b + 1);
        }
    }
    return true;
}

/* RoomClient가 RES_SNAPSHOT, RES_KILL을 받으면 호출한다 */
void game_on_message(void *ctx, MsgType type, char **fields, int count)
{
    Game *game = ctx;
    uint32_t now = SDL_GetTicks();
    if (type == RES_SNAPSHOT) {
        Snapshot snap;
        if (!parse_snapshot(&snap, fields, count)) {
            return;
        }
        /* UDP는 순서가 바뀌거나 중복될 수 있으므로 이미 받은 틱 이하는 버린다 */
        if (game->snapCount > 0 && snap.tick <= game->snaps[game->snapCount - 1].tick) {
            return;
        }
        snap.recvMs = now;
        if (game->snapCount > 0) {
            int gap = (int)(now - game->snaps[game->snapCount - 1].recvMs);
            if (gap > game->gapWindowMaxMs) {
                game->gapWindowMaxMs = gap;
            }
        }
        if (game->gapWindowStartMs == 0 || now - game->gapWindowStartMs >= 1000) {
            game->gapShownMs = game->gapWindowMaxMs;
            game->gapWindowMaxMs = 0;
            game->gapWindowStartMs = now;
        }
        if (game->snapCount == SNAP_HISTORY) {
            memmove(game->snaps, game->snaps + 1, sizeof(Snapshot) * (SNAP_HISTORY - 1));
            game->snapCount--;
        }
        game->snaps[game->snapCount++] = snap;
        reconcile(game, now);
    } else if (type == RES_KILL && count >= 3) {
        if (game->killCount == KILL_LOG) {
            memmove(game->kills, game->kills + 1, sizeof(KillLog) * (KILL_LOG - 1));
            game->killCount--;
        }
        game->kills[game->killCount].killer = geti(fields, count, 1);
        game->kills[game->killCount].victim = geti(fields, count, 2);
        game->kills[game->killCount].timeMs = now;
        game->killCount++;
    }
}

/* ---------- 그리기 ---------- */

static const char *player_name(const RoomClient *client, int id)
{
    for (int i = 0; i < client->playerCount; ++i) {
        if (client->players[i].playerId == id) {
            return client->players[i].name;
        }
    }
    return "?";
}

static const SnapPlayer *find_player(const Snapshot *s, int id)
{
    for (int i = 0; i < s->playerCount; ++i) {
        if (s->players[i].id == id) {
            return &s->players[i];
        }
    }
    return NULL;
}

static const SnapProj *find_proj(const Snapshot *s, int id)
{
    for (int i = 0; i < s->projCount; ++i) {
        if (s->projs[i].id == id) {
            return &s->projs[i];
        }
    }
    return NULL;
}

static float lerp(float a, float b, float t)
{
    return a + (b - a) * t;
}

static void draw_map(SDL_Renderer *r)
{
    ui_fill_rect(r, (SDL_Rect){0, 0, S(MAP_W), S(MAP_H)}, (SDL_Color){38, 44, 40, 255});
    SDL_SetRenderDrawColor(r, 48, 56, 50, 255);
    for (int x = 0; x <= MAP_W; x += 100) {
        SDL_RenderDrawLine(r, S((float)x), 0, S((float)x), S(MAP_H));
    }
    for (int y = 0; y <= MAP_H; y += 100) {
        SDL_RenderDrawLine(r, 0, S((float)y), S(MAP_W), S((float)y));
    }
    for (int i = 0; i < ITEM_SPAWN_COUNT; ++i) {
        Vec2 p = map_item_spawn(i);
        ui_draw_circle(r, S(p.x), S(p.y), S(ITEM_PICKUP_DIST), (SDL_Color){70, 80, 72, 255}, 1);
    }
    for (int i = 0; i < OBSTACLE_COUNT; ++i) {
        Vec2 o = map_obstacle(i);
        SDL_Rect rect = {S(o.x), S(o.y), S(OBSTACLE_SIZE), S(OBSTACLE_SIZE)};
        ui_fill_rect(r, rect, (SDL_Color){95, 98, 110, 255});
        ui_frame_rect(r, rect, (SDL_Color){140, 145, 160, 255}, 2);
    }
}

static void draw_items(SDL_Renderer *r, const Snapshot *s)
{
    static const char *const LETTER[] = {"H", "S", "A"};
    static const SDL_Color COLOR[] = {{80, 220, 110, 255}, {90, 200, 240, 255}, {250, 120, 60, 255}};
    for (int i = 0; i < s->itemCount; ++i) {
        const SnapItem *it = &s->items[i];
        ui_fill_circle(r, S((float)it->x), S((float)it->y), 12, COLOR[it->type]);
        ui_draw_circle(r, S((float)it->x), S((float)it->y), 12, UI_WHITE, 1);
        font_draw_centered(r, LETTER[it->type], S((float)it->x), S((float)it->y) - 7, 2, UI_DARK);
    }
}

static int my_team(const Snapshot *s, int myId)
{
    const SnapPlayer *me = find_player(s, myId);
    return me != NULL ? me->team : -1;
}

static void draw_players(Game *game, SDL_Renderer *r, const RoomClient *client, const Snapshot *a,
                         const Snapshot *b, float t)
{
    int mine = my_team(b, game->myId);
    for (int i = 0; i < b->playerCount; ++i) {
        const SnapPlayer *pb = &b->players[i];
        const SnapPlayer *pa = find_player(a, pb->id);
        float x = (float)pb->x;
        float y = (float)pb->y;
        if (pa != NULL && pa->alive && pb->alive) {
            x = lerp((float)pa->x, (float)pb->x, t);
            y = lerp((float)pa->y, (float)pb->y, t);
            float dx = (float)(pb->x - pa->x);
            float dy = (float)(pb->y - pa->y);
            float len = sqrtf(dx * dx + dy * dy);
            if (len > 1.0f) {
                game->faceX[i] = dx / len;
                game->faceY[i] = dy / len;
            }
        }
        bool predicted = pb->id == game->myId && game->predicting;
        if (predicted) {
            /* 내 캐릭터는 100ms 늦은 보간 대신 예측 위치(현재)를 그린다 */
            x = game->predPos.x;
            y = game->predPos.y;
            game->faceX[i] = game->predFace.x;
            game->faceY[i] = game->predFace.y;
        } else if (!pb->alive) {
            continue;
        }
        int sx = S(x);
        int sy = S(y);
        int rad = S(PLAYER_RADIUS);
        if (pb->id == game->myId) {
            ui_draw_circle(r, sx, sy, rad + 6, UI_YELLOW, 2);
        }
        ui_fill_circle(r, sx, sy, rad, ui_character_color(pb->character));
        ui_draw_circle(r, sx, sy, rad, pb->team == mine ? UI_WHITE : UI_ORANGE, 3);
        if (pb->protectMs > 0) {
            ui_draw_circle(r, sx, sy, rad + 3, UI_CYAN, 1);
        }
        ui_set_color(r, UI_WHITE);
        SDL_RenderDrawLine(r, sx, sy, sx + (int)(game->faceX[i] * (float)rad), sy + (int)(game->faceY[i] * (float)rad));
        SDL_Rect back = {sx - 20, sy - rad - 12, 40, 5};
        SDL_Rect front = {sx - 20, sy - rad - 12, 40 * (pb->hp < 0 ? 0 : pb->hp) / MAX_HP, 5};
        ui_fill_rect(r, back, (SDL_Color){60, 20, 20, 255});
        ui_fill_rect(r, front, pb->team == mine ? UI_GREEN : UI_RED);
        font_draw_centered(r, player_name(client, pb->id), sx, sy + rad + 4, 1, UI_WHITE);
    }
}

static void draw_projectiles(SDL_Renderer *r, const Snapshot *a, const Snapshot *b, float t)
{
    for (int i = 0; i < b->projCount; ++i) {
        const SnapProj *pb = &b->projs[i];
        const SnapProj *pa = find_proj(a, pb->id);
        float x = pa != NULL ? lerp((float)pa->x, (float)pb->x, t) : (float)pb->x;
        float y = pa != NULL ? lerp((float)pa->y, (float)pb->y, t) : (float)pb->y;
        ui_fill_circle(r, S(x), S(y), S(PROJ_RADIUS) + 1, UI_YELLOW);
    }
}

static void fmt_time(char *out, size_t size, int ms)
{
    int sec = (ms + 999) / 1000;
    snprintf(out, size, "%d:%02d", sec / 60, sec % 60);
}

static void draw_hud(Game *game, SDL_Renderer *r, const RoomClient *client, const Snapshot *s, uint32_t nowMs)
{
    char text[96];
    const SnapPlayer *me = find_player(s, game->myId);
    int mine = me != NULL ? me->team : -1;

    /* 남은 시간과 점수 */
    {
        char clock[32];
        fmt_time(clock, sizeof(clock), s->timeLeftMs);
        snprintf(text, sizeof(text), "%s%s", s->suddenDeath ? "SUDDEN DEATH " : "", clock);
    }
    ui_fill_rect(r, (SDL_Rect){GAME_WIDTH / 2 - 150, 0, 300, 64}, (SDL_Color){0, 0, 0, 150});
    font_draw_centered(r, text, GAME_WIDTH / 2, 6, 2, s->suddenDeath ? UI_RED : UI_WHITE);
    if (s->teamCount == 2) {
        snprintf(text, sizeof(text), "%d", s->teamScore[0]);
        font_draw(r, text, GAME_WIDTH / 2 - 30 - font_text_width(text, 3), 28, 3, mine == 0 ? UI_YELLOW : UI_WHITE);
        font_draw_centered(r, ":", GAME_WIDTH / 2, 28, 3, UI_WHITE);
        snprintf(text, sizeof(text), "%d", s->teamScore[1]);
        font_draw(r, text, GAME_WIDTH / 2 + 30, 28, 3, mine == 1 ? UI_YELLOW : UI_WHITE);
    } else {
        /* 개인전: 점수 순으로 나열 */
        int order[MAX_ROOM_PLAYERS];
        for (int i = 0; i < s->playerCount; ++i) {
            order[i] = i;
        }
        for (int i = 0; i < s->playerCount; ++i) {
            for (int j = i + 1; j < s->playerCount; ++j) {
                if (s->teamScore[s->players[order[j]].team] > s->teamScore[s->players[order[i]].team]) {
                    int tmp = order[i];
                    order[i] = order[j];
                    order[j] = tmp;
                }
            }
        }
        ui_fill_rect(r, (SDL_Rect){8, 8, 200, 16 + 18 * s->playerCount}, (SDL_Color){0, 0, 0, 150});
        for (int i = 0; i < s->playerCount; ++i) {
            const SnapPlayer *p = &s->players[order[i]];
            snprintf(text, sizeof(text), "%-12s %d", player_name(client, p->id), s->teamScore[p->team]);
            font_draw(r, text, 16, 16 + 18 * i, 2, p->id == game->myId ? UI_YELLOW : UI_WHITE);
        }
    }

    /* 킬 로그 */
    int row = 0;
    for (int i = game->killCount - 1; i >= 0; --i) {
        if (nowMs - game->kills[i].timeMs > KILL_LOG_MS) {
            continue;
        }
        snprintf(text, sizeof(text), "%s > %s", player_name(client, game->kills[i].killer),
                 player_name(client, game->kills[i].victim));
        font_draw(r, text, GAME_WIDTH - 12 - font_text_width(text, 2), 10 + row * 20, 2, UI_WHITE);
        ++row;
    }

    /* 쿨타임·버프 */
    if (me != NULL) {
        SDL_Rect q = {16, GAME_HEIGHT - 70, 56, 56};
        SDL_Rect f = {80, GAME_HEIGHT - 70, 56, 56};
        ui_fill_rect(r, q, me->qCdMs > 0 ? (SDL_Color){50, 50, 60, 220} : (SDL_Color){70, 110, 200, 230});
        ui_fill_rect(r, f, me->blinkCdMs > 0 ? (SDL_Color){50, 50, 60, 220} : (SDL_Color){70, 110, 200, 230});
        font_draw_centered(r, "Q", q.x + 28, q.y + 6, 2, UI_WHITE);
        font_draw_centered(r, "F/D", f.x + 28, f.y + 6, 2, UI_WHITE);
        if (me->qCdMs > 0) {
            snprintf(text, sizeof(text), "%.1f", me->qCdMs / 1000.0);
            font_draw_centered(r, text, q.x + 28, q.y + 30, 2, UI_YELLOW);
        }
        if (me->blinkCdMs > 0) {
            snprintf(text, sizeof(text), "%d", (me->blinkCdMs + 999) / 1000);
            font_draw_centered(r, text, f.x + 28, f.y + 30, 2, UI_YELLOW);
        }
        int bx = 150;
        if (me->speedMs > 0) {
            snprintf(text, sizeof(text), "SPEED %d", (me->speedMs + 999) / 1000);
            font_draw(r, text, bx, GAME_HEIGHT - 60, 2, UI_CYAN);
            bx += font_text_width(text, 2) + 20;
        }
        if (me->attackMs > 0) {
            snprintf(text, sizeof(text), "ATTACK %d", (me->attackMs + 999) / 1000);
            font_draw(r, text, bx, GAME_HEIGHT - 60, 2, UI_ORANGE);
            bx += font_text_width(text, 2) + 20;
        }
        if (me->protectMs > 0) {
            font_draw(r, "SHIELD", bx, GAME_HEIGHT - 60, 2, UI_CYAN);
        }
        snprintf(text, sizeof(text), "HP %d  K %d  D %d", me->hp, me->kills, me->deaths);
        font_draw(r, text, 150, GAME_HEIGHT - 32, 2, UI_WHITE);
        if (!me->alive) {
            snprintf(text, sizeof(text), "RESPAWN IN %d", (me->respawnMs + 999) / 1000);
            font_draw_centered(r, text, GAME_WIDTH / 2, GAME_HEIGHT / 2 - 20, 4, UI_RED);
        }
    }
    font_draw(r, "ESC: LEAVE", GAME_WIDTH - 12 - font_text_width("ESC: LEAVE", 1), GAME_HEIGHT - 14, 1, UI_GRAY);
    {
        /* 스냅샷이 끊기지 않고 오는지 (정상 약 50ms). 서버가 막히면 이 값이 커진다 */
        int gap = game->gapShownMs;
        int waiting = game->snapCount > 0 ? (int)(nowMs - game->snaps[game->snapCount - 1].recvMs) : 0;
        if (waiting > gap) {
            gap = waiting; /* 지금 기다리는 중인 시간도 반영 */
        }
        snprintf(text, sizeof(text), "SNAPSHOT GAP %d MS", gap);
        font_draw(r, text, GAME_WIDTH - 12 - font_text_width(text, 1), GAME_HEIGHT - 28, 1,
                  gap > 150 ? UI_RED : UI_GRAY);
    }
}

void game_draw(Game *game, SDL_Renderer *renderer, const RoomClient *client, uint32_t nowMs)
{
    draw_map(renderer);
    if (game->snapCount == 0) {
        font_draw_centered(renderer, "WAITING FOR SERVER...", GAME_WIDTH / 2, GAME_HEIGHT / 2, 3, UI_WHITE);
        return;
    }
    /* 100ms 늦은 시점을 두 스냅샷 사이에서 보간한다 */
    uint32_t renderMs = nowMs - INTERP_DELAY_MS;
    const Snapshot *a = &game->snaps[0];
    const Snapshot *b = &game->snaps[game->snapCount - 1];
    float t = 1.0f;
    for (int i = 0; i + 1 < game->snapCount; ++i) {
        const Snapshot *s0 = &game->snaps[i];
        const Snapshot *s1 = &game->snaps[i + 1];
        if ((int32_t)(renderMs - s0->recvMs) >= 0 && (int32_t)(s1->recvMs - renderMs) > 0) {
            a = s0;
            b = s1;
            t = (float)(renderMs - s0->recvMs) / (float)(s1->recvMs - s0->recvMs);
            break;
        }
    }
    if (game->snapCount == 1 || (int32_t)(renderMs - b->recvMs) >= 0) {
        a = b;
        t = 1.0f;
    } else if ((int32_t)(renderMs - game->snaps[0].recvMs) < 0) {
        a = b = &game->snaps[0];
        t = 1.0f;
    }
    draw_items(renderer, b);
    if (nowMs - game->markerMs < CLICK_MARKER_MS) {
        /* 클릭 지점 표시: 클릭 즉시 보이고 0.4초 동안 줄어든다 */
        int r = 14 - (int)(10 * (nowMs - game->markerMs) / CLICK_MARKER_MS);
        ui_draw_circle(renderer, S(game->marker.x), S(game->marker.y), r, UI_GREEN, 2);
    }
    draw_projectiles(renderer, a, b, t);
    draw_players(game, renderer, client, a, b, t);
    draw_hud(game, renderer, client, &game->snaps[game->snapCount - 1], nowMs);
}
