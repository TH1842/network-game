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

/* epoll 이벤트에 붙여 두는 표시: 어떤 소켓에서 생긴 이벤트인지 바로 알 수 있다.
 * 하위 32비트 = 종류(0 리스닝, 1 UDP, 2 + i = 접속자 슬롯 i), 상위 32비트 = 소켓 번호 */
#define TAG_LISTEN 0u
#define TAG_UDP 1u
#define TAG_CLIENT 2u

static bool watch_fd(RoomServer *server, int fd, uint32_t tag)
{
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN; /* 레벨 트리거: 읽을 데이터가 남아 있으면 다음 epoll_wait에서도 알려 준다 */
    ev.data.u64 = ((uint64_t)(uint32_t)fd << 32) | tag;
    if (epoll_ctl(server->epollFd, EPOLL_CTL_ADD, fd, &ev) != 0) {
        return false;
    }
    server->epollFdCount++;
    return true;
}

static void unwatch_fd(RoomServer *server, int fd)
{
    if (fd >= 0 && server->epollFd >= 0 && epoll_ctl(server->epollFd, EPOLL_CTL_DEL, fd, NULL) == 0) {
        server->epollFdCount--;
    }
}

bool room_server_start(RoomServer *server, uint16_t port)
{
    struct sockaddr_in addr;
    int yes = 1;
    RecordStore records = server->records; /* 미리 정한 기록 설정과 출력 여부는 유지한다 */
    bool statLog = server->statLog;
    memset(server, 0, sizeof(*server));
    record_init(&server->records, records.path, records.delayMs, records.useThread);
    server->statLog = statLog;
    server->listenFd = -1;
    server->udpFd = -1;
    server->epollFd = -1;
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
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, SOMAXCONN) != 0 || tcp_nonblocking(fd) != 0) {
        tcp_close(fd);
        return false;
    }
    server->listenFd = fd;
    server->udpFd = udp_open(port); /* 실패해도 TCP로 스냅샷을 보내며 계속 동작한다 */

    /* epoll 인스턴스를 만들고 리스닝·UDP 소켓을 한 번만 등록한다 */
    server->epollFd = epoll_create(EPOLL_EVENTS);
    if (server->epollFd < 0 || !watch_fd(server, server->listenFd, TAG_LISTEN) ||
        (server->udpFd >= 0 && !watch_fd(server, server->udpFd, TAG_UDP))) {
        tcp_close(server->epollFd);
        tcp_close(server->udpFd);
        tcp_close(server->listenFd);
        server->epollFd = server->udpFd = server->listenFd = -1;
        return false;
    }
    server->rngState = (uint32_t)time(NULL) ^ ((uint32_t)getpid() << 16) ^ 0x9e3779b9u;
    if (server->records.useThread && !record_start(&server->records)) {
        fprintf(stderr, "[server] cannot start the save thread; saving on the main thread\n");
    }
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
    unwatch_fd(server, s->fd); /* 닫기 전에 epoll 감시 대상에서 뺀다 */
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

static int room_count(const RoomServer *server)
{
    int n = 0;
    for (int i = 0; i < MAX_ROOMS; ++i) {
        n += server->rooms[i].roomId >= 0 ? 1 : 0;
    }
    return n;
}

int room_server_entered_count(const RoomServer *server)
{
    int n = 0;
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        n += server->clients[i].fd >= 0 && server->clients[i].entered ? 1 : 0;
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
        int index = -1;
        for (int i = 0; i < MAX_CLIENTS; ++i) {
            if (server->clients[i].fd < 0) {
                slot = &server->clients[i];
                index = i;
                break;
            }
        }
        /* 자리가 없거나 epoll에 등록하지 못하면 바로 끊는다 */
        if (slot == NULL || tcp_nonblocking(fd) != 0 || !watch_fd(server, fd, TAG_CLIENT + (uint32_t)index)) {
            tcp_close(fd);
            server->refusedCount++;
            continue;
        }
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
        memset(slot, 0, sizeof(*slot));
        slot->fd = fd;
        slot->roomId = -1;
        slot->connId = ++server->nextConnId;
        /* 접속 인사: 부하 도구는 이 두 줄을 받아야 로비 접속으로 센다 (우리 클라이언트는 무시) */
        send_line(slot, "%s\t%d", LAB_GREETING, slot->connId);
        send_line(slot, "%s\t%d", LAB_ROOMS, room_count(server));
    }
}

/* 경기 기록 저장: 저장 스레드에 맡기고 바로 돌아온다 (응답할 클라이언트는 없다).
 * 싱글스레드 모드(SAVE_THREAD=0)면 이 자리에서 저장하므로 그동안 모든 방이 멈춘다. */
static void save_record(RoomServer *server, const char *text)
{
    if (!record_submit(&server->records, text, -1, 0)) {
        fprintf(stderr, "[server] save queue is full; game record dropped\n");
    }
}

/* DEMO_SAVE: "1명이 참가한 게임이 끝나 기록을 저장한다"를 흉내 낸다.
 * 저장 스레드에 맡기고 메인 루프는 바로 다음 일을 한다. 저장이 끝나면 finish_saves()가 OK\tSAVE를 보낸다.
 * 이 접속의 이전 저장이 아직 안 끝났거나 대기 큐가 가득 차면 ERROR\tSAVE_BUSY (도구는 다시 시도한다). */
static void handle_demo_save(RoomServer *server, ClientSession *s)
{
    char text[64];
    if (s->savePending) {
        send_line(s, "%s", LAB_SAVE_BUSY);
        return;
    }
    snprintf(text, sizeof(text), "DEMO_SAVE connection %d", s->connId);
    s->savePending = true;
    if (!record_submit(&server->records, text, (int)(s - server->clients), s->connId)) {
        s->savePending = false;
        send_line(s, "%s", LAB_SAVE_BUSY);
    }
}

/* 저장 스레드가 끝낸 DEMO_SAVE에 응답한다. 그사이 끊긴 접속(슬롯 재사용 포함)이면 버린다. */
static void finish_saves(RoomServer *server)
{
    RecordDone done;
    while (record_take_done(&server->records, &done)) {
        ClientSession *s;
        if (done.slot < 0 || done.slot >= MAX_CLIENTS) {
            continue;
        }
        s = &server->clients[done.slot];
        if (s->fd < 0 || s->connId != done.connId || !s->savePending) {
            continue;
        }
        s->savePending = false;
        send_line(s, "%s", done.ok ? LAB_SAVE_OK : LAB_SAVE_FAILED);
    }
    record_stats(&server->records, &server->savedCount, NULL, &server->lastSaveMs, &server->saveQueued);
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
    {
        char text[TCP_LINE_MAX + 64];
        snprintf(text, sizeof(text), "room %d (%s) %s", room->roomId, room->name, line);
        save_record(server, text);
    }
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

/* 갱신 간격(= 서버 루프가 한 바퀴 도는 데 걸린 시간)을 재고 STAT_LOG_MS마다 터미널에 찍는다.
 * 정상이면 5~20ms 정도이고, 저장이나 CPU 부족으로 루프가 막히면 그만큼 길어진다. */
static void measure_loop(RoomServer *server, uint32_t nowMs)
{
    if (server->hasLastUpdate) {
        int gap = (int)(nowMs - server->lastUpdateMs);
        if (gap > server->gapWindowMaxMs) {
            server->gapWindowMaxMs = gap;
        }
        if (gap > server->gapLogMaxMs) {
            server->gapLogMaxMs = gap;
        }
    } else {
        server->hasLastUpdate = true;
        server->gapWindowStartMs = nowMs;
        server->nextStatLogMs = nowMs + STAT_LOG_MS;
    }
    server->lastUpdateMs = nowMs;
    if ((int32_t)(nowMs - server->gapWindowStartMs) >= 1000) {
        server->gapShownMs = server->gapWindowMaxMs;
        server->gapWindowMaxMs = 0;
        server->gapWindowStartMs = nowMs;
    }
    if ((int32_t)(nowMs - server->nextStatLogMs) >= 0) {
        int playing = 0;
        for (int i = 0; i < MAX_ROOMS; ++i) {
            playing += server->rooms[i].roomId >= 0 && server->rooms[i].state == ROOM_PLAYING ? 1 : 0;
        }
        if (server->statLog) {
            printf("[server] clients %d (lobby %d) | playing rooms %d | epoll fds %d | max loop gap %d ms | "
                   "saves %d (last %d ms, queued %d, %s) | refused %d\n",
                   room_server_client_count(server), room_server_entered_count(server), playing,
                   server->epollFdCount, server->gapLogMaxMs, server->savedCount, server->lastSaveMs,
                   server->saveQueued, server->records.started ? "save thread" : "single thread",
                   server->refusedCount);
            fflush(stdout);
        }
        server->gapLogMaxMs = 0;
        server->nextStatLogMs = nowMs + STAT_LOG_MS;
    }
}

/* 접속 수락 → 요청 처리 → 방 갱신 → 응답 전송 */
void room_server_update(RoomServer *server, uint32_t nowMs)
{
    char line[TCP_LINE_MAX];
    int count;
    if (!server->running) {
        return;
    }
    server->nowMs = nowMs;
    measure_loop(server, nowMs);

    /* epoll: 등록해 둔 소켓 중 이벤트가 생긴 것만 운영체제가 모아서 돌려준다 (timeout 0 = 기다리지 않음).
     * 로비에 1000명이 있어도 조용한 접속자는 넘기지도 훑지도 않는다. */
    count = epoll_wait(server->epollFd, server->events, EPOLL_EVENTS, 0);
    if (count < 0) {
        count = 0; /* EINTR 등: 이번 갱신은 건너뛰고 다음에 다시 받는다 (레벨 트리거라 잃지 않는다) */
    }
    server->lastEventCount = count;
    for (int e = 0; e < count; ++e) {
        uint32_t tag = (uint32_t)(server->events[e].data.u64 & 0xffffffffu);
        int fd = (int)(server->events[e].data.u64 >> 32);
        if (tag == TAG_LISTEN) {
            accept_clients(server);
        } else if (tag == TAG_UDP) {
            receive_udp(server);
        } else if (tag - TAG_CLIENT < (uint32_t)MAX_CLIENTS) {
            ClientSession *s = &server->clients[tag - TAG_CLIENT];
            int r = 0;
            /* 같은 묶음 안에서 끊기고 슬롯이 다시 쓰였을 수 있으므로 소켓 번호를 확인한다 */
            if (s->fd != fd) {
                continue;
            }
            while (s->fd >= 0 && !s->closing && (r = tcp_read_line(s->fd, &s->recvBuf, line, sizeof(line))) > 0) {
                handle_request(server, s, line);
            }
            if (s->fd >= 0 && r < 0) {
                disconnect(server, s);
            }
        }
    }
    for (int i = 0; i < MAX_ROOMS; ++i) {
        if (server->rooms[i].roomId >= 0) {
            update_room(server, &server->rooms[i], nowMs);
        }
    }
    finish_saves(server); /* 저장 스레드가 끝낸 저장에 응답 (이번 갱신의 송신에 함께 실린다) */
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        ClientSession *s = &server->clients[i];
        if (s->fd >= 0 && (s->closing || tcp_flush(s->fd, &s->sendBuf) != 0)) {
            disconnect(server, s);
        }
    }
}

void room_server_stop(RoomServer *server)
{
    record_stop(&server->records); /* 남은 기록을 마저 저장하고 저장 스레드를 끝낸다 */
    for (int i = 0; i < MAX_CLIENTS; ++i) {
        if (server->clients[i].fd >= 0) {
            tcp_flush(server->clients[i].fd, &server->clients[i].sendBuf);
            tcp_close(server->clients[i].fd);
            server->clients[i].fd = -1;
        }
    }
    tcp_close(server->listenFd);
    tcp_close(server->udpFd);
    tcp_close(server->epollFd); /* epoll 인스턴스도 파일이므로 close로 닫는다 */
    server->listenFd = -1;
    server->udpFd = -1;
    server->epollFd = -1;
    server->epollFdCount = 0;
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

    /* 부하 도구의 저장 요청: 로비 입장 없이 접속만 한 더미도 보낸다 */
    if (n == 1 && strcmp(f[0], LAB_SAVE_REQUEST) == 0) {
        handle_demo_save(server, s);
        return;
    }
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
