#ifndef ROOM_SERVER_H
#define ROOM_SERVER_H

/* 매칭 서버: 접속자 관리, 방 생성·입장·퇴장·레디·팀 변경, 게임 시작 판정과 경기 진행 */

#include "match.h"
#include "room_protocol.h"

#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>

#define COUNTDOWN_MS 3000

/* TCP 접속자 한 명의 상태 */
typedef struct ClientSession {
    int fd; /* -1 = 빈 슬롯 */
    TcpBuffer sendBuf;
    TcpBuffer recvBuf;
    bool entered; /* REQ_ENTER_LOBBY 완료 */
    int playerId;
    char name[NAME_LEN];
    int characterId;
    int roomId; /* -1 = 로비 */
    int team;
    bool ready;
    bool closing; /* 송신 버퍼 초과 등으로 끊을 예정 */
    uint32_t udpToken;          /* UDP_HELLO 확인용 비밀 값 */
    bool udpReady;              /* true면 스냅샷을 UDP로 보낸다 */
    struct sockaddr_in udpAddr; /* 클라이언트 UDP 주소 */
} ClientSession;

/* 방 하나 (players는 입장 순서) */
typedef struct Room {
    int roomId; /* -1 = 빈 슬롯 */
    char name[NAME_LEN];
    GameMode mode;
    int maxPlayers;
    RoomState state;
    int hostId;
    ClientSession *players[MAX_ROOM_PLAYERS];
    int playerCount;
    uint32_t countdownStartMs;
    int lastCountdown;
    uint32_t lastTickMs;
    Match match;
} Room;

/* 매칭 서버 전체 상태 */
typedef struct RoomServer {
    int listenFd;
    int udpFd; /* -1이면 UDP 없이 TCP로만 스냅샷 전송 */
    uint32_t rngState;
    bool running;
    ClientSession clients[MAX_CLIENTS];
    Room rooms[MAX_ROOMS];
    int nextPlayerId;
    int nextRoomId;
    uint32_t nowMs;
} RoomServer;

bool room_server_start(RoomServer *server, uint16_t port);
void room_server_update(RoomServer *server, uint32_t nowMs);
void room_server_stop(RoomServer *server);
void room_server_delete_room(RoomServer *server, Room *room);
void room_server_leave_player(RoomServer *server, ClientSession *session);
int room_server_client_count(const RoomServer *server);

#endif
