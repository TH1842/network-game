#ifndef MATCH_H
#define MATCH_H

/* 서버 권한 경기 시뮬레이션 (게임 기획서 v0.3 5~13절). SDL을 쓰지 않는다. */

#include "room_protocol.h"

#include <stdbool.h>
#include <stddef.h>

#define MAP_W 1600
#define MAP_H 900
#define MATCH_TICK_MS 50
#define MAX_HP 120
#define MOVE_SPEED 300.0f
#define SPEED_BUFF_MUL 1.3f
#define PLAYER_RADIUS 20.0f
#define PROJ_SPEED 1000.0f
#define PROJ_RANGE 800.0f
#define PROJ_RADIUS 8.0f
#define PROJ_DAMAGE 40
#define PROJ_DAMAGE_BUFFED 60
#define Q_COOLDOWN_MS 3000
#define BLINK_RANGE 220.0f
#define BLINK_COOLDOWN_MS 10000
#define RESPAWN_MS 4000
#define PROTECT_MS 2000
#define SAFE_SPAWN_DIST 400.0f
#define ITEM_INTERVAL_MS 15000
#define ITEM_LIFETIME_MS 20000
#define ITEM_PICKUP_DIST 24.0f
#define ITEM_HEAL_AMOUNT 40
#define SPEED_BUFF_MS 6000
#define ATTACK_BUFF_MS 8000
#define SUDDEN_DEATH_MS 30000
#define MAX_ITEMS 3
#define MAX_PROJECTILES 64
#define MAX_KILL_EVENTS 16
#define OBSTACLE_COUNT 4
#define ITEM_SPAWN_COUNT 5
#define OBSTACLE_SIZE 120.0f

typedef enum ItemType { ITEM_HEAL, ITEM_SPEED, ITEM_ATTACK } ItemType;

typedef struct Vec2 {
    float x;
    float y;
} Vec2;

/* 경기 참가자 한 명 */
typedef struct MatchPlayer {
    int id;
    int team;
    int character;
    bool active;   /* false = 중도 이탈 */
    Vec2 pos;
    Vec2 target;
    bool moving;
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
    bool hasMove;
    Vec2 moveTo;
    int pendingMoveSeq; /* 아직 적용 안 된 REQ_MOVE의 순번 */
    int lastMoveSeq;    /* 마지막으로 적용한 REQ_MOVE 순번 (스냅샷으로 알림) */
    bool hasFire;
    Vec2 fireAt;
    bool hasBlink;
    Vec2 blinkAt;
} MatchPlayer;

typedef struct Projectile {
    bool active;
    int id;
    int owner;
    int ownerTeam;
    int damage;
    Vec2 pos;
    Vec2 dir;
    float traveled;
} Projectile;

typedef struct Item {
    bool active;
    int id;
    ItemType type;
    int spawnIndex;
    int ageMs;
} Item;

typedef struct KillEvent {
    int killer;
    int victim;
} KillEvent;

/* 경기 하나의 전체 상태 */
typedef struct Match {
    GameMode mode;
    int teamCount;
    MatchPlayer players[MAX_ROOM_PLAYERS];
    int playerCount;
    Projectile projectiles[MAX_PROJECTILES];
    Item items[MAX_ITEMS];
    int teamScore[MAX_ROOM_PLAYERS];
    int tick;
    int timeLeftMs;
    bool suddenDeath;
    unsigned tiedTeams; /* 서든데스에 들어간 공동 1위 팀 비트 */
    int itemTimerMs;
    int nextProjId;
    int nextItemId;
    unsigned rng;
    bool finished;
    int winnerTeam; /* -1 = 무승부 */
    KillEvent kills[MAX_KILL_EVENTS];
    int killCount; /* 마지막 틱에 생긴 킬 */
} Match;

void match_init(Match *match, GameMode mode, const int *ids, const int *teams, const int *characters, int count,
                unsigned seed);
void match_set_move(Match *match, int playerId, int x, int y, int seq);
void match_set_fire(Match *match, int playerId, int x, int y);
void match_set_blink(Match *match, int playerId, int x, int y);
void match_remove_player(Match *match, int playerId);
void match_tick(Match *match);
int match_write_snapshot(const Match *match, char *out, size_t size);
MatchPlayer *match_find_player(Match *match, int playerId);
int match_match_seconds(GameMode mode);

/* 서버·클라이언트 공용 이동 규칙 (클라이언트 예측에서도 쓴다) */
bool map_position_free(Vec2 p);
bool map_step_toward(Vec2 *pos, Vec2 target, float step);
Vec2 map_blink_target(Vec2 pos, Vec2 at);

/* 맵 데이터 (클라이언트 그리기에서도 쓴다) */
Vec2 map_obstacle(int index);           /* 좌상단 */
Vec2 map_item_spawn(int index);
int map_start_count(GameMode mode);
Vec2 map_start_pos(GameMode mode, int index);
const char *item_type_name(ItemType type);
bool item_type_parse(const char *name, ItemType *out);

#endif
