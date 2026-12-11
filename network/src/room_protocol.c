#include "room_protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

static const char *const MSG_NAMES[] = {
    "REQ_ENTER_LOBBY", "REQ_LIST_ROOMS", "REQ_CREATE_ROOM", "REQ_JOIN_ROOM", "REQ_LEAVE_ROOM",
    "REQ_READY",       "REQ_CHANGE_TEAM", "REQ_MOVE",       "REQ_FIRE",      "REQ_BLINK",
    "RES_OK",          "RES_FAIL",       "RES_ROOM_LIST",   "RES_ROOM_STATE", "RES_COUNTDOWN",
    "RES_GAME_START",  "RES_GAME_END",   "RES_SNAPSHOT",    "RES_KILL",      "RES_UDP_INFO",
    "UDP_HELLO",       "RES_UDP_READY",  "UNKNOWN",
};

static const char *const ERROR_NAMES[] = {
    "ERR_NONE",         "ERR_NAME_EMPTY",     "ERR_ROOM_LIMIT", "ERR_ROOM_FULL",
    "ERR_ROOM_IN_GAME", "ERR_ROOM_NOT_FOUND", "ERR_TEAM_FULL",  "ERR_INVALID_REQUEST",
};

/* 내장 글꼴이 ASCII만 그리므로 표시 문구도 영문이다. 한국어 문구는 명세서 7절 참고. */
static const char *const ERROR_MESSAGES[] = {
    "",
    "ENTER YOUR NAME.",
    "NO MORE ROOMS CAN BE CREATED.",
    "THE ROOM IS FULL.",
    "THE GAME HAS ALREADY STARTED.",
    "THE ROOM DOES NOT EXIST.",
    "THAT TEAM IS FULL.",
    "INVALID REQUEST.",
};

static const char *const STATE_NAMES[] = {"WAITING", "STARTING", "PLAYING"};
static const char *const MODE_NAMES[] = {"DUEL_1V1", "TEAM_2V2", "FFA_5"};
static const char *const MODE_LABELS[] = {"1V1", "2V2", "FFA 5"};

int tcp_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) {
        return -1;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* 버퍼에 메시지를 추가하고 끝에 개행 구분자를 붙인다. 공간이 없으면 -1 */
int tcp_queue(TcpBuffer *buf, const char *msg)
{
    size_t len = strlen(msg);
    if (len + 1 > TCP_LINE_MAX || buf->length + len + 1 > sizeof(buf->data)) {
        return -1;
    }
    memcpy(buf->data + buf->length, msg, len);
    buf->data[buf->length + len] = TCP_DELIMITER;
    buf->length += len + 1;
    return 0;
}

/* 버퍼 내용을 보낼 수 있는 만큼 write한다. 남은 부분은 다음 호출에서 보낸다. 오류면 -1 */
int tcp_flush(int fd, TcpBuffer *buf)
{
    size_t sent = 0;
    while (sent < buf->length) {
        ssize_t n = send(fd, buf->data + sent, buf->length - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            return -1;
        }
    }
    if (sent > 0) {
        memmove(buf->data, buf->data + sent, buf->length - sent);
        buf->length -= sent;
    }
    return 0;
}

static int pop_line(TcpBuffer *buf, char *out, size_t out_size)
{
    char *end = memchr(buf->data, TCP_DELIMITER, buf->length);
    if (end == NULL) {
        return buf->length >= TCP_LINE_MAX ? -1 : 0;
    }
    size_t len = (size_t)(end - buf->data);
    if (len >= out_size) {
        return -1;
    }
    memcpy(out, buf->data, len);
    if (len > 0 && out[len - 1] == '\r') {
        --len;
    }
    out[len] = '\0';
    size_t used = (size_t)(end - buf->data) + 1;
    memmove(buf->data, buf->data + used, buf->length - used);
    buf->length -= used;
    return 1;
}

/* 완성된 메시지 한 줄을 out에 넣고 1을 반환한다.
 * 아직 완성된 줄이 없으면 0, 연결 종료·오류·줄 길이 초과면 -1 */
int tcp_read_line(int fd, TcpBuffer *buf, char *out, size_t out_size)
{
    int r = pop_line(buf, out, out_size);
    if (r != 0) {
        return r;
    }
    for (;;) {
        size_t space = sizeof(buf->data) - buf->length;
        if (space == 0) {
            return -1;
        }
        ssize_t n = recv(fd, buf->data + buf->length, space, 0);
        if (n > 0) {
            buf->length += (size_t)n;
            return pop_line(buf, out, out_size);
        }
        if (n == 0) {
            return -1;
        }
        if (errno == EINTR) {
            continue;
        }
        return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    }
}

/* 버퍼에 아직 꺼내지 않은 완성된 줄이 있는지 */
bool tcp_has_line(const TcpBuffer *buf)
{
    return buf->length > 0 && memchr(buf->data, TCP_DELIMITER, buf->length) != NULL;
}

void tcp_close(int fd)
{
    if (fd >= 0) {
        close(fd);
    }
}

/* 서버용 UDP 소켓: 모든 주소의 port에 바인드한 논블로킹 소켓. 실패하면 -1 */
int udp_open(unsigned short port)
{
    struct sockaddr_in addr;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || tcp_nonblocking(fd) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* 클라이언트용 UDP 소켓: 서버 주소로 connect해 send/recv로 쓴다. 실패하면 -1 */
int udp_connect(const char *host, unsigned short port)
{
    struct sockaddr_in addr;
    int fd;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        return -1;
    }
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || tcp_nonblocking(fd) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* 파이프 문자로 필드를 나눈다 (line을 직접 수정). 필드 수를 반환한다. */
int protocol_split(char *line, char **fields, int max_fields)
{
    int count = 0;
    char *p = line;
    while (count < max_fields) {
        fields[count++] = p;
        char *bar = strchr(p, '|');
        if (bar == NULL) {
            break;
        }
        *bar = '\0';
        p = bar + 1;
    }
    return count;
}

bool parse_int(const char *text, int *out)
{
    char *end;
    long v;
    if (text == NULL || *text == '\0') {
        return false;
    }
    errno = 0;
    v = strtol(text, &end, 10);
    if (*end != '\0' || errno != 0 || v < INT_MIN || v > INT_MAX) {
        return false;
    }
    *out = (int)v;
    return true;
}

const char *msg_type_name(MsgType type)
{
    return (type >= 0 && type <= MSG_UNKNOWN) ? MSG_NAMES[type] : "UNKNOWN";
}

MsgType msg_type_parse(const char *name)
{
    for (int i = 0; i < MSG_UNKNOWN; ++i) {
        if (strcmp(name, MSG_NAMES[i]) == 0) {
            return (MsgType)i;
        }
    }
    return MSG_UNKNOWN;
}

const char *error_code_name(ErrorCode code)
{
    return (code >= ERR_NONE && code <= ERR_INVALID_REQUEST) ? ERROR_NAMES[code] : "ERR_INVALID_REQUEST";
}

ErrorCode error_code_parse(const char *name)
{
    for (int i = 0; i <= ERR_INVALID_REQUEST; ++i) {
        if (strcmp(name, ERROR_NAMES[i]) == 0) {
            return (ErrorCode)i;
        }
    }
    return ERR_INVALID_REQUEST;
}

const char *error_message(ErrorCode code)
{
    return (code >= ERR_NONE && code <= ERR_INVALID_REQUEST) ? ERROR_MESSAGES[code] : "INVALID REQUEST.";
}

const char *room_state_name(RoomState state)
{
    return (state >= ROOM_WAITING && state <= ROOM_PLAYING) ? STATE_NAMES[state] : "WAITING";
}

bool room_state_parse(const char *name, RoomState *out)
{
    for (int i = 0; i < 3; ++i) {
        if (strcmp(name, STATE_NAMES[i]) == 0) {
            *out = (RoomState)i;
            return true;
        }
    }
    return false;
}

const char *game_mode_name(GameMode mode)
{
    return (mode >= 0 && mode < MODE_COUNT) ? MODE_NAMES[mode] : "DUEL_1V1";
}

const char *game_mode_label(GameMode mode)
{
    return (mode >= 0 && mode < MODE_COUNT) ? MODE_LABELS[mode] : "?";
}

bool game_mode_parse(const char *name, GameMode *out)
{
    for (int i = 0; i < MODE_COUNT; ++i) {
        if (strcmp(name, MODE_NAMES[i]) == 0) {
            *out = (GameMode)i;
            return true;
        }
    }
    return false;
}

int game_mode_max_players(GameMode mode)
{
    static const int MAX[] = {2, 4, 5};
    return (mode >= 0 && mode < MODE_COUNT) ? MAX[mode] : 2;
}

int game_mode_team_count(GameMode mode)
{
    return mode == MODE_FFA_5 ? 5 : 2;
}

bool player_name_char_ok(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-';
}

bool room_name_char_ok(char c)
{
    return player_name_char_ok(c) || c == ' ';
}

bool player_name_valid(const char *name)
{
    size_t len = strlen(name);
    if (len == 0 || len > PLAYER_NAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        if (!player_name_char_ok(name[i])) {
            return false;
        }
    }
    return true;
}

/* 앞뒤 공백을 지우고 허용 문자·길이를 검사한다. */
bool room_name_normalize(const char *in, char *out, size_t out_size)
{
    size_t start = 0;
    size_t end = strlen(in);
    while (start < end && in[start] == ' ') {
        ++start;
    }
    while (end > start && in[end - 1] == ' ') {
        --end;
    }
    size_t len = end - start;
    if (len == 0 || len > ROOM_NAME_MAX || len + 1 > out_size) {
        return false;
    }
    for (size_t i = start; i < end; ++i) {
        if (!room_name_char_ok(in[i])) {
            return false;
        }
    }
    memcpy(out, in + start, len);
    out[len] = '\0';
    return true;
}
