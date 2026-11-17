#include "room_server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SNAPSHOT_MAX 4000
#define MAX_CATCHUP_TICKS 5

static void handle_request(RoomServer *server, ClientSession *session, char *line);

/* ---------- 송신 도우미 ---------- */

static void send_line(ClientSession *s, const char *fmt, ...)
{
    char line[TCP_LINE_MAX];
    va_list ap;
    int n;
    if (s->fd < 0 || s->closing) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(line) || tcp_queue(&s->sendBuf, line) != 0) {
        s->closing = true; /* 송신 버퍼가 넘치면 느린 접속을 끊는다 */
    }
}

static void send_ok(ClientSession *s, MsgType req, int value)
{
    send_line(s, "RES_OK|%s|%d", msg_type_name(req), value);
}

static void send_fail(ClientSession *s, const char *req, ErrorCode code)
{
    send_line(s, "RES_FAIL|%s|%s", req, error_code_name(code));
}

static void broadcast_raw(Room *room, const char *line)
{
    for (int i = 0; i < room->playerCount; ++i) {
        send_line(room->players[i], "%s", line);
    }
}

/* 스냅샷: UDP 등록을 마친 접속자에게는 UDP로, 아니면 TCP로 보낸다.
 * UDP는 잃어버려도 다음 스냅샷이 덮어쓰므로 재전송하지 않는다. */
static void broadcast_snapshot(RoomServer *server, Room *room, const char *line)
{
    size_t len = strlen(line);
    for (int i = 0; i < room->playerCount; ++i) {
        ClientSession *s = room->players[i];
        if (server->udpFd >= 0 && s->udpReady) {
            sendto(server->udpFd, line, len, 0, (const struct sockaddr *)&s->udpAddr, sizeof(s->udpAddr));
        } else {
            send_line(s, "%s", line);
        }
    }
}

static uint32_t next_token(RoomServer *server)
{
    uint32_t x = server->rngState;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    server->rngState = x;
    return x & 0x7fffffffu;
}

/* UDP_HELLO|playerId|token을 받아 접속자의 UDP 주소를 등록한다 */
static void receive_udp(RoomServer *server)
{
    char buf[TCP_LINE_MAX];
    struct sockaddr_in from;
    socklen_t fromLen;
    ssize_t n;
    if (server->udpFd < 0) {
        return;
    }
    for (;;) {
        char *f[4];
        int id;
        int token;
        fromLen = sizeof(from);
        n = recvfrom(server->udpFd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &fromLen);
        if (n < 0) {
            return;
        }
        buf[n] = '\0';
        buf[strcspn(buf, "\r\n")] = '\0';
        if (protocol_split(buf, f, 4) != 3 || msg_type_parse(f[0]) != UDP_HELLO || !parse_int(f[1], &id) ||
            !parse_int(f[2], &token)) {
            continue;
        }
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            ClientSession *s = &server->clients[i];
            if (s->fd >= 0 && s->entered && s->playerId == id && s->udpToken == (uint32_t)token) {
                s->udpAddr = from;
                if (!s->udpReady) {
                    s->udpReady = true;
                    send_line(s, "RES_UDP_READY");
                }
            }
        }
    }
}

/* ---------- 방 도우미 ---------- */

static Room *find_room(RoomServer *server, int roomId)
{
    if (roomId < 0) {
        return NULL;
    }
    for (int i = 0; i < MAX_ROOMS; ++i) {
        if (server->rooms[i].roomId == roomId) {
            return &server->rooms[i];
        }
    }
    return NULL;
}

static bool room_is_full(const Room *room)
{
    return room->playerCount >= room->maxPlayers;
}

static bool room_all_ready(const Room *room)
{
    for (int i = 0; i < room->playerCount; ++i) {
        if (!room->players[i]->ready) {
            return false;
        }
    }
    return room->playerCount > 0;
}

static int team_size(const Room *room, int team)
{
    int n = 0;
    for (int i = 0; i < room->playerCount; ++i) {
        n += room->players[i]->team == team ? 1 : 0;
    }
    return n;
}

/* 2:2는 인원이 적은 팀(같으면 0), 그 외는 비어 있는 가장 작은 팀 번호 */
static int assign_team(const Room *room)
{
    if (room->mode == MODE_TEAM_2V2) {
        return team_size(room, 1) < team_size(room, 0) ? 1 : 0;
    }
    for (int t = 0; t < MAX_ROOM_PLAYERS; ++t) {
        if (team_size(room, t) == 0) {
            return t;
        }
    }
    return 0;
}

static void broadcast_room_state(RoomServer *server, Room *room)
{
    char line[TCP_LINE_MAX];
    size_t used;
    (void)server;
    used = (size_t)snprintf(line, sizeof(line), "RES_ROOM_STATE|%d|%s|%s|%s|%d|%d|%d", room->roomId, room->name,
                            game_mode_name(room->mode), room_state_name(room->state), room->maxPlayers,
                            room->hostId, room->playerCount);
    for (int i = 0; i < room->playerCount && used < sizeof(line); ++i) {
        ClientSession *p = room->players[i];
        used += (size_t)snprintf(line + used, sizeof(line) - used, "|%d|%s|%d|%d|%d", p->playerId, p->name,
                                 p->characterId, p->team, p->ready ? 1 : 0);
    }
    broadcast_raw(room, line);
}

static void cancel_countdown(Room *room)
{
    if (room->state == ROOM_STARTING) {
        room->state = ROOM_WAITING;
    }
}

/* ---------- 공개 함수 ---------- */

bool room_server_start(RoomServer *server, uint16_t port)
{
    struct sockaddr_in addr;
    int yes = 1;
    memset(server, 0, sizeof(*server));
    server->listenFd = -1;
    server->udpFd = -1;
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        server->clients[i].fd = -1;
    }
    for (int i = 0; i < MAX_ROOMS; ++i) {
        server->rooms[i].roomId = -1;
    }
    server->nextPlayerId = 1;
    server->nextRoomId = 1;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 16) != 0 || tcp_nonblocking(fd) != 0) {
        tcp_close(fd);
        return false;
    }
    server->listenFd = fd;
    server->udpFd = udp_open(port); /* 실패해도 TCP로 스냅샷을 보내며 계속 동작한다 */
    server->rngState = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16) ^ 0x9e3779b9u;
    server->running = true;
    return true;
}

void room_server_delete_room(RoomServer *server, Room *room)
{
    (void)server;
    for (int i = 0; i < room->playerCount; ++i) {
        room->players[i]->roomId = -1;
        room->players[i]->ready = false;
        room->players[i]->team = 0;
    }
    memset(room, 0, sizeof(*room));
    room->roomId = -1;
}

/* 방에서 한 명을 퇴장시킨다. 방장 위임, 카운트다운 취소, 경기 이탈, 빈 방 삭제를 처리한다. */
void room_server_leave_player(RoomServer *server, ClientSession *session)
{
    Room *room = find_room(server, session->roomId);
    if (room == NULL) {
        session->roomId = -1;
        return;
    }
    int idx = -1;
    for (int i = 0; i < room->playerCount; ++i) {
        if (room->players[i] == session) {
            idx = i;
        }
    }
    if (idx >= 0) {
        memmove(&room->players[idx], &room->players[idx + 1],
                (size_t)(room->playerCount - idx - 1) * sizeof(room->players[0]));
        room->playerCount--;
    }
    session->roomId = -1;
    session->ready = false;
    session->team = 0;
    if (room->playerCount == 0) {
        room_server_delete_room(server, room);
        return;
    }
    if (room->hostId == session->playerId) {
        room->hostId = room->players[0]->playerId; /* 입장 순서가 가장 빠른 사람 */
    }
    if (room->state == ROOM_PLAYING) {
        match_remove_player(&room->match, session->playerId);
    }
    cancel_countdown(room);
    broadcast_room_state(server, room);
}

static void disconnect(RoomServer *server, ClientSession *s)
{
    if (s->roomId >= 0) {
        room_server_leave_player(server, s);
    }
    tcp_close(s->fd);
    memset(s, 0, sizeof(*s));
    s->fd = -1;
    s->roomId = -1;
}

int room_server_client_count(const RoomServer *server)
{
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        n += server->clients[i].fd >= 0 ? 1 : 0;
    }
    return n;
}

static void accept_clients(RoomServer *server)
{
    for (;;) {
        int fd = accept(server->listenFd, NULL, NULL);
        int yes = 1;
        if (fd < 0) {
            return;
        }
        ClientSession *slot = NULL;
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (server->clients[i].fd < 0) {
                slot = &server->clients[i];
                break;
            }
        }
        if (slot == NULL || tcp_nonblocking(fd) != 0) {
            tcp_close(fd);
            continue;
        }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
        memset(slot, 0, sizeof(*slot));
        slot->fd = fd;
        slot->roomId = -1;
    }
}

static void end_match(RoomServer *server, Room *room)
{
    char line[TCP_LINE_MAX];
    Match *m = &room->match;
    size_t used = (size_t)snprintf(line, sizeof(line), "RES_GAME_END|%d|%d", m->winnerTeam, m->teamCount);
    for (int t = 0; t < m->teamCount; ++t) {
        used += (size_t)snprintf(line + used, sizeof(line) - used, "|%d|%d", t, m->teamScore[t]);
    }
    int count = 0;
    for (int i = 0; i < m->playerCount; ++i) {
        count += m->players[i].active ? 1 : 0;
    }
    used += (size_t)snprintf(line + used, sizeof(line) - used, "|%d", count);
    for (int i = 0; i < m->playerCount && used < sizeof(line); ++i) {
        const MatchPlayer *p = &m->players[i];
        const char *name = "?";
        if (!p->active) {
            continue;
        }
        for (int k = 0; k < room->playerCount; ++k) {
            if (room->players[k]->playerId == p->id) {
                name = room->players[k]->name;
            }
        }
        used += (size_t)snprintf(line + used, sizeof(line) - used, "|%d|%s|%d|%d|%d", p->id, name, p->team, p->kills,
                                 p->deaths);
    }
    broadcast_raw(room, line);
    room->state = ROOM_WAITING;
    for (int i = 0; i < room->playerCount; ++i) {
        room->players[i]->ready = false;
    }
    broadcast_room_state(server, room);
}

static void start_match(Room *room, uint32_t nowMs)
{
    int ids[MAX_ROOM_PLAYERS];
    int teams[MAX_ROOM_PLAYERS];
    int chars[MAX_ROOM_PLAYERS];
    for (int i = 0; i < room->playerCount; ++i) {
        ids[i] = room->players[i]->playerId;
        teams[i] = room->players[i]->team;
        chars[i] = room->players[i]->characterId;
    }
    match_init(&room->match, room->mode, ids, teams, chars, room->playerCount, nowMs ^ (unsigned)room->roomId * 7919u);
    room->state = ROOM_PLAYING;
    room->lastTickMs = nowMs;
}

static void update_room(RoomServer *server, Room *room, uint32_t nowMs)
{
    char line[TCP_LINE_MAX];
    if (room->state == ROOM_WAITING) {
        if (room_is_full(room) && room_all_ready(room)) {
            room->state = ROOM_STARTING;
            room->countdownStartMs = nowMs;
            room->lastCountdown = COUNTDOWN_MS / 1000;
            snprintf(line, sizeof(line), "RES_COUNTDOWN|%d", room->lastCountdown);
            broadcast_raw(room, line);
        }
    } else if (room->state == ROOM_STARTING) {
        uint32_t elapsed = nowMs - room->countdownStartMs;
        if (!room_is_full(room) || !room_all_ready(room)) {
            room->state = ROOM_WAITING;
            broadcast_room_state(server, room);
        } else if (elapsed >= COUNTDOWN_MS) {
            start_match(room, nowMs);
            snprintf(line, sizeof(line), "RES_GAME_START|%d|%s", room->roomId, game_mode_name(room->mode));
            broadcast_raw(room, line);
        } else {
            int remain = (int)((COUNTDOWN_MS - elapsed + 999) / 1000);
            if (remain != room->lastCountdown) {
                room->lastCountdown = remain;
                snprintf(line, sizeof(line), "RES_COUNTDOWN|%d", remain);
                broadcast_raw(room, line);
            }
        }
    } else {
        int ticks = 0;
        while (!room->match.finished && nowMs - room->lastTickMs >= MATCH_TICK_MS) {
            room->lastTickMs += MATCH_TICK_MS;
            match_tick(&room->match);
            for (int k = 0; k < room->match.killCount; ++k) {
                snprintf(line, sizeof(line), "RES_KILL|%d|%d", room->match.kills[k].killer,
                         room->match.kills[k].victim);
                broadcast_raw(room, line);
            }
            if (match_write_snapshot(&room->match, line, sizeof(line)) > 0) {
                broadcast_snapshot(server, room, line);
            }
            if (++ticks >= MAX_CATCHUP_TICKS) {
                room->lastTickMs = nowMs; /* 서버가 멈췄다 돌아오면 밀린 틱을 버린다 */
                break;
            }
        }
        if (room->match.finished) {
            end_match(server, room);
        }
    }
}

/* 접속 수락 → 요청 처리 → 방 갱신 → 응답 전송 */
void room_server_update(RoomServer *server, uint32_t nowMs)
{
    char line[TCP_LINE_MAX];
    if (!server->running) {
        return;
    }
    server->nowMs = nowMs;
    accept_clients(server);
    receive_udp(server);
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        ClientSession *s = &server->clients[i];
        int r = 0;
        while (s->fd >= 0 && !s->closing && (r = tcp_read_line(s->fd, &s->recvBuf, line, sizeof(line))) > 0) {
            handle_request(server, s, line);
        }
        if (s->fd >= 0 && r < 0) {
            disconnect(server, s);
        }
    }
    for (int i = 0; i < MAX_ROOMS; ++i) {
        if (server->rooms[i].roomId >= 0) {
            update_room(server, &server->rooms[i], nowMs);
        }
    }
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        ClientSession *s = &server->clients[i];
        if (s->fd >= 0 && (s->closing || tcp_flush(s->fd, &s->sendBuf) != 0)) {
            disconnect(server, s);
        }
    }
}

void room_server_stop(RoomServer *server)
{
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (server->clients[i].fd >= 0) {
            tcp_flush(server->clients[i].fd, &server->clients[i].sendBuf);
            tcp_close(server->clients[i].fd);
            server->clients[i].fd = -1;
        }
    }
    tcp_close(server->listenFd);
    tcp_close(server->udpFd);
    server->listenFd = -1;
    server->udpFd = -1;
    server->running = false;
}

/* ---------- 요청 처리 ---------- */

static void handle_enter(RoomServer *server, ClientSession *s, char **f, int n)
{
    int character;
    if (s->entered || n != 3) {
        send_fail(s, "REQ_ENTER_LOBBY", ERR_INVALID_REQUEST);
        return;
    }
    if (f[1][0] == '\0') {
        send_fail(s, "REQ_ENTER_LOBBY", ERR_NAME_EMPTY);
        return;
    }
    if (!player_name_valid(f[1]) || !parse_int(f[2], &character) || character < 0 ||
        character >= CHARACTER_COUNT) {
        send_fail(s, "REQ_ENTER_LOBBY", ERR_INVALID_REQUEST);
        return;
    }
    s->entered = true;
    s->playerId = server->nextPlayerId++;
    snprintf(s->name, sizeof(s->name), "%s", f[1]);
    s->characterId = character;
    s->roomId = -1;
    send_ok(s, REQ_ENTER_LOBBY, s->playerId);
    if (server->udpFd >= 0) {
        s->udpToken = next_token(server);
        send_line(s, "RES_UDP_INFO|%u", (unsigned)s->udpToken);
    }
}

static void handle_list(RoomServer *server, ClientSession *s)
{
    char line[TCP_LINE_MAX];
    int count = 0;
    size_t used;
    for (int i = 0; i < MAX_ROOMS; ++i) {
        count += server->rooms[i].roomId >= 0 ? 1 : 0;
    }
    used = (size_t)snprintf(line, sizeof(line), "RES_ROOM_LIST|%d", count);
    for (int i = 0; i < MAX_ROOMS; ++i) {
        const Room *r = &server->rooms[i];
        if (r->roomId >= 0) {
            used += (size_t)snprintf(line + used, sizeof(line) - used, "|%d|%s|%s|%d|%d|%s", r->roomId, r->name,
                                     game_mode_name(r->mode), r->playerCount, r->maxPlayers,
                                     room_state_name(r->state));
        }
    }
    send_line(s, "%s", line);
}

static void add_player(Room *room, ClientSession *s)
{
    s->team = assign_team(room);
    s->ready = false;
    s->roomId = room->roomId;
    room->players[room->playerCount++] = s;
}

static void handle_create(RoomServer *server, ClientSession *s, char **f, int n)
{
    char name[NAME_LEN];
    GameMode mode;
    Room *room = NULL;
    if (n != 3 || !room_name_normalize(f[1], name, sizeof(name)) || !game_mode_parse(f[2], &mode)) {
        send_fail(s, "REQ_CREATE_ROOM", ERR_INVALID_REQUEST);
        return;
    }
    for (int i = 0; i < MAX_ROOMS; ++i) {
        if (server->rooms[i].roomId < 0) {
            room = &server->rooms[i];
            break;
        }
    }
    if (room == NULL) {
        send_fail(s, "REQ_CREATE_ROOM", ERR_ROOM_LIMIT);
        return;
    }
    memset(room, 0, sizeof(*room));
    room->roomId = server->nextRoomId++;
    snprintf(room->name, sizeof(room->name), "%s", name);
    room->mode = mode;
    room->maxPlayers = game_mode_max_players(mode);
    room->state = ROOM_WAITING;
    room->hostId = s->playerId;
    add_player(room, s);
    send_ok(s, REQ_CREATE_ROOM, room->roomId);
    broadcast_room_state(server, room);
}

static void handle_join(RoomServer *server, ClientSession *s, char **f, int n)
{
    int roomId;
    Room *room;
    if (n != 2 || !parse_int(f[1], &roomId)) {
        send_fail(s, "REQ_JOIN_ROOM", ERR_INVALID_REQUEST);
        return;
    }
    room = find_room(server, roomId);
    if (room == NULL) {
        send_fail(s, "REQ_JOIN_ROOM", ERR_ROOM_NOT_FOUND);
    } else if (room->state != ROOM_WAITING) {
        send_fail(s, "REQ_JOIN_ROOM", ERR_ROOM_IN_GAME);
    } else if (room_is_full(room)) {
        send_fail(s, "REQ_JOIN_ROOM", ERR_ROOM_FULL);
    } else {
        add_player(room, s);
        send_ok(s, REQ_JOIN_ROOM, room->roomId);
        broadcast_room_state(server, room);
    }
}

static void handle_ready(RoomServer *server, ClientSession *s, Room *room)
{
    if (room->state == ROOM_PLAYING) {
        send_fail(s, "REQ_READY", ERR_INVALID_REQUEST);
        return;
    }
    s->ready = !s->ready;
    if (!s->ready) {
        cancel_countdown(room);
    }
    broadcast_room_state(server, room);
}

static void handle_change_team(RoomServer *server, ClientSession *s, Room *room, char **f, int n)
{
    int team;
    if (room->mode != MODE_TEAM_2V2 || room->state != ROOM_WAITING || n != 2 || !parse_int(f[1], &team) ||
        (team != 0 && team != 1) || team == s->team) {
        send_fail(s, "REQ_CHANGE_TEAM", ERR_INVALID_REQUEST);
        return;
    }
    if (team_size(room, team) >= 2) {
        send_fail(s, "REQ_CHANGE_TEAM", ERR_TEAM_FULL);
        return;
    }
    s->team = team;
    broadcast_room_state(server, room);
}

static void handle_game_input(Room *room, ClientSession *s, MsgType type, char **f, int n)
{
    int x;
    int y;
    int seq = 0;
    /* REQ_MOVE는 끝에 순번(seq)을 붙일 수 있다. 다른 입력은 x, y만 */
    bool okCount = n == 3 || (type == REQ_MOVE && n == 4 && parse_int(f[3], &seq));
    if (room == NULL || room->state != ROOM_PLAYING || !okCount || !parse_int(f[1], &x) || !parse_int(f[2], &y)) {
        return; /* 경기 입력은 실패 응답 없이 무시한다 */
    }
    if (type == REQ_MOVE) {
        match_set_move(&room->match, s->playerId, x, y, seq);
    } else if (type == REQ_FIRE) {
        match_set_fire(&room->match, s->playerId, x, y);
    } else {
        match_set_blink(&room->match, s->playerId, x, y);
    }
}

static void handle_request(RoomServer *server, ClientSession *s, char *line)
{
    char *f[MAX_FIELDS];
    int n = protocol_split(line, f, MAX_FIELDS);
    MsgType type = msg_type_parse(f[0]);
    Room *room = find_room(server, s->roomId);
    bool inLobby = s->entered && s->roomId < 0;
    bool inRoom = s->entered && room != NULL;

    switch (type) {
    case REQ_ENTER_LOBBY:
        handle_enter(server, s, f, n);
        return;
    case REQ_MOVE:
    case REQ_FIRE:
    case REQ_BLINK:
        handle_game_input(inRoom ? room : NULL, s, type, f, n);
        return;
    case REQ_LIST_ROOMS:
        if (inLobby && n == 1) {
            handle_list(server, s);
            return;
        }
        break;
    case REQ_CREATE_ROOM:
        if (inLobby) {
            handle_create(server, s, f, n);
            return;
        }
        break;
    case REQ_JOIN_ROOM:
        if (inLobby) {
            handle_join(server, s, f, n);
            return;
        }
        break;
    case REQ_LEAVE_ROOM:
        if (inRoom && n == 1) {
            room_server_leave_player(server, s);
            send_ok(s, REQ_LEAVE_ROOM, -1);
            return;
        }
        break;
    case REQ_READY:
        if (inRoom && n == 1) {
            handle_ready(server, s, room);
            return;
        }
        break;
    case REQ_CHANGE_TEAM:
        if (inRoom) {
            handle_change_team(server, s, room, f, n);
            return;
        }
        break;
    default:
        send_fail(s, "UNKNOWN", ERR_INVALID_REQUEST);
        return;
    }
    send_fail(s, msg_type_name(type), ERR_INVALID_REQUEST);
}
