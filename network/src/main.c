#include "font.h"
#include "game.h"
#include "room_client.h"
#include "room_server.h"
#include "ui.h"

#include <arpa/inet.h>
#include <sys/resource.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG_LEN 128
#define LOG_SHOW_MS 6000
#define MOVE_HOLD_MS 100    /* 누른 채 이동할 때 목표를 다시 보내는 간격 */
#define MOVE_HOLD_MIN_PX 8  /* 커서가 이만큼 움직였을 때만 다시 보낸다 */

/* 클라이언트 화면 (씬) */
typedef enum Scene { TITLE, CREATE_ROOM, LOBBY, ROOM_WAIT, IN_GAME, RESULT } Scene;

typedef enum PendingAction { ACTION_NONE, ACTION_CREATE, ACTION_LOBBY } PendingAction;

/* 프로그램 전체 상태 (main()의 정적 지역 변수) */
typedef struct App {
    SDL_Window *window;
    SDL_Renderer *renderer;
    bool running;
    bool isServer;
    const char *host;
    uint16_t port;
    Scene scene;
    char playerName[NAME_LEN];
    int characterId;
    bool characterPopup;
    char roomNameInput[NAME_LEN];
    GameMode selectedMode;
    PendingAction pending;
    bool waiting; /* 서버 응답 대기 중이면 버튼을 막는다 */
    bool moveHeld; /* 경기 중 좌클릭을 누르고 있는 동안 커서를 따라 이동 */
    uint32_t lastMoveMs;
    int lastMoveX;
    int lastMoveY;
    char logLine[LOG_LEN];
    uint32_t logMs;
    RoomClient client;
    RoomServer server;
    Game game;
} App;

static void usage(const char *program)
{
    printf("Usage: %s [--server | --client] [--ip=IPv4]\n", program);
    printf("Default: client, --ip > TCP_ROOM_HOST > 127.0.0.1. Port: TCP_ROOM_PORT or %d.\n", ROOM_PORT);
    printf("Server: matchmaking + game server. Client: Mirror Arena game.\n");
}

/* 기록 저장 1번에 걸리게 할 시간. SAVE_DELAY_MS 환경 변수(0~10000)로 바꿀 수 있다. */
static int read_save_delay(void)
{
    const char *text = getenv("SAVE_DELAY_MS");
    int delay;
    if (text != NULL && parse_int(text, &delay) && delay >= 0 && delay <= 10000) {
        return delay;
    }
    return SAVE_DELAY_DEFAULT_MS;
}

/* 저장 스레드 사용 여부. 기본은 사용, SAVE_THREAD=0이면 예전처럼 메인 스레드에서 저장한다 (비교 실험용). */
static bool read_save_thread(void)
{
    const char *text = getenv("SAVE_THREAD");
    return !(text != NULL && strcmp(text, "0") == 0);
}

/* 접속자 MAX_CLIENTS명 + 리스닝·UDP·epoll·X11 소켓을 열 수 있게 프로세스의 파일 개수 제한을 올린다.
 * 기본 제한이 1024인 환경이 많아 그대로 두면 1000명 근처에서 accept가 실패한다. */
static void raise_fd_limit(void)
{
    struct rlimit lim;
    rlim_t want = (rlim_t)MAX_CLIENTS + 64;
    if (getrlimit(RLIMIT_NOFILE, &lim) != 0 || lim.rlim_cur >= want) {
        return;
    }
    lim.rlim_cur = (lim.rlim_max == RLIM_INFINITY || lim.rlim_max >= want) ? want : lim.rlim_max;
    setrlimit(RLIMIT_NOFILE, &lim);
    if (lim.rlim_cur < want) {
        fprintf(stderr, "warning: open file limit is %lu; run 'ulimit -n %lu' before the server.\n",
                (unsigned long)lim.rlim_cur, (unsigned long)want);
    }
}

static void set_log(App *app, const char *text)
{
    snprintf(app->logLine, sizeof(app->logLine), "%s", text);
    app->logMs = SDL_GetTicks();
}

static void send_fmt(App *app, const char *fmt, ...)
{
    char line[TCP_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    room_client_send(&app->client, line);
}

/* ---------- 레이아웃 (입력과 그리기가 같은 사각형을 쓴다) ---------- */

static const SDL_Rect TITLE_NAME = {490, 270, 300, 44};
static const SDL_Rect TITLE_CHAR = {490, 330, 300, 44};
static const SDL_Rect TITLE_CREATE = {490, 410, 300, 50};
static const SDL_Rect TITLE_LOBBY = {490, 474, 300, 50};
static const SDL_Rect POPUP = {390, 200, 500, 300};
static const SDL_Rect CREATE_NAME = {440, 230, 400, 44};
static const SDL_Rect CREATE_CONFIRM = {440, 420, 190, 50};
static const SDL_Rect CREATE_CANCEL = {650, 420, 190, 50};
static const SDL_Rect LOBBY_REFRESH = {900, 150, 180, 50};
static const SDL_Rect LOBBY_BACK = {900, 214, 180, 50};
static const SDL_Rect ROOM_READY = {880, 170, 220, 50};
static const SDL_Rect ROOM_TEAM = {880, 234, 220, 50};
static const SDL_Rect ROOM_LEAVE = {880, 298, 220, 50};
static const SDL_Rect RESULT_OK = {540, 600, 200, 50};

static SDL_Rect popup_option(int i)
{
    SDL_Rect r = {POPUP.x + 30 + i * 150, POPUP.y + 90, 140, 150};
    return r;
}

static SDL_Rect mode_button(int i)
{
    SDL_Rect r = {440 + i * 140, 320, 120, 50};
    return r;
}

static SDL_Rect lobby_row(int i)
{
    SDL_Rect r = {200, 150 + i * 56, 660, 50};
    return r;
}

static SDL_Rect room_row(int i)
{
    SDL_Rect r = {180, 170 + i * 60, 660, 52};
    return r;
}

/* ---------- 씬 전환 ---------- */

static void go_title(App *app)
{
    room_client_disconnect(&app->client);
    app->scene = TITLE;
    app->pending = ACTION_NONE;
    app->waiting = false;
}

static void go_lobby(App *app)
{
    app->scene = LOBBY;
    app->waiting = false;
    send_fmt(app, "REQ_LIST_ROOMS");
}

/* 이름 검사 → 접속 → REQ_ENTER_LOBBY. 결과는 EV_ENTERED / EV_FAIL로 받는다 */
static void start_connect(App *app, PendingAction action)
{
    if (app->playerName[0] == '\0') {
        set_log(app, error_message(ERR_NAME_EMPTY));
        return;
    }
    if (!player_name_valid(app->playerName)) {
        set_log(app, "NAME: 1-12 LETTERS, DIGITS, _ OR -.");
        return;
    }
    if (!room_client_connect(&app->client, app->host, app->port)) {
        set_log(app, "CANNOT CONNECT TO THE SERVER.");
        return;
    }
    send_fmt(app, "REQ_ENTER_LOBBY|%s|%d", app->playerName, app->characterId);
    app->pending = action;
    app->waiting = true;
}

/* ---------- 입력 ---------- */

static void append_char(char *buf, size_t max_len, char c)
{
    size_t len = strlen(buf);
    if (len < max_len) {
        buf[len] = c;
        buf[len + 1] = '\0';
    }
}

static void backspace(char *buf)
{
    size_t len = strlen(buf);
    if (len > 0) {
        buf[len - 1] = '\0';
    }
}

static void click_title(App *app, int x, int y)
{
    if (app->characterPopup) {
        for (int i = 0; i < CHARACTER_COUNT; ++i) {
            if (ui_point_in(popup_option(i), x, y)) {
                app->characterId = i;
                app->characterPopup = false;
            }
        }
        return;
    }
    if (app->waiting) {
        return;
    }
    if (ui_point_in(TITLE_CHAR, x, y)) {
        app->characterPopup = true;
    } else if (ui_point_in(TITLE_CREATE, x, y)) {
        start_connect(app, ACTION_CREATE);
    } else if (ui_point_in(TITLE_LOBBY, x, y)) {
        start_connect(app, ACTION_LOBBY);
    }
}

static void submit_create(App *app)
{
    char name[NAME_LEN];
    if (app->waiting) {
        return;
    }
    if (!room_name_normalize(app->roomNameInput, name, sizeof(name))) {
        set_log(app, "ENTER A ROOM NAME (1-16 CHARACTERS).");
        return;
    }
    send_fmt(app, "REQ_CREATE_ROOM|%s|%s", name, game_mode_name(app->selectedMode));
    app->waiting = true;
}

static void click_create(App *app, int x, int y)
{
    for (int i = 0; i < MODE_COUNT; ++i) {
        if (ui_point_in(mode_button(i), x, y)) {
            app->selectedMode = (GameMode)i;
        }
    }
    if (ui_point_in(CREATE_CONFIRM, x, y)) {
        submit_create(app);
    } else if (ui_point_in(CREATE_CANCEL, x, y)) {
        go_title(app);
    }
}

static void click_lobby(App *app, int x, int y)
{
    if (ui_point_in(LOBBY_REFRESH, x, y)) {
        send_fmt(app, "REQ_LIST_ROOMS");
    } else if (ui_point_in(LOBBY_BACK, x, y)) {
        go_title(app);
    } else if (!app->waiting) {
        for (int i = 0; i < app->client.roomCount; ++i) {
            if (ui_point_in(lobby_row(i), x, y)) {
                send_fmt(app, "REQ_JOIN_ROOM|%d", app->client.rooms[i].roomId);
                app->waiting = true;
            }
        }
    }
}

static void click_room(App *app, int x, int y)
{
    const PlayerInfo *me = room_client_me(&app->client);
    bool canTeam = app->client.room.mode == MODE_TEAM_2V2 && app->client.room.state == ROOM_WAITING;
    if (ui_point_in(ROOM_READY, x, y) && app->client.room.state != ROOM_PLAYING) {
        send_fmt(app, "REQ_READY");
    } else if (ui_point_in(ROOM_TEAM, x, y) && canTeam && me != NULL) {
        send_fmt(app, "REQ_CHANGE_TEAM|%d", me->team == 0 ? 1 : 0);
    } else if (ui_point_in(ROOM_LEAVE, x, y)) {
        send_fmt(app, "REQ_LEAVE_ROOM");
    }
}

static void send_move(App *app, int mx, int my)
{
    /* 내 화면에서는 바로 움직이고(예측), 서버에는 순번을 붙여 보낸다 */
    int seq = game_local_move(&app->game, mx, my);
    send_fmt(app, "REQ_MOVE|%d|%d|%d", mx, my, seq);
    app->lastMoveMs = SDL_GetTicks();
    app->lastMoveX = mx;
    app->lastMoveY = my;
}

/* 좌클릭을 누르고 있으면 MOVE_HOLD_MS마다 커서 위치로 이동 목표를 갱신한다.
 * 서버는 받은 목표로 이동시킬 뿐이므로 서버 쪽 예측은 필요 없다. */
static void update_held_move(App *app)
{
    int sx;
    int sy;
    int mx;
    int my;
    if (!app->moveHeld || SDL_GetTicks() - app->lastMoveMs < MOVE_HOLD_MS) {
        return;
    }
    SDL_GetMouseState(&sx, &sy);
    game_screen_to_map(sx, sy, &mx, &my);
    if (abs(mx - app->lastMoveX) + abs(my - app->lastMoveY) >= MOVE_HOLD_MIN_PX) {
        send_move(app, mx, my);
    }
}

/* 경기 중 키보드·마우스 입력 → REQ_MOVE / REQ_FIRE / REQ_BLINK */
static void read_game_input(App *app, const SDL_Event *event)
{
    int mx;
    int my;
    int sx;
    int sy;
    if (event->type == SDL_MOUSEBUTTONDOWN && event->button.button == SDL_BUTTON_LEFT) {
        game_screen_to_map(event->button.x, event->button.y, &mx, &my);
        send_move(app, mx, my);
        app->moveHeld = true;
    } else if (event->type == SDL_MOUSEBUTTONUP && event->button.button == SDL_BUTTON_LEFT) {
        app->moveHeld = false;
    } else if (event->type == SDL_KEYDOWN && !event->key.repeat) {
        SDL_Keycode key = event->key.keysym.sym;
        SDL_GetMouseState(&sx, &sy);
        game_screen_to_map(sx, sy, &mx, &my);
        if (key == SDLK_q) {
            send_fmt(app, "REQ_FIRE|%d|%d", mx, my);
        } else if (key == SDLK_f || key == SDLK_d) {
            game_local_blink(&app->game, mx, my);
            send_fmt(app, "REQ_BLINK|%d|%d", mx, my);
        } else if (key == SDLK_ESCAPE) {
            send_fmt(app, "REQ_LEAVE_ROOM");
        }
    }
}

static void handle_escape(App *app)
{
    switch (app->scene) {
    case TITLE:
        if (app->characterPopup) {
            app->characterPopup = false;
        } else {
            app->running = false;
        }
        break;
    case CREATE_ROOM:
    case LOBBY:
        go_title(app);
        break;
    case ROOM_WAIT:
        send_fmt(app, "REQ_LEAVE_ROOM");
        break;
    case RESULT:
        app->scene = ROOM_WAIT;
        break;
    case IN_GAME:
        break;
    }
}

/* UI 입력 (텍스트 입력, 버튼 클릭, Esc) */
static void input(App *app, const SDL_Event *event)
{
    if (event->type == SDL_QUIT) {
        app->running = false;
        return;
    }
    if (app->isServer) {
        if (event->type == SDL_KEYDOWN && event->key.keysym.sym == SDLK_ESCAPE) {
            app->running = false;
        }
        return;
    }
    if (app->scene == IN_GAME) {
        read_game_input(app, event);
        return;
    }
    if (event->type == SDL_KEYDOWN) {
        SDL_Keycode key = event->key.keysym.sym;
        if (key == SDLK_ESCAPE) {
            handle_escape(app);
        } else if (key == SDLK_BACKSPACE) {
            if (app->scene == TITLE && !app->waiting) {
                backspace(app->playerName);
            } else if (app->scene == CREATE_ROOM) {
                backspace(app->roomNameInput);
            }
        } else if (key == SDLK_RETURN || key == SDLK_KP_ENTER) {
            if (app->scene == CREATE_ROOM) {
                submit_create(app);
            } else if (app->scene == RESULT) {
                app->scene = ROOM_WAIT;
            }
        }
    } else if (event->type == SDL_TEXTINPUT) {
        for (const char *p = event->text.text; *p != '\0'; ++p) {
            if (app->scene == TITLE && !app->waiting && !app->characterPopup && player_name_char_ok(*p)) {
                append_char(app->playerName, PLAYER_NAME_MAX, *p);
            } else if (app->scene == CREATE_ROOM && room_name_char_ok(*p)) {
                append_char(app->roomNameInput, ROOM_NAME_MAX, *p);
            }
        }
    } else if (event->type == SDL_MOUSEBUTTONDOWN && event->button.button == SDL_BUTTON_LEFT) {
        int x = event->button.x;
        int y = event->button.y;
        switch (app->scene) {
        case TITLE:
            click_title(app, x, y);
            break;
        case CREATE_ROOM:
            click_create(app, x, y);
            break;
        case LOBBY:
            click_lobby(app, x, y);
            break;
        case ROOM_WAIT:
            click_room(app, x, y);
            break;
        case RESULT:
            if (ui_point_in(RESULT_OK, x, y)) {
                app->scene = ROOM_WAIT;
            }
            break;
        case IN_GAME:
            break;
        }
    }
}

/* ---------- 갱신: 네트워크 처리와 이벤트에 따른 씬 전환 ---------- */

static void handle_event(App *app, ClientEvent ev)
{
    RoomClient *c = &app->client;
    switch (ev) {
    case EV_ENTERED:
        app->waiting = false;
        if (app->pending == ACTION_CREATE) {
            app->scene = CREATE_ROOM;
        } else {
            go_lobby(app);
        }
        app->pending = ACTION_NONE;
        break;
    case EV_ROOM_JOINED:
        app->waiting = false;
        app->scene = ROOM_WAIT;
        break;
    case EV_ROOM_LEFT:
        go_lobby(app);
        break;
    case EV_GAME_START:
        game_init(&app->game, c->room.mode, c->myPlayerId);
        app->scene = IN_GAME;
        break;
    case EV_GAME_END:
        app->scene = RESULT;
        break;
    case EV_FAIL:
        app->waiting = false;
        set_log(app, error_message(c->lastError));
        if (c->lastFailType == REQ_ENTER_LOBBY) {
            go_title(app);
        } else if (c->lastFailType == REQ_JOIN_ROOM) {
            send_fmt(app, "REQ_LIST_ROOMS"); /* 목록을 다시 요청한다 */
        }
        break;
    case EV_DISCONNECTED:
        set_log(app, "CONNECTION TO THE SERVER WAS LOST.");
        go_title(app);
        break;
    default:
        break;
    }
}

static void update(App *app, float seconds)
{
    ClientEvent ev;
    if (app->isServer) {
        room_server_update(&app->server, SDL_GetTicks());
        return;
    }
    room_client_update(&app->client);
    while ((ev = room_client_poll_event(&app->client)) != EV_NONE) {
        handle_event(app, ev);
    }
    if (app->scene == IN_GAME) {
        update_held_move(app);
        game_update(&app->game, seconds);
    } else {
        app->moveHeld = false;
    }
}

/* ---------- 그리기 ---------- */

static void draw_header(App *app, const char *title)
{
    font_draw_centered(app->renderer, title, GAME_WIDTH / 2, 50, 4, UI_WHITE);
}

static void render_title(App *app)
{
    SDL_Renderer *r = app->renderer;
    char text[64];
    font_draw_centered(r, "MIRROR ARENA", GAME_WIDTH / 2, 110, 7, UI_YELLOW);
    font_draw(r, "NAME", TITLE_NAME.x - 80, TITLE_NAME.y + 14, 2, UI_GRAY);
    ui_draw_textbox(r, TITLE_NAME, app->playerName, !app->characterPopup && !app->waiting);
    snprintf(text, sizeof(text), "CHARACTER: %s", ui_character_name(app->characterId));
    ui_draw_button(r, TITLE_CHAR, text, false, !app->waiting);
    ui_fill_circle(r, TITLE_CHAR.x + TITLE_CHAR.w + 30, TITLE_CHAR.y + 22, 16, ui_character_color(app->characterId));
    ui_draw_button(r, TITLE_CREATE, "CREATE ROOM", false, !app->waiting);
    ui_draw_button(r, TITLE_LOBBY, "JOIN LOBBY", false, !app->waiting);
    snprintf(text, sizeof(text), "SERVER %s:%u   ESC: QUIT", app->host, (unsigned)app->port);
    font_draw_centered(r, text, GAME_WIDTH / 2, 560, 2, UI_GRAY);
    if (app->waiting) {
        font_draw_centered(r, "CONNECTING...", GAME_WIDTH / 2, 600, 2, UI_CYAN);
    }
    if (app->characterPopup) {
        ui_fill_rect(r, (SDL_Rect){0, 0, GAME_WIDTH, GAME_HEIGHT}, (SDL_Color){0, 0, 0, 160});
        ui_fill_rect(r, POPUP, UI_DARK);
        ui_frame_rect(r, POPUP, UI_GRAY, 2);
        font_draw_centered(r, "SELECT CHARACTER", POPUP.x + POPUP.w / 2, POPUP.y + 30, 3, UI_WHITE);
        for (int i = 0; i < CHARACTER_COUNT; ++i) {
            SDL_Rect o = popup_option(i);
            ui_fill_rect(r, o, (SDL_Color){45, 50, 66, 255});
            ui_frame_rect(r, o, i == app->characterId ? UI_YELLOW : UI_GRAY, 2);
            ui_fill_circle(r, o.x + o.w / 2, o.y + 55, 30, ui_character_color(i));
            font_draw_centered(r, ui_character_name(i), o.x + o.w / 2, o.y + 110, 2, UI_WHITE);
        }
        font_draw_centered(r, "SAME STATS, DIFFERENT COLOR.  ESC: CLOSE", POPUP.x + POPUP.w / 2, POPUP.y + 265, 1,
                           UI_GRAY);
    }
}

static void render_create(App *app)
{
    SDL_Renderer *r = app->renderer;
    char text[64];
    draw_header(app, "CREATE ROOM");
    font_draw(r, "ROOM NAME", CREATE_NAME.x, CREATE_NAME.y - 26, 2, UI_GRAY);
    ui_draw_textbox(r, CREATE_NAME, app->roomNameInput, true);
    font_draw(r, "MODE", CREATE_NAME.x, mode_button(0).y - 26, 2, UI_GRAY);
    for (int i = 0; i < MODE_COUNT; ++i) {
        ui_draw_button(r, mode_button(i), game_mode_label((GameMode)i), (int)app->selectedMode == i, true);
    }
    snprintf(text, sizeof(text), "PLAYERS: %d (SET BY MODE)", game_mode_max_players(app->selectedMode));
    font_draw(r, text, CREATE_NAME.x, 384, 2, UI_GRAY);
    ui_draw_button(r, CREATE_CONFIRM, "CREATE", false, !app->waiting);
    ui_draw_button(r, CREATE_CANCEL, "CANCEL", false, true);
}

static void render_lobby(App *app)
{
    SDL_Renderer *r = app->renderer;
    char text[96];
    draw_header(app, "LOBBY");
    if (app->client.roomCount == 0) {
        font_draw(r, "NO ROOMS YET. CREATE ONE FROM THE TITLE.", 200, 170, 2, UI_GRAY);
    }
    for (int i = 0; i < app->client.roomCount; ++i) {
        const RoomInfo *ri = &app->client.rooms[i];
        SDL_Rect row = lobby_row(i);
        bool open = ri->state == ROOM_WAITING && ri->curPlayers < ri->maxPlayers;
        ui_fill_rect(r, row, open ? (SDL_Color){55, 75, 130, 255} : (SDL_Color){45, 48, 58, 255});
        snprintf(text, sizeof(text), "%-16s %-6s %d/%d", ri->name, game_mode_label(ri->mode), ri->curPlayers,
                 ri->maxPlayers);
        font_draw(r, text, row.x + 14, row.y + 17, 2, UI_WHITE);
        font_draw(r, room_state_name(ri->state), row.x + row.w - 14 - font_text_width(room_state_name(ri->state), 2),
                  row.y + 17, 2, open ? UI_GREEN : UI_ORANGE);
    }
    ui_draw_button(r, LOBBY_REFRESH, "REFRESH", false, true);
    ui_draw_button(r, LOBBY_BACK, "BACK", false, true);
}

static void render_room(App *app)
{
    SDL_Renderer *r = app->renderer;
    const RoomClient *c = &app->client;
    const PlayerInfo *me = room_client_me(c);
    char text[96];
    draw_header(app, c->room.name);
    snprintf(text, sizeof(text), "MODE %s   %s", game_mode_label(c->room.mode), room_state_name(c->room.state));
    font_draw_centered(r, text, GAME_WIDTH / 2, 100, 2, UI_GRAY);
    for (int i = 0; i < c->room.maxPlayers && i < MAX_ROOM_PLAYERS; ++i) {
        SDL_Rect row = room_row(i);
        ui_fill_rect(r, row, (SDL_Color){45, 50, 66, 255});
        if (i >= c->playerCount) {
            font_draw(r, "EMPTY", row.x + 60, row.y + 18, 2, UI_GRAY);
            continue;
        }
        const PlayerInfo *p = &c->players[i];
        ui_fill_circle(r, row.x + 28, row.y + 26, 14, ui_character_color(p->characterId));
        snprintf(text, sizeof(text), "%s%s", p->name, p->playerId == c->hostId ? " (HOST)" : "");
        font_draw(r, text, row.x + 60, row.y + 18, 2, p->playerId == c->myPlayerId ? UI_YELLOW : UI_WHITE);
        snprintf(text, sizeof(text), "TEAM %d", p->team + 1);
        font_draw(r, text, row.x + 380, row.y + 18, 2, UI_CYAN);
        font_draw(r, p->ready ? "READY" : "-", row.x + 540, row.y + 18, 2, p->ready ? UI_GREEN : UI_GRAY);
    }
    bool playing = c->room.state == ROOM_PLAYING;
    ui_draw_button(r, ROOM_READY, me != NULL && me->ready ? "CANCEL READY" : "READY", me != NULL && me->ready,
                   !playing);
    if (c->room.mode == MODE_TEAM_2V2) {
        ui_draw_button(r, ROOM_TEAM, "SWITCH TEAM", false, c->room.state == ROOM_WAITING);
    }
    ui_draw_button(r, ROOM_LEAVE, "LEAVE", false, true);
    if (c->room.state == ROOM_STARTING && c->countdown > 0) {
        snprintf(text, sizeof(text), "%d", c->countdown);
        font_draw_centered(r, "STARTING IN", GAME_WIDTH / 2, 500, 3, UI_WHITE);
        font_draw_centered(r, text, GAME_WIDTH / 2, 540, 10, UI_YELLOW);
    } else if (c->playerCount < c->room.maxPlayers) {
        font_draw_centered(r, "WAITING FOR PLAYERS...", GAME_WIDTH / 2, 520, 2, UI_GRAY);
    } else {
        font_draw_centered(r, "ALL PLAYERS READY TO START", GAME_WIDTH / 2, 520, 2, UI_GRAY);
    }
}

static void render_result(App *app)
{
    SDL_Renderer *r = app->renderer;
    const GameResult *res = &app->client.result;
    char text[96];
    int myTeam = -1;
    for (int i = 0; i < res->count; ++i) {
        if (res->players[i].playerId == app->client.myPlayerId) {
            myTeam = res->players[i].team;
        }
    }
    const char *title = res->winnerTeam < 0 ? "DRAW" : (res->winnerTeam == myTeam ? "VICTORY" : "DEFEAT");
    font_draw_centered(r, title, GAME_WIDTH / 2, 60, 8, res->winnerTeam == myTeam ? UI_YELLOW : UI_WHITE);
    if (res->teamCount == 2) {
        snprintf(text, sizeof(text), "TEAM 1  %d : %d  TEAM 2", res->teamScore[0], res->teamScore[1]);
        font_draw_centered(r, text, GAME_WIDTH / 2, 150, 3, UI_WHITE);
    }
    font_draw(r, "PLAYER        TEAM  KILLS  DEATHS", 330, 220, 2, UI_GRAY);
    for (int i = 0; i < res->count; ++i) {
        const PlayerResult *p = &res->players[i];
        snprintf(text, sizeof(text), "%-12s  %4d  %5d  %6d", p->name, p->team + 1, p->kills, p->deaths);
        font_draw(r, text, 330, 260 + i * 34, 2, p->playerId == app->client.myPlayerId ? UI_YELLOW : UI_WHITE);
    }
    ui_draw_button(r, RESULT_OK, "OK", false, true);
}

static void render_server(App *app)
{
    SDL_Renderer *r = app->renderer;
    const RoomServer *s = &app->server;
    char text[128];
    int row = 0;
    snprintf(text, sizeof(text), "SERVER LISTENING ON PORT %u", (unsigned)app->port);
    font_draw(r, text, 40, 40, 3, UI_YELLOW);
    snprintf(text, sizeof(text), "CLIENTS: %d / %d  (LOBBY %d)", room_server_client_count(s), MAX_CLIENTS,
             room_server_entered_count(s));
    font_draw(r, text, 40, 90, 2, UI_WHITE);
    /* 3주차 측정값: 루프 간격이 길어지면 그만큼 모든 경기가 멈춘다 */
    snprintf(text, sizeof(text), "LOOP GAP MAX %d MS (1S)   EPOLL FDS %d   EVENTS %d", s->gapShownMs,
             s->epollFdCount, s->lastEventCount);
    font_draw(r, text, 40, 120, 2, s->gapShownMs > 100 ? UI_RED : UI_GRAY);
    snprintf(text, sizeof(text), "SAVES %d (LAST %d MS, QUEUED %d)   %s", s->savedCount, s->lastSaveMs,
             s->saveQueued, s->records.started ? "SAVE THREAD" : "SINGLE THREAD");
    font_draw(r, text, 40, 142, 2, UI_GRAY);
    font_draw(r, "ROOMS", 40, 174, 2, UI_GRAY);
    for (int i = 0; i < MAX_ROOMS; ++i) {
        const Room *room = &s->rooms[i];
        if (room->roomId < 0) {
            continue;
        }
        snprintf(text, sizeof(text), "#%d %-16s %-6s %d/%d %s", room->roomId, room->name, game_mode_label(room->mode),
                 room->playerCount, room->maxPlayers, room_state_name(room->state));
        font_draw(r, text, 40, 202 + row * 28, 2, UI_WHITE);
        ++row;
    }
    font_draw(r, "ESC: STOP SERVER", 40, GAME_HEIGHT - 40, 2, UI_GRAY);
}

static void render(App *app)
{
    SDL_Renderer *r = app->renderer;
    SDL_SetRenderDrawColor(r, 20, 24, 32, 255);
    SDL_RenderClear(r);
    if (app->isServer) {
        render_server(app);
    } else {
        switch (app->scene) {
        case TITLE:
            render_title(app);
            break;
        case CREATE_ROOM:
            render_create(app);
            break;
        case LOBBY:
            render_lobby(app);
            break;
        case ROOM_WAIT:
            render_room(app);
            break;
        case IN_GAME:
            game_draw(&app->game, r, &app->client, SDL_GetTicks());
            break;
        case RESULT:
            render_result(app);
            break;
        }
        /* 오류 표시줄: 최신 오류 1줄 */
        if (app->logLine[0] != '\0' && SDL_GetTicks() - app->logMs < LOG_SHOW_MS) {
            ui_fill_rect(r, (SDL_Rect){0, GAME_HEIGHT - 34, GAME_WIDTH, 34}, (SDL_Color){60, 20, 20, 220});
            font_draw(r, app->logLine, 16, GAME_HEIGHT - 26, 2, UI_RED);
        }
    }
    SDL_RenderPresent(r);
}

/* ---------- 초기화·종료 ---------- */

static bool init_app(App *app)
{
    const char *mode = app->isServer ? "SERVER" : "CLIENT";
    char title[160];
    if (setenv("SDL_VIDEODRIVER", "x11", 1) != 0 || setenv("LIBGL_ALWAYS_INDIRECT", "1", 1) != 0 ||
        SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "opengl", SDL_HINT_OVERRIDE) == SDL_FALSE ||
        SDL_Init(SDL_INIT_VIDEO) != 0) {
        fprintf(stderr, "SDL/OpenGL initialization failed: %s\n", SDL_GetError());
        return false;
    }
    snprintf(title, sizeof(title), "MIRROR ARENA | %s", mode);
    app->window = SDL_CreateWindow(title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, GAME_WIDTH, GAME_HEIGHT,
                                   SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN);
    if (app->window != NULL) {
        app->renderer = SDL_CreateRenderer(app->window, -1, SDL_RENDERER_ACCELERATED);
    }
    if (app->renderer == NULL) {
        fprintf(stderr, "OpenGL renderer failed: %s\nCheck SSH X11 and VcXsrv Native opengl.\n", SDL_GetError());
        return false;
    }
    SDL_SetRenderDrawBlendMode(app->renderer, SDL_BLENDMODE_BLEND);
    if (!font_init(app->renderer)) {
        fprintf(stderr, "Font texture failed: %s\n", SDL_GetError());
        return false;
    }
    if (app->isServer) {
        /* 3주차: 경기가 끝날 때와 DEMO_SAVE 요청마다 기록을 남긴다 (run.sh가 프로젝트 폴더에서 실행) */
        record_init(&app->server.records, "game_records.txt", read_save_delay(), read_save_thread());
        app->server.statLog = true;
        raise_fd_limit();
        if (!room_server_start(&app->server, app->port)) {
            fprintf(stderr, "Cannot listen on port %u.\n", (unsigned)app->port);
            return false;
        }
        printf("Mode: SERVER | listening on port %u | max clients %d | save delay %d ms (SAVE_DELAY_MS) | %s\n",
               (unsigned)app->port, MAX_CLIENTS, app->server.records.delayMs,
               app->server.records.started ? "save thread (SAVE_THREAD=0 to disable)" : "single-thread save");
    } else {
        room_client_init(&app->client);
        app->client.onGameMessage = game_on_message;
        app->client.gameContext = &app->game;
        app->scene = TITLE;
        SDL_StartTextInput();
        printf("Mode: CLIENT | server %s:%u\n", app->host, (unsigned)app->port);
    }
    fflush(stdout);
    app->running = true;
    return true;
}

static void destroy_app(App *app)
{
    if (app->isServer) {
        room_server_stop(&app->server);
    } else {
        room_client_disconnect(&app->client);
    }
    font_free();
    if (app->renderer != NULL) {
        SDL_DestroyRenderer(app->renderer);
    }
    if (app->window != NULL) {
        SDL_DestroyWindow(app->window);
    }
    SDL_Quit();
}

int main(int argc, char **argv)
{
    static App app; /* 송수신 버퍼가 커서 스택 대신 정적 영역에 둔다 */
    int role_selected = 0;
    int result = EXIT_FAILURE;
    const char *host = NULL;
    const char *port_env;
    struct in_addr address;
    Uint32 previous_time;

    /* 실행 설정을 읽는다 */
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return EXIT_SUCCESS;
        } else if (!role_selected &&
                   (strcmp(argv[i], "--server") == 0 || strcmp(argv[i], "--client") == 0)) {
            app.isServer = strcmp(argv[i], "--server") == 0;
            role_selected = 1;
        } else if (host == NULL && strncmp(argv[i], "--ip=", 5) == 0) {
            host = argv[i] + 5;
        } else if (host == NULL && strcmp(argv[i], "--ip") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else {
            usage(argv[0]);
            return EXIT_FAILURE;
        }
    }
    if (app.isServer && host != NULL) {
        fprintf(stderr, "--ip is a client option.\n");
        return EXIT_FAILURE;
    }
    if (host == NULL) {
        host = getenv("TCP_ROOM_HOST");
        if (host == NULL || host[0] == '\0') {
            host = "127.0.0.1";
        }
    }
    if (!app.isServer &&
        (inet_pton(AF_INET, host, &address) != 1 || address.s_addr == htonl(INADDR_ANY) ||
         address.s_addr == htonl(INADDR_BROADCAST) || IN_MULTICAST(ntohl(address.s_addr)))) {
        fprintf(stderr, "Use a numeric server IPv4 address.\n");
        return EXIT_FAILURE;
    }
    app.host = host;
    app.port = ROOM_PORT;
    port_env = getenv("TCP_ROOM_PORT");
    if (port_env != NULL && port_env[0] != '\0') {
        int port;
        if (!parse_int(port_env, &port) || port <= 0 || port > 65535) {
            fprintf(stderr, "TCP_ROOM_PORT must be 1-65535.\n");
            return EXIT_FAILURE;
        }
        app.port = (uint16_t)port;
    }

    /* SSH X11 환경에서 OpenGL 창과 렌더러를 준비한다. */
    if (getenv("DISPLAY") == NULL || !*getenv("DISPLAY")) {
        fprintf(stderr, "DISPLAY is empty. Start Windows X server and reconnect with ssh -Y.\n");
        return EXIT_FAILURE;
    }
    if (init_app(&app)) {
        result = EXIT_SUCCESS;
        previous_time = SDL_GetTicks();
        /* 입력 처리 -> 네트워크·상태 갱신 -> 화면 표시를 반복한다. */
        while (app.running) {
            SDL_Event event;
            Uint32 now = SDL_GetTicks();
            float seconds = (now - previous_time) / 1000.0f;
            previous_time = now;
            if (seconds > 0.05f) {
                seconds = 0.05f;
            }
            while (SDL_PollEvent(&event)) {
                input(&app, &event);
            }
            if (!app.running) {
                break;
            }
            update(&app, seconds);
            render(&app);
            SDL_Delay(app.isServer ? 5 : 10);
        }
    }
    destroy_app(&app);
    return result;
}
