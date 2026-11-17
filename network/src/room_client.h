#ifndef ROOM_CLIENT_H
#define ROOM_CLIENT_H

/* TCP 요청 전송과 서버 응답·알림 처리 (클라이언트) */

#include "room_protocol.h"

#include <stdbool.h>
#include <stdint.h>

#define EVENT_QUEUE 32
#define CONNECT_TIMEOUT_MS 3000

/* 화면 전환에 쓰는 수신 이벤트 */
typedef enum ClientEvent {
    EV_NONE,
    EV_ENTERED,
    EV_ROOM_LIST,
    EV_ROOM_JOINED,
    EV_ROOM_STATE,
    EV_ROOM_LEFT,
    EV_COUNTDOWN,
    EV_GAME_START,
    EV_GAME_END,
    EV_FAIL,
    EV_DISCONNECTED
} ClientEvent;

/* RES_GAME_END 플레이어 1명 결과 */
typedef struct PlayerResult {
    int playerId;
    char name[NAME_LEN];
    int team;
    int kills;
    int deaths;
} PlayerResult;

/* RES_GAME_END 결과 */
typedef struct GameResult {
    int winnerTeam;
    int teamCount;
    int teamScore[MAX_ROOM_PLAYERS];
    int count;
    PlayerResult players[MAX_ROOM_PLAYERS];
} GameResult;

/* 경기 메시지(RES_SNAPSHOT, RES_KILL)를 받는 함수 */
typedef void (*GameMessageHandler)(void *ctx, MsgType type, char **fields, int count);

/* 서버 연결 하나와 받은 로비·방 정보 */
typedef struct RoomClient {
    int fd;
    bool connected;
    TcpBuffer sendBuf;
    TcpBuffer recvBuf;
    int myPlayerId;
    RoomInfo rooms[MAX_ROOMS];
    int roomCount;
    RoomInfo room; /* roomId = -1이면 방 밖 */
    int hostId;
    PlayerInfo players[MAX_ROOM_PLAYERS];
    int playerCount;
    int countdown;
    GameResult result;
    ErrorCode lastError;
    MsgType lastFailType;
    ClientEvent events[EVENT_QUEUE];
    int eventCount;
    GameMessageHandler onGameMessage;
    void *gameContext;
    char host[64];        /* 접속한 서버 주소 (UDP에도 사용) */
    uint16_t port;
    int udpFd;            /* 스냅샷 수신용 UDP 소켓, -1 = 없음 */
    bool udpReady;        /* 서버가 RES_UDP_READY로 등록을 확인함 */
    uint32_t udpToken;
    uint32_t lastHelloMs;
} RoomClient;

void room_client_init(RoomClient *client);
bool room_client_connect(RoomClient *client, const char *host, uint16_t port);
void room_client_update(RoomClient *client);
bool room_client_send(RoomClient *client, const char *line);
void room_client_disconnect(RoomClient *client);
ClientEvent room_client_poll_event(RoomClient *client);
const PlayerInfo *room_client_me(const RoomClient *client);

#endif
