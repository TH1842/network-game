#ifndef GAME_H
#define GAME_H

/* 클라이언트 경기 화면: 스냅샷 수신·보간, 맵·플레이어·HUD 그리기 */

#include "match.h"
#include "room_client.h"

#include <SDL2/SDL.h>
#include <stdbool.h>
#include <stdint.h>

#define GAME_WIDTH 1280
#define GAME_HEIGHT 720
#define VIEW_SCALE 0.8f
#define SNAP_HISTORY 8
#define KILL_LOG 4
#define KILL_LOG_MS 5000
#define INTERP_DELAY_MS 100
#define SEQ_HISTORY 64         /* 보낸 REQ_MOVE 시각을 기억하는 개수 */
#define PREDICT_SNAP_DIST 80.0f /* 예측과 서버 위치가 이보다 멀면 바로 맞춘다 */
#define PREDICT_CORRECT 0.2f   /* 스냅샷마다 남은 오차를 줄이는 비율 */
#define CLICK_MARKER_MS 400

typedef struct SnapPlayer {
    int id;
    int team;
    int character;
    int x;
    int y;
    int hp;
    bool alive;
    int respawnMs;
    int qCdMs;
    int blinkCdMs;
    int speedMs;
    int attackMs;
    int protectMs;
    int kills;
    int deaths;
    int moveSeq; /* 서버가 마지막으로 적용한 내 REQ_MOVE 순번 */
} SnapPlayer;

typedef struct SnapProj {
    int id;
    int owner;
    int x;
    int y;
} SnapProj;

typedef struct SnapItem {
    int id;
    ItemType type;
    int x;
    int y;
} SnapItem;

/* RES_SNAPSHOT 한 개 */
typedef struct Snapshot {
    uint32_t recvMs;
    int tick;
    int timeLeftMs;
    bool suddenDeath;
    int playerCount;
    SnapPlayer players[MAX_ROOM_PLAYERS];
    int projCount;
    SnapProj projs[MAX_PROJECTILES];
    int itemCount;
    SnapItem items[MAX_ITEMS];
    int teamCount;
    int teamScore[MAX_ROOM_PLAYERS];
} Snapshot;

typedef struct KillLog {
    int killer;
    int victim;
    uint32_t timeMs;
} KillLog;

/* 경기 화면 상태 */
typedef struct Game {
    GameMode mode;
    int myId;
    Snapshot snaps[SNAP_HISTORY];
    int snapCount;
    KillLog kills[KILL_LOG];
    int killCount;
    float faceX[MAX_ROOM_PLAYERS];
    float faceY[MAX_ROOM_PLAYERS];
    /* 내 캐릭터 예측: 클릭 즉시 로컬에서 움직이고 스냅샷으로 보정한다 */
    bool predicting;
    Vec2 predPos;
    Vec2 predTarget;
    bool predMoving;
    Vec2 predFace;
    int moveSeq;                   /* 마지막으로 보낸 REQ_MOVE 순번 */
    uint32_t sentMs[SEQ_HISTORY];  /* 순번별 보낸 시각 */
    int lastAck;                   /* 서버가 적용했다고 알린 순번 */
    float latencyMs;               /* 보낸 뒤 적용 확인까지 걸린 시간 (평균) */
    uint32_t localBlinkMs;
    Vec2 marker;                   /* 클릭 지점 표시 */
    uint32_t markerMs;
    /* 3주차 측정: 스냅샷 도착 간격 (정상 50ms, 서버가 멈추면 길어진다) */
    uint32_t gapWindowStartMs;
    int gapWindowMaxMs;            /* 이번 1초 동안 가장 긴 간격 */
    int gapShownMs;                /* 지난 1초의 값 (화면 표시) */
} Game;

void game_init(Game *game, GameMode mode, int myId);
int game_local_move(Game *game, int mx, int my);
bool game_local_blink(Game *game, int mx, int my);
void game_update(Game *game, float seconds);
void game_on_message(void *ctx, MsgType type, char **fields, int count);
void game_draw(Game *game, SDL_Renderer *renderer, const RoomClient *client, uint32_t nowMs);
void game_screen_to_map(int sx, int sy, int *mx, int *my);

#endif
