#ifndef ROOM_PROTOCOL_H
#define ROOM_PROTOCOL_H

/* TCP 소켓 송수신과 클라이언트·서버 공용 정의 (매치메이킹 프로토콜 명세서 v0.3) */

#include <stdbool.h>
#include <stddef.h>

#define TCP_DELIMITER '\n'
#define TCP_LINE_MAX 4096      /* 한 줄(메시지) 최대 길이 */
#define TCP_BUF_SIZE 32768     /* 송신·수신 버퍼 용량 (접속 1024명 × 2개 = 64MB) */
#define NAME_LEN 32
#define PLAYER_NAME_MAX 12
#define ROOM_NAME_MAX 16
#define MAX_ROOMS 8
/* 동시 접속 상한: 로비 더미 1000명 + 경기 클라이언트 2명 + 여유. epoll은 FD_SETSIZE(1024) 제한이 없다. */
#define MAX_CLIENTS 1024
#define MAX_ROOM_PLAYERS 5
#define CHARACTER_COUNT 3
#define ROOM_PORT 7777
#define MAX_FIELDS 160
#define UDP_HELLO_INTERVAL_MS 500 /* UDP 등록 요청을 다시 보내는 간격 */

/* 3주차 실습 부하 도구(tools/idle_tcp_clients.py)와 맞춘 메시지. 도구가 정한 형식이라 필드를 탭으로 나눈다.
 * 우리 클라이언트는 모르는 메시지로 보고 무시한다. */
#define LAB_GREETING "CONNECTED"         /* 접속 직후 서버가 보내는 1번째 줄: CONNECTED\t접속번호 */
#define LAB_ROOMS "ROOMS"                /* 2번째 줄: ROOMS\t방 개수 */
#define LAB_SAVE_REQUEST "DEMO_SAVE"     /* 기록 저장 요청 (로비 입장 없이도 보낼 수 있다) */
#define LAB_SAVE_OK "OK\tSAVE"
#define LAB_SAVE_BUSY "ERROR\tSAVE_BUSY" /* 저장 중이라 거절 (저장을 다른 스레드로 옮기면 쓰인다) */
#define LAB_SAVE_FAILED "ERROR\tSAVE_FAILED"
#define SAVE_DELAY_DEFAULT_MS 500        /* 기록 저장 1번에 걸리는 시간 (SAVE_DELAY_MS 환경 변수로 변경) */
#define STAT_LOG_MS 5000                 /* 서버 측정값을 터미널에 찍는 간격 */

typedef enum MsgType {
    REQ_ENTER_LOBBY,
    REQ_LIST_ROOMS,
    REQ_CREATE_ROOM,
    REQ_JOIN_ROOM,
    REQ_LEAVE_ROOM,
    REQ_READY,
    REQ_CHANGE_TEAM,
    REQ_MOVE,
    REQ_FIRE,
    REQ_BLINK,
    RES_OK,
    RES_FAIL,
    RES_ROOM_LIST,
    RES_ROOM_STATE,
    RES_COUNTDOWN,
    RES_GAME_START,
    RES_GAME_END,
    RES_SNAPSHOT,
    RES_KILL,
    RES_UDP_INFO,
    UDP_HELLO,
    RES_UDP_READY,
    MSG_UNKNOWN
} MsgType;

typedef enum ErrorCode {
    ERR_NONE,
    ERR_NAME_EMPTY,
    ERR_ROOM_LIMIT,
    ERR_ROOM_FULL,
    ERR_ROOM_IN_GAME,
    ERR_ROOM_NOT_FOUND,
    ERR_TEAM_FULL,
    ERR_INVALID_REQUEST
} ErrorCode;

typedef enum RoomState { ROOM_WAITING, ROOM_STARTING, ROOM_PLAYING } RoomState;

typedef enum GameMode { MODE_DUEL_1V1, MODE_TEAM_2V2, MODE_FFA_5, MODE_COUNT } GameMode;

/* 송신·수신 바이트 버퍼 */
typedef struct TcpBuffer {
    char data[TCP_BUF_SIZE];
    size_t length;
} TcpBuffer;

/* RES_ROOM_LIST 방 1개 */
typedef struct RoomInfo {
    int roomId;
    char name[NAME_LEN];
    GameMode mode;
    int curPlayers;
    int maxPlayers;
    RoomState state;
} RoomInfo;

/* RES_ROOM_STATE 플레이어 1명 */
typedef struct PlayerInfo {
    int playerId;
    char name[NAME_LEN];
    int characterId;
    int team;
    bool ready;
} PlayerInfo;

int tcp_nonblocking(int fd);
int tcp_queue(TcpBuffer *buf, const char *msg);
int tcp_flush(int fd, TcpBuffer *buf);
int tcp_read_line(int fd, TcpBuffer *buf, char *out, size_t out_size);
bool tcp_has_line(const TcpBuffer *buf);
void tcp_close(int fd);
int udp_open(unsigned short port);
int udp_connect(const char *host, unsigned short port);

int protocol_split(char *line, char **fields, int max_fields);
bool parse_int(const char *text, int *out);

const char *msg_type_name(MsgType type);
MsgType msg_type_parse(const char *name);
const char *error_code_name(ErrorCode code);
ErrorCode error_code_parse(const char *name);
const char *error_message(ErrorCode code);
const char *room_state_name(RoomState state);
bool room_state_parse(const char *name, RoomState *out);
const char *game_mode_name(GameMode mode);
const char *game_mode_label(GameMode mode);
bool game_mode_parse(const char *name, GameMode *out);
int game_mode_max_players(GameMode mode);
int game_mode_team_count(GameMode mode);

bool player_name_valid(const char *name);
bool player_name_char_ok(char c);
bool room_name_char_ok(char c);
bool room_name_normalize(const char *in, char *out, size_t out_size);

#endif
