#ifndef ROOM_SERVER_H
#define ROOM_SERVER_H

/* 매칭 서버: 접속자 관리, 방 생성·입장·퇴장·레디·팀 변경, 게임 시작 판정과 경기 진행 */

#include "match.h"
#include "record.h"
#include "room_protocol.h"

#include <netinet/in.h>
#include <stdbool.h>
#include <sys/epoll.h>
#include <stdint.h>

#define COUNTDOWN_MS 3000
/* epoll_wait 한 번에 받아 오는 이벤트 수 (리스닝 + UDP + 접속자 전원) */
#define EPOLL_EVENTS (MAX_CLIENTS + 2)

/* TCP 접속자 한 명의 상태 */
typedef struct ClientSession {
    int fd; /* -1 = 빈 슬롯 */
    int connId; /* 접속 순번 (CONNECTED 줄, 기록용) */
    bool savePending; /* DEMO_SAVE를 저장 스레드에 맡기고 결과를 기다리는 중 */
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

    /* 3주차: 게임 기록 저장. room_server_start 전에 record_init으로 정해 두면 유지된다. */
    RecordStore records;
    /* epoll: 감시할 소켓은 접속·종료 때 한 번씩만 등록·삭제하고(epoll_ctl),
     * 매 갱신에는 이벤트가 생긴 소켓 목록만 받아 온다(epoll_wait). */
    int epollFd;
    struct epoll_event events[EPOLL_EVENTS];
    /* 측정값 (서버 화면·터미널 출력용) */
    int nextConnId;
    int epollFdCount;      /* epoll에 등록된 소켓 수 */
    int lastEventCount;    /* 마지막 epoll_wait가 돌려준 이벤트 수 */
    int savedCount;        /* 저장 끝난 수 (저장 스레드 값을 매 갱신 옮겨 둔 것) */
    int lastSaveMs;        /* 마지막 저장에 걸린 시간 */
    int saveQueued;        /* 저장 대기 + 저장 중인 작업 수 */
    int refusedCount;      /* 자리가 없어 끊은 접속 수 (누적) */
    bool hasLastUpdate;
    uint32_t lastUpdateMs;
    int gapWindowMaxMs;    /* 이번 1초 동안 가장 길었던 갱신 간격 */
    int gapShownMs;        /* 지난 1초의 값 (화면 표시) */
    int gapLogMaxMs;       /* 지난 터미널 출력 이후 가장 길었던 갱신 간격 */
    uint32_t gapWindowStartMs;
    uint32_t nextStatLogMs;
    bool statLog;          /* true면 STAT_LOG_MS마다 측정값을 표준 출력에 찍는다 */
} RoomServer;

bool room_server_start(RoomServer *server, uint16_t port);
void room_server_update(RoomServer *server, uint32_t nowMs);
void room_server_stop(RoomServer *server);
void room_server_delete_room(RoomServer *server, Room *room);
void room_server_leave_player(RoomServer *server, ClientSession *session);
int room_server_client_count(const RoomServer *server);
/* REQ_ENTER_LOBBY까지 마친 접속자 수 (나머지는 접속만 한 부하 도구 더미 등) */
int room_server_entered_count(const RoomServer *server);

#endif
