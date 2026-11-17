#include "room_client.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

static void handle_server_message(RoomClient *client, char *line);

static uint32_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

/* UDP_HELLO|playerId|token: 서버가 이 UDP 주소로 스냅샷을 보내도록 등록한다 */
static void send_hello(RoomClient *client)
{
    char line[64];
    int n = snprintf(line, sizeof(line), "UDP_HELLO|%d|%u", client->myPlayerId, (unsigned)client->udpToken);
    if (client->udpFd >= 0 && n > 0) {
        send(client->udpFd, line, (size_t)n, 0);
    }
    client->lastHelloMs = now_ms();
}

static void close_udp(RoomClient *client)
{
    tcp_close(client->udpFd);
    client->udpFd = -1;
    client->udpReady = false;
    client->udpToken = 0;
}

/* UDP로 온 스냅샷을 처리한다. 잃어버리거나 순서가 바뀐 것은 game 쪽에서 틱 번호로 거른다 */
static void receive_udp(RoomClient *client)
{
    char buf[TCP_LINE_MAX];
    if (client->udpFd < 0) {
        return;
    }
    if (!client->udpReady && now_ms() - client->lastHelloMs >= UDP_HELLO_INTERVAL_MS) {
        send_hello(client);
    }
    for (;;) {
        ssize_t n = recv(client->udpFd, buf, sizeof(buf) - 1, 0);
        if (n < 0) {
            return; /* EAGAIN 또는 ICMP 오류: 다음 프레임에 다시 */
        }
        buf[n] = '\0';
        buf[strcspn(buf, "\r\n")] = '\0';
        if (strncmp(buf, "RES_SNAPSHOT|", 13) == 0) {
            handle_server_message(client, buf);
        }
    }
}

static void push_event(RoomClient *client, ClientEvent ev)
{
    if (client->eventCount < EVENT_QUEUE) {
        client->events[client->eventCount++] = ev;
    }
}

static void reset_session(RoomClient *client)
{
    client->sendBuf.length = 0;
    client->recvBuf.length = 0;
    client->myPlayerId = -1;
    client->roomCount = 0;
    memset(&client->room, 0, sizeof(client->room));
    client->room.roomId = -1;
    client->hostId = -1;
    client->playerCount = 0;
    client->countdown = 0;
    client->lastError = ERR_NONE;
    client->lastFailType = MSG_UNKNOWN;
}

void room_client_init(RoomClient *client)
{
    memset(client, 0, sizeof(*client));
    client->fd = -1;
    client->udpFd = -1;
    reset_session(client);
}

/* 소켓을 만들고 서버에 연결한다. 최대 CONNECT_TIMEOUT_MS 동안 기다린다. */
bool room_client_connect(RoomClient *client, const char *host, uint16_t port)
{
    struct sockaddr_in addr;
    struct pollfd pfd;
    int err = 0;
    socklen_t len = sizeof(err);
    int yes = 1;

    room_client_disconnect(client);
    reset_session(client);
    client->eventCount = 0;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        return false;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return false;
    }
    if (tcp_nonblocking(fd) != 0) {
        tcp_close(fd);
        return false;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (errno != EINPROGRESS) {
            tcp_close(fd);
            return false;
        }
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        if (poll(&pfd, 1, CONNECT_TIMEOUT_MS) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0 ||
            err != 0) {
            tcp_close(fd);
            return false;
        }
    }
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
    client->fd = fd;
    client->connected = true;
    snprintf(client->host, sizeof(client->host), "%s", host);
    client->port = port;
    return true;
}

static void lost_connection(RoomClient *client)
{
    room_client_disconnect(client);
    push_event(client, EV_DISCONNECTED);
}

/* 송신 버퍼에 쌓인 요청 전송 → 서버 메시지 수신·처리 → 오류 시 연결 종료 */
void room_client_update(RoomClient *client)
{
    char line[TCP_LINE_MAX];
    int r;
    if (!client->connected) {
        return;
    }
    if (tcp_flush(client->fd, &client->sendBuf) != 0) {
        lost_connection(client);
        return;
    }
    while (client->connected && (r = tcp_read_line(client->fd, &client->recvBuf, line, sizeof(line))) > 0) {
        handle_server_message(client, line);
    }
    if (client->connected && r < 0) {
        lost_connection(client);
        return;
    }
    receive_udp(client);
}

bool room_client_send(RoomClient *client, const char *line)
{
    if (!client->connected) {
        return false;
    }
    if (tcp_queue(&client->sendBuf, line) != 0) {
        lost_connection(client);
        return false;
    }
    return true;
}

void room_client_disconnect(RoomClient *client)
{
    if (client->fd >= 0) {
        tcp_flush(client->fd, &client->sendBuf);
        tcp_close(client->fd);
    }
    client->fd = -1;
    client->connected = false;
    client->room.roomId = -1;
    client->playerCount = 0;
    close_udp(client);
}

ClientEvent room_client_poll_event(RoomClient *client)
{
    ClientEvent ev;
    if (client->eventCount == 0) {
        return EV_NONE;
    }
    ev = client->events[0];
    memmove(client->events, client->events + 1, (size_t)(client->eventCount - 1) * sizeof(client->events[0]));
    client->eventCount--;
    return ev;
}

const PlayerInfo *room_client_me(const RoomClient *client)
{
    for (int i = 0; i < client->playerCount; ++i) {
        if (client->players[i].playerId == client->myPlayerId) {
            return &client->players[i];
        }
    }
    return NULL;
}

/* ---------- 메시지 해석 ---------- */

static int geti(char **f, int n, int i)
{
    int v = 0;
    if (i < n) {
        parse_int(f[i], &v);
    }
    return v;
}

static void copy_name(char *dst, char **f, int n, int i)
{
    snprintf(dst, NAME_LEN, "%s", i < n ? f[i] : "");
}

static void parse_room_list(RoomClient *c, char **f, int n)
{
    int count = geti(f, n, 1);
    c->roomCount = 0;
    for (int i = 0; i < count && c->roomCount < MAX_ROOMS; ++i) {
        int b = 2 + i * 6;
        RoomInfo *r = &c->rooms[c->roomCount];
        if (b + 5 >= n) {
            break;
        }
        r->roomId = geti(f, n, b);
        copy_name(r->name, f, n, b + 1);
        if (!game_mode_parse(f[b + 2], &r->mode)) {
            r->mode = MODE_DUEL_1V1;
        }
        r->curPlayers = geti(f, n, b + 3);
        r->maxPlayers = geti(f, n, b + 4);
        if (!room_state_parse(f[b + 5], &r->state)) {
            r->state = ROOM_WAITING;
        }
        c->roomCount++;
    }
}

static void parse_room_state(RoomClient *c, char **f, int n)
{
    int count;
    if (n < 8) {
        return;
    }
    c->room.roomId = geti(f, n, 1);
    copy_name(c->room.name, f, n, 2);
    game_mode_parse(f[3], &c->room.mode);
    room_state_parse(f[4], &c->room.state);
    c->room.maxPlayers = geti(f, n, 5);
    c->hostId = geti(f, n, 6);
    count = geti(f, n, 7);
    c->playerCount = 0;
    for (int i = 0; i < count && c->playerCount < MAX_ROOM_PLAYERS; ++i) {
        int b = 8 + i * 5;
        PlayerInfo *p = &c->players[c->playerCount];
        if (b + 4 >= n) {
            break;
        }
        p->playerId = geti(f, n, b);
        copy_name(p->name, f, n, b + 1);
        p->characterId = geti(f, n, b + 2);
        p->team = geti(f, n, b + 3);
        p->ready = geti(f, n, b + 4) != 0;
        c->playerCount++;
    }
    c->room.curPlayers = c->playerCount;
    if (c->room.state != ROOM_STARTING) {
        c->countdown = 0;
    }
}

static void parse_game_end(RoomClient *c, char **f, int n)
{
    GameResult *r = &c->result;
    int b;
    memset(r, 0, sizeof(*r));
    r->winnerTeam = geti(f, n, 1);
    r->teamCount = geti(f, n, 2);
    if (r->teamCount > MAX_ROOM_PLAYERS) {
        r->teamCount = MAX_ROOM_PLAYERS;
    }
    b = 3;
    for (int t = 0; t < r->teamCount; ++t, b += 2) {
        int team = geti(f, n, b);
        if (team >= 0 && team < MAX_ROOM_PLAYERS) {
            r->teamScore[team] = geti(f, n, b + 1);
        }
    }
    r->count = geti(f, n, b++);
    if (r->count > MAX_ROOM_PLAYERS) {
        r->count = MAX_ROOM_PLAYERS;
    }
    for (int i = 0; i < r->count; ++i, b += 5) {
        PlayerResult *p = &r->players[i];
        p->playerId = geti(f, n, b);
        copy_name(p->name, f, n, b + 1);
        p->team = geti(f, n, b + 2);
        p->kills = geti(f, n, b + 3);
        p->deaths = geti(f, n, b + 4);
    }
}

static void handle_server_message(RoomClient *client, char *line)
{
    char *f[MAX_FIELDS];
    int n = protocol_split(line, f, MAX_FIELDS);
    MsgType type = msg_type_parse(f[0]);
    switch (type) {
    case RES_OK: {
        MsgType req = n > 1 ? msg_type_parse(f[1]) : MSG_UNKNOWN;
        int value = geti(f, n, 2);
        if (req == REQ_ENTER_LOBBY) {
            client->myPlayerId = value;
            push_event(client, EV_ENTERED);
        } else if (req == REQ_CREATE_ROOM || req == REQ_JOIN_ROOM) {
            client->room.roomId = value;
            push_event(client, EV_ROOM_JOINED);
        } else if (req == REQ_LEAVE_ROOM) {
            client->room.roomId = -1;
            client->playerCount = 0;
            client->countdown = 0;
            push_event(client, EV_ROOM_LEFT);
        }
        break;
    }
    case RES_FAIL:
        client->lastFailType = n > 1 ? msg_type_parse(f[1]) : MSG_UNKNOWN;
        client->lastError = n > 2 ? error_code_parse(f[2]) : ERR_INVALID_REQUEST;
        push_event(client, EV_FAIL);
        break;
    case RES_ROOM_LIST:
        parse_room_list(client, f, n);
        push_event(client, EV_ROOM_LIST);
        break;
    case RES_ROOM_STATE:
        parse_room_state(client, f, n);
        push_event(client, EV_ROOM_STATE);
        break;
    case RES_COUNTDOWN:
        client->countdown = geti(f, n, 1);
        client->room.state = ROOM_STARTING;
        push_event(client, EV_COUNTDOWN);
        break;
    case RES_GAME_START:
        client->room.state = ROOM_PLAYING;
        client->countdown = 0;
        push_event(client, EV_GAME_START);
        break;
    case RES_GAME_END:
        parse_game_end(client, f, n);
        push_event(client, EV_GAME_END);
        break;
    case RES_UDP_INFO: {
        int token;
        if (n > 1 && parse_int(f[1], &token)) {
            close_udp(client);
            client->udpToken = (uint32_t)token;
            client->udpFd = udp_connect(client->host, client->port);
            send_hello(client); /* 실패하면 스냅샷은 계속 TCP로 온다 */
        }
        break;
    }
    case RES_UDP_READY:
        client->udpReady = client->udpFd >= 0;
        break;
    case RES_SNAPSHOT:
    case RES_KILL:
        if (client->onGameMessage != NULL) {
            client->onGameMessage(client->gameContext, type, f, n);
        }
        break;
    default:
        break; /* 모르는 메시지는 무시 */
    }
}
