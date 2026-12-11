/* 화면 없이 서버·클라이언트·경기 시뮬레이션을 한 프로세스에서 확인하는 스모크 테스트 */
#include "match.h"
#include "room_client.h"
#include "room_server.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                      \
        }                                                                    \
    } while (0)

static RoomServer server;
static RoomClient clients[3];
static uint32_t now_ms = 1000;
static int kill_count[3];
static int last_snapshot_score[3][2];
static int last_move_seq[3];

static void on_game(void *ctx, MsgType type, char **f, int n)
{
    int idx = (int)(long)ctx;
    if (type == RES_KILL) {
        kill_count[idx]++;
    } else if (type == RES_SNAPSHOT && n > 4) {
        int players = atoi(f[4]);
        int b = 5 + players * 16;
        if (players > 0) {
            last_move_seq[idx] = atoi(f[5 + 15]); /* 첫 플레이어 블록의 moveSeq */
        }
        int projs = atoi(f[b]);
        b += 1 + projs * 4;
        int items = atoi(f[b]);
        b += 1 + items * 4;
        int teams = atoi(f[b]);
        for (int t = 0; t < teams && t < 2; ++t) {
            last_snapshot_score[idx][t] = atoi(f[b + 2 + t * 2]);
        }
    }
}

/* 서버와 클라이언트를 번갈아 갱신한다. step_ms만큼 서버 시간을 진행한다. */
static void pump(int rounds, uint32_t step_ms)
{
    struct timespec ts = {0, 1000000};
    for (int i = 0; i < rounds; ++i) {
        room_server_update(&server, now_ms);
        for (int c = 0; c < 3; ++c) {
            room_client_update(&clients[c]);
        }
        room_server_update(&server, now_ms);
        now_ms += step_ms;
        nanosleep(&ts, NULL);
    }
}

static bool wait_event(RoomClient *c, ClientEvent want, int rounds)
{
    for (int i = 0; i < rounds; ++i) {
        ClientEvent ev;
        while ((ev = room_client_poll_event(c)) != EV_NONE) {
            if (ev == want) {
                return true;
            }
        }
        pump(1, 0);
    }
    return false;
}

static void drain(RoomClient *c)
{
    while (room_client_poll_event(c) != EV_NONE) {
    }
}

static void test_match_unit(void)
{
    Match m;
    int ids[2] = {1, 2};
    int teams[2] = {0, 1};
    int chars[2] = {0, 1};
    match_init(&m, MODE_DUEL_1V1, ids, teams, chars, 2, 42);
    CHECK(m.players[0].pos.x == 150 && m.players[1].pos.x == 1450);
    CHECK(m.timeLeftMs == 180000);

    /* 장애물 안 클릭: 벽 앞에서 멈춰야 한다 */
    match_set_move(&m, 1, 480, 300, 7);
    match_tick(&m);
    CHECK(m.players[0].lastMoveSeq == 7);
    {
        /* 클라이언트 예측이 쓰는 공용 이동 규칙이 서버와 같은 결과를 내는지 */
        Vec2 local = {150, 450};
        Vec2 target = {480, 300};
        bool moving = true;
        for (int i = 0; i < 100 && moving; ++i) {
            moving = map_step_toward(&local, target, MOVE_SPEED * MATCH_TICK_MS / 1000.0f);
        }
        for (int i = 0; i < 99; ++i) {
            match_tick(&m);
        }
        CHECK(fabsf(local.x - m.players[0].pos.x) < 0.01f && fabsf(local.y - m.players[0].pos.y) < 0.01f);
    }
    CHECK(!m.players[0].moving);
    CHECK(m.players[0].pos.x <= 420 - PLAYER_RADIUS + 0.5f || m.players[0].pos.y >= 360 + PLAYER_RADIUS - 0.5f);

    /* 3발 명중으로 처치 */
    match_init(&m, MODE_DUEL_1V1, ids, teams, chars, 2, 42);
    m.players[0].pos.x = 700;
    m.players[0].pos.y = 450;
    for (int shot = 0; shot < 3; ++shot) {
        match_set_fire(&m, 1, 1450, 450);
        for (int i = 0; i < 60; ++i) {
            match_tick(&m);
        }
    }
    CHECK(m.teamScore[0] == 1);
    CHECK(!m.players[1].alive && m.players[1].deaths == 1);
    CHECK(m.players[0].kills == 1);
    for (int i = 0; i < 80; ++i) {
        match_tick(&m);
    }
    CHECK(m.players[1].alive && m.players[1].hp == MAX_HP);

    /* 점멸은 벽을 넘지 못한다 */
    match_init(&m, MODE_DUEL_1V1, ids, teams, chars, 2, 42);
    m.players[0].pos.x = 380;
    m.players[0].pos.y = 300;
    match_set_blink(&m, 1, 700, 300);
    match_tick(&m);
    CHECK(m.players[0].pos.x <= 420 - PLAYER_RADIUS + 0.5f);
    CHECK(m.players[0].blinkCdMs > 0);

    /* 동점이면 서든데스, 공동 1위의 킬로 승리 */
    match_init(&m, MODE_DUEL_1V1, ids, teams, chars, 2, 42);
    m.timeLeftMs = MATCH_TICK_MS;
    match_tick(&m);
    CHECK(m.suddenDeath && !m.finished && m.timeLeftMs == SUDDEN_DEATH_MS);
    m.players[0].pos.x = 700;
    m.players[0].pos.y = 450;
    m.players[1].hp = 10;
    match_set_fire(&m, 1, 1450, 450);
    for (int i = 0; i < 40 && !m.finished; ++i) {
        match_tick(&m);
    }
    CHECK(m.finished && m.winnerTeam == 0);

    /* 이탈하면 남은 팀이 승리 */
    match_init(&m, MODE_DUEL_1V1, ids, teams, chars, 2, 42);
    match_remove_player(&m, 1);
    CHECK(m.finished && m.winnerTeam == 1);

    /* 아이템은 15초 뒤 처음 생긴다 */
    match_init(&m, MODE_DUEL_1V1, ids, teams, chars, 2, 42);
    for (int i = 0; i < ITEM_INTERVAL_MS / MATCH_TICK_MS - 1; ++i) {
        match_tick(&m);
    }
    CHECK(!m.items[0].active && !m.items[1].active && !m.items[2].active);
    match_tick(&m);
    CHECK(m.items[0].active);

    char snap[TCP_LINE_MAX];
    CHECK(match_write_snapshot(&m, snap, sizeof(snap)) > 0);
    CHECK(strncmp(snap, "RES_SNAPSHOT|", 13) == 0);
}

/* 싱글스레드 저장: 부른 자리에서 delayMs만큼 멈추고, 결과는 완료 큐로 받는다 */
static void test_record_single_thread(void)
{
    static RecordStore st;
    RecordDone done;
    uint32_t start;
    record_init(&st, "", 50, false);
    CHECK(!record_start(&st) && !st.started);
    start = record_now_ms();
    CHECK(record_submit(&st, "single", 3, 7));
    CHECK(record_now_ms() - start >= 45);
    CHECK(record_take_done(&st, &done) && done.slot == 3 && done.connId == 7 && done.ok);
    CHECK(!record_take_done(&st, &done));
    record_stop(&st);
}

static void test_protocol_unit(void)
{
    char out[NAME_LEN];
    char line[] = "A|B||C";
    char *f[8];
    CHECK(protocol_split(line, f, 8) == 4 && strcmp(f[2], "") == 0 && strcmp(f[3], "C") == 0);
    CHECK(player_name_valid("Kim_01"));
    CHECK(!player_name_valid(""));
    CHECK(!player_name_valid("bad name"));
    CHECK(!player_name_valid("ABCDEFGHIJKLM"));
    CHECK(room_name_normalize("  Hello Room ", out, sizeof(out)) && strcmp(out, "Hello Room") == 0);
    CHECK(!room_name_normalize("   ", out, sizeof(out)));
    CHECK(msg_type_parse("REQ_CHANGE_TEAM") == REQ_CHANGE_TEAM);
    CHECK(game_mode_max_players(MODE_FFA_5) == 5);
}

static void enter(int idx, const char *name, uint16_t port)
{
    char line[64];
    CHECK(room_client_connect(&clients[idx], "127.0.0.1", port));
    snprintf(line, sizeof(line), "REQ_ENTER_LOBBY|%s|%d", name, idx);
    room_client_send(&clients[idx], line);
    CHECK(wait_event(&clients[idx], EV_ENTERED, 200));
    /* 입장 직후 UDP 등록(RES_UDP_INFO → UDP_HELLO → RES_UDP_READY)이 끝나야 한다 */
    for (int i = 0; i < 200 && !clients[idx].udpReady; ++i) {
        pump(1, 0);
    }
    CHECK(clients[idx].udpReady);
}

/* 서버를 돌리며 raw 연결에서 한 줄을 받는다 */
static bool raw_line(RoomClient *raw, char *out, size_t size)
{
    for (int i = 0; i < 300; ++i) {
        int r = tcp_read_line(raw->fd, &raw->recvBuf, out, size);
        if (r != 0) {
            return r > 0;
        }
        pump(1, 0);
    }
    return false;
}

/* 3주차 부하 도구(tools/idle_tcp_clients.py)와 같은 순서:
 * 접속 → CONNECTED, ROOMS 두 줄 → DEMO_SAVE → (저장하는 동안 서버 루프가 멈춤) → OK\tSAVE */
static void test_lab_tool(uint16_t port)
{
    static RoomClient raw;
    char line[TCP_LINE_MAX];
    uint32_t start;

    room_client_init(&raw);
    CHECK(room_client_connect(&raw, "127.0.0.1", port));
    CHECK(raw_line(&raw, line, sizeof(line)) && strncmp(line, "CONNECTED\t", 10) == 0);
    CHECK(raw_line(&raw, line, sizeof(line)) && strcmp(line, "ROOMS\t0") == 0);
    CHECK(room_server_client_count(&server) == 1 && room_server_entered_count(&server) == 0);

    CHECK(server.records.started); /* 저장 스레드가 돌고 있다 */

    /* DEMO_SAVE 두 번을 한꺼번에 보낸다: 첫 번째는 저장 스레드로 가고, 두 번째는 앞의 저장이
     * 끝나지 않았으므로 SAVE_BUSY. 저장(120ms)하는 동안에도 서버 갱신 한 번은 짧게 끝나야 한다. */
    CHECK(tcp_queue(&raw.sendBuf, "DEMO_SAVE") == 0 && tcp_queue(&raw.sendBuf, "DEMO_SAVE") == 0 &&
          tcp_flush(raw.fd, &raw.sendBuf) == 0);
    start = record_now_ms();
    {
        struct timespec ts = {0, 1000000};
        int worst = 0;
        bool busy = false;
        bool ok = false;
        for (int i = 0; i < 1000 && !ok; ++i) {
            uint32_t t0 = record_now_ms();
            int r;
            room_server_update(&server, now_ms);
            if ((int)(record_now_ms() - t0) > worst) {
                worst = (int)(record_now_ms() - t0);
            }
            while ((r = tcp_read_line(raw.fd, &raw.recvBuf, line, sizeof(line))) > 0) {
                busy = busy || strcmp(line, LAB_SAVE_BUSY) == 0;
                ok = ok || strcmp(line, LAB_SAVE_OK) == 0;
            }
            nanosleep(&ts, NULL);
        }
        CHECK(busy && ok);
        CHECK(record_now_ms() - start >= 110);
        CHECK(worst < 60);
        CHECK(server.savedCount == 1 && server.lastSaveMs >= 110);
    }

    room_client_disconnect(&raw);
    pump(5, 0);
    CHECK(room_server_client_count(&server) == 0);
}

static void test_network(void)
{
    uint16_t port = (uint16_t)(20000 + getpid() % 20000);
    record_init(&server.records, "", 120, true); /* 파일 없이 저장 1번 120ms, 저장 스레드 사용 */
    CHECK(room_server_start(&server, port));
    for (int i = 0; i < 3; ++i) {
        room_client_init(&clients[i]);
        clients[i].onGameMessage = on_game;
        clients[i].gameContext = (void *)(long)i;
    }
    test_lab_tool(port);

    /* 빈 이름 */
    CHECK(room_client_connect(&clients[2], "127.0.0.1", port));
    room_client_send(&clients[2], "REQ_ENTER_LOBBY||0");
    CHECK(wait_event(&clients[2], EV_FAIL, 200));
    CHECK(clients[2].lastError == ERR_NAME_EMPTY);
    room_client_disconnect(&clients[2]);

    enter(0, "Alice", port);
    enter(1, "Bob", port);
    enter(2, "Carol", port);
    CHECK(clients[0].myPlayerId != clients[1].myPlayerId);

    room_client_send(&clients[0], "REQ_CREATE_ROOM|  Duel Room |DUEL_1V1");
    CHECK(wait_event(&clients[0], EV_ROOM_JOINED, 200));
    pump(5, 0);
    CHECK(strcmp(clients[0].room.name, "Duel Room") == 0);
    CHECK(clients[0].playerCount == 1 && clients[0].hostId == clients[0].myPlayerId);
    int roomId = clients[0].room.roomId;

    room_client_send(&clients[1], "REQ_LIST_ROOMS");
    CHECK(wait_event(&clients[1], EV_ROOM_LIST, 200));
    CHECK(clients[1].roomCount == 1 && clients[1].rooms[0].mode == MODE_DUEL_1V1 &&
          clients[1].rooms[0].maxPlayers == 2);

    char line[64];
    snprintf(line, sizeof(line), "REQ_JOIN_ROOM|%d", roomId);
    room_client_send(&clients[1], line);
    CHECK(wait_event(&clients[1], EV_ROOM_JOINED, 200));
    pump(5, 0);
    CHECK(clients[0].playerCount == 2 && clients[1].playerCount == 2);
    CHECK(clients[1].players[1].team == 1);

    room_client_send(&clients[2], line);
    CHECK(wait_event(&clients[2], EV_FAIL, 200));
    CHECK(clients[2].lastError == ERR_ROOM_FULL);
    snprintf(line, sizeof(line), "REQ_JOIN_ROOM|%d", roomId + 100);
    room_client_send(&clients[2], line);
    CHECK(wait_event(&clients[2], EV_FAIL, 200));
    CHECK(clients[2].lastError == ERR_ROOM_NOT_FOUND);

    room_client_send(&clients[1], "REQ_CHANGE_TEAM|0");
    CHECK(wait_event(&clients[1], EV_FAIL, 200));
    CHECK(clients[1].lastError == ERR_INVALID_REQUEST);

    /* 레디 → 카운트다운 → 레디 취소 → 다시 레디 → 시작 */
    drain(&clients[0]);
    drain(&clients[1]);
    room_client_send(&clients[0], "REQ_READY");
    room_client_send(&clients[1], "REQ_READY");
    CHECK(wait_event(&clients[0], EV_COUNTDOWN, 200));
    CHECK(clients[0].countdown == 3);
    room_client_send(&clients[1], "REQ_READY");
    pump(10, 0);
    CHECK(clients[0].room.state == ROOM_WAITING);
    room_client_send(&clients[1], "REQ_READY");
    pump(10, 0);
    CHECK(clients[1].room.state == ROOM_STARTING);
    drain(&clients[0]);
    pump(80, 50);
    CHECK(clients[0].room.state == ROOM_PLAYING && clients[1].room.state == ROOM_PLAYING);

    snprintf(line, sizeof(line), "REQ_JOIN_ROOM|%d", roomId);
    room_client_send(&clients[2], line);
    CHECK(wait_event(&clients[2], EV_FAIL, 200));
    CHECK(clients[2].lastError == ERR_ROOM_IN_GAME);

    /* Alice가 앞으로 이동해 Bob을 세 번 맞힌다 */
    room_client_send(&clients[0], "REQ_MOVE|700|450|5");
    pump(60, 50);
    CHECK(last_move_seq[0] == 5); /* 서버가 적용한 순번이 스냅샷에 실린다 */
    for (int shot = 0; shot < 3; ++shot) {
        room_client_send(&clients[0], "REQ_FIRE|1450|450");
        pump(70, 50);
    }
    CHECK(kill_count[0] == 1 && kill_count[1] == 1);
    CHECK(last_snapshot_score[1][0] == 1 && last_snapshot_score[1][1] == 0);

    /* Alice가 나가면 Bob이 이긴다 */
    drain(&clients[1]);
    room_client_send(&clients[0], "REQ_LEAVE_ROOM");
    CHECK(wait_event(&clients[0], EV_ROOM_LEFT, 200));
    CHECK(wait_event(&clients[1], EV_GAME_END, 200));
    CHECK(clients[1].result.winnerTeam == 1);
    CHECK(clients[1].result.teamScore[0] == 1);
    pump(5, 0);
    CHECK(clients[1].room.state == ROOM_WAITING && clients[1].hostId == clients[1].myPlayerId);
    CHECK(clients[1].playerCount == 1 && !clients[1].players[0].ready);

    /* 연결이 끊기면 방이 정리된다 */
    room_client_disconnect(&clients[1]);
    pump(10, 0);
    room_client_send(&clients[0], "REQ_LIST_ROOMS");
    CHECK(wait_event(&clients[0], EV_ROOM_LIST, 200));
    CHECK(clients[0].roomCount == 0);

    for (int i = 0; i < 3; ++i) {
        room_client_disconnect(&clients[i]);
    }
    room_server_stop(&server);
}

int main(void)
{
    test_protocol_unit();
    test_record_single_thread();
    test_match_unit();
    test_network();
    if (failures == 0) {
        printf("smoke: all checks passed\n");
        return EXIT_SUCCESS;
    }
    printf("smoke: %d check(s) failed\n", failures);
    return EXIT_FAILURE;
}
