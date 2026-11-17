#include "match.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static const Vec2 OBSTACLES[OBSTACLE_COUNT] = {{420, 240}, {1060, 240}, {420, 540}, {1060, 540}};
static const Vec2 ITEM_SPAWNS[ITEM_SPAWN_COUNT] = {{800, 450}, {400, 450}, {1200, 450}, {800, 150}, {800, 750}};
static const Vec2 START_DUEL[2] = {{150, 450}, {1450, 450}};
static const Vec2 START_TEAM[4] = {{150, 330}, {150, 570}, {1450, 330}, {1450, 570}};
static const Vec2 START_FFA[5] = {{150, 150}, {1450, 150}, {150, 750}, {1450, 750}, {800, 830}};
static const char *const ITEM_NAMES[] = {"ITEM_HEAL", "ITEM_SPEED", "ITEM_ATTACK"};

Vec2 map_obstacle(int index)
{
    return OBSTACLES[index];
}

Vec2 map_item_spawn(int index)
{
    return ITEM_SPAWNS[index];
}

int map_start_count(GameMode mode)
{
    return game_mode_max_players(mode);
}

Vec2 map_start_pos(GameMode mode, int index)
{
    switch (mode) {
    case MODE_TEAM_2V2:
        return START_TEAM[index % 4];
    case MODE_FFA_5:
        return START_FFA[index % 5];
    default:
        return START_DUEL[index % 2];
    }
}

const char *item_type_name(ItemType type)
{
    return (type >= ITEM_HEAL && type <= ITEM_ATTACK) ? ITEM_NAMES[type] : "ITEM_HEAL";
}

bool item_type_parse(const char *name, ItemType *out)
{
    for (int i = 0; i < 3; ++i) {
        if (strcmp(name, ITEM_NAMES[i]) == 0) {
            *out = (ItemType)i;
            return true;
        }
    }
    return false;
}

int match_match_seconds(GameMode mode)
{
    static const int SECONDS[] = {180, 240, 300};
    return (mode >= 0 && mode < MODE_COUNT) ? SECONDS[mode] : 180;
}

/* ---------- 기하 ---------- */

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static float dist2(Vec2 a, Vec2 b)
{
    float dx = a.x - b.x;
    float dy = a.y - b.y;
    return dx * dx + dy * dy;
}

/* 캐릭터 원이 맵 안에 있고 장애물과 겹치지 않으면 참 */
static bool position_free(Vec2 p)
{
    if (p.x < PLAYER_RADIUS || p.y < PLAYER_RADIUS || p.x > MAP_W - PLAYER_RADIUS ||
        p.y > MAP_H - PLAYER_RADIUS) {
        return false;
    }
    for (int i = 0; i < OBSTACLE_COUNT; ++i) {
        Vec2 o = OBSTACLES[i];
        float cx = clampf(p.x, o.x, o.x + OBSTACLE_SIZE);
        float cy = clampf(p.y, o.y, o.y + OBSTACLE_SIZE);
        float dx = p.x - cx;
        float dy = p.y - cy;
        if (dx * dx + dy * dy < PLAYER_RADIUS * PLAYER_RADIUS) {
            return false;
        }
    }
    return true;
}

/* 선분 p + d*t (t in [0,1])가 원(c, r)에 처음 닿는 t. 없으면 -1 */
static float segment_circle(Vec2 p, Vec2 d, Vec2 c, float r)
{
    float fx = p.x - c.x;
    float fy = p.y - c.y;
    float a = d.x * d.x + d.y * d.y;
    float b = 2.0f * (fx * d.x + fy * d.y);
    float cc = fx * fx + fy * fy - r * r;
    if (cc <= 0.0f) {
        return 0.0f;
    }
    if (a <= 0.0f) {
        return -1.0f;
    }
    float disc = b * b - 4.0f * a * cc;
    if (disc < 0.0f) {
        return -1.0f;
    }
    float t = (-b - sqrtf(disc)) / (2.0f * a);
    return (t >= 0.0f && t <= 1.0f) ? t : -1.0f;
}

/* 선분과 축 정렬 사각형(반경 r만큼 확장)의 첫 교차 t. 없으면 -1 */
static float segment_rect(Vec2 p, Vec2 d, float x0, float y0, float x1, float y1)
{
    float tmin = 0.0f;
    float tmax = 1.0f;
    float ps[2] = {p.x, p.y};
    float ds[2] = {d.x, d.y};
    float lo[2] = {x0, y0};
    float hi[2] = {x1, y1};
    for (int k = 0; k < 2; ++k) {
        if (fabsf(ds[k]) < 1e-6f) {
            if (ps[k] < lo[k] || ps[k] > hi[k]) {
                return -1.0f;
            }
        } else {
            float t1 = (lo[k] - ps[k]) / ds[k];
            float t2 = (hi[k] - ps[k]) / ds[k];
            if (t1 > t2) {
                float tmp = t1;
                t1 = t2;
                t2 = tmp;
            }
            if (t1 > tmin) {
                tmin = t1;
            }
            if (t2 < tmax) {
                tmax = t2;
            }
            if (tmin > tmax) {
                return -1.0f;
            }
        }
    }
    return tmin;
}

static unsigned next_rand(Match *m)
{
    m->rng = m->rng * 1103515245u + 12345u;
    return (m->rng >> 16) & 0x7fff;
}

/* ---------- 초기화와 입력 ---------- */

void match_init(Match *match, GameMode mode, const int *ids, const int *teams, const int *characters, int count,
                unsigned seed)
{
    int perTeam[MAX_ROOM_PLAYERS] = {0};
    memset(match, 0, sizeof(*match));
    match->mode = mode;
    match->teamCount = game_mode_team_count(mode);
    match->playerCount = count > MAX_ROOM_PLAYERS ? MAX_ROOM_PLAYERS : count;
    match->timeLeftMs = match_match_seconds(mode) * 1000;
    match->winnerTeam = -1;
    match->rng = seed ? seed : 1u;
    match->nextProjId = 1;
    match->nextItemId = 1;
    for (int i = 0; i < match->playerCount; ++i) {
        MatchPlayer *p = &match->players[i];
        int team = teams[i];
        int slot = mode == MODE_TEAM_2V2 ? team * 2 + perTeam[team % MAX_ROOM_PLAYERS]++ : team;
        p->id = ids[i];
        p->team = team;
        p->character = characters[i];
        p->active = true;
        p->pos = map_start_pos(mode, slot);
        p->target = p->pos;
        p->hp = MAX_HP;
        p->alive = true;
    }
}

MatchPlayer *match_find_player(Match *match, int playerId)
{
    for (int i = 0; i < match->playerCount; ++i) {
        if (match->players[i].id == playerId && match->players[i].active) {
            return &match->players[i];
        }
    }
    return NULL;
}

static Vec2 clamp_target(int x, int y)
{
    Vec2 v = {clampf((float)x, 0.0f, MAP_W), clampf((float)y, 0.0f, MAP_H)};
    return v;
}

void match_set_move(Match *match, int playerId, int x, int y, int seq)
{
    MatchPlayer *p = match_find_player(match, playerId);
    if (p != NULL) {
        p->hasMove = true;
        p->moveTo = clamp_target(x, y);
        p->pendingMoveSeq = seq;
    }
}

void match_set_fire(Match *match, int playerId, int x, int y)
{
    MatchPlayer *p = match_find_player(match, playerId);
    if (p != NULL) {
        p->hasFire = true;
        p->fireAt.x = (float)x;
        p->fireAt.y = (float)y;
    }
}

void match_set_blink(Match *match, int playerId, int x, int y)
{
    MatchPlayer *p = match_find_player(match, playerId);
    if (p != NULL) {
        p->hasBlink = true;
        p->blinkAt.x = (float)x;
        p->blinkAt.y = (float)y;
    }
}

static int active_team_count(const Match *m, int *lastTeam)
{
    bool seen[MAX_ROOM_PLAYERS] = {false};
    int n = 0;
    for (int i = 0; i < m->playerCount; ++i) {
        const MatchPlayer *p = &m->players[i];
        if (p->active && !seen[p->team]) {
            seen[p->team] = true;
            ++n;
            *lastTeam = p->team;
        }
    }
    return n;
}

/* 중도 이탈: 플레이어를 제거하고 점수는 유지한다. 남은 팀이 하나면 즉시 종료 */
void match_remove_player(Match *match, int playerId)
{
    MatchPlayer *p = match_find_player(match, playerId);
    int lastTeam = -1;
    if (p == NULL) {
        return;
    }
    p->active = false;
    p->alive = false;
    if (!match->finished && active_team_count(match, &lastTeam) <= 1) {
        match->finished = true;
        match->winnerTeam = lastTeam;
    }
}

/* ---------- 틱 처리 ---------- */

static void apply_inputs(Match *m)
{
    for (int i = 0; i < m->playerCount; ++i) {
        MatchPlayer *p = &m->players[i];
        if (!p->active || !p->alive) {
            p->hasMove = p->hasFire = p->hasBlink = false;
            continue;
        }
        if (p->hasMove) {
            p->target = p->moveTo;
            p->moving = true;
            p->lastMoveSeq = p->pendingMoveSeq; /* 클라이언트 예측 보정용: 어디까지 적용했는지 */
        }
        if (p->hasFire && p->qCdMs == 0) {
            float dx = p->fireAt.x - p->pos.x;
            float dy = p->fireAt.y - p->pos.y;
            float len = sqrtf(dx * dx + dy * dy);
            if (len > 0.5f) {
                for (int k = 0; k < MAX_PROJECTILES; ++k) {
                    Projectile *pr = &m->projectiles[k];
                    if (!pr->active) {
                        pr->active = true;
                        pr->id = m->nextProjId++;
                        pr->owner = p->id;
                        pr->ownerTeam = p->team;
                        pr->damage = p->attackMs > 0 ? PROJ_DAMAGE_BUFFED : PROJ_DAMAGE;
                        pr->pos = p->pos;
                        pr->dir.x = dx / len;
                        pr->dir.y = dy / len;
                        pr->traveled = 0.0f;
                        break;
                    }
                }
                p->qCdMs = Q_COOLDOWN_MS;
                p->protectMs = 0;
            }
        }
        if (p->hasBlink && p->blinkCdMs == 0 && dist2(p->blinkAt, p->pos) > 0.25f) {
            p->pos = map_blink_target(p->pos, p->blinkAt);
            p->moving = false;
            p->blinkCdMs = BLINK_COOLDOWN_MS;
        }
        p->hasMove = p->hasFire = p->hasBlink = false;
    }
}

static void move_players(Match *m)
{
    const float dt = MATCH_TICK_MS / 1000.0f;
    for (int i = 0; i < m->playerCount; ++i) {
        MatchPlayer *p = &m->players[i];
        if (!p->active || !p->alive || !p->moving) {
            continue;
        }
        float speed = MOVE_SPEED * (p->speedMs > 0 ? SPEED_BUFF_MUL : 1.0f);
        p->moving = map_step_toward(&p->pos, p->target, speed * dt);
    }
}

/* ---------- 서버·클라이언트 공용 이동 규칙 (클라이언트 예측에서도 같은 코드를 쓴다) ---------- */

bool map_position_free(Vec2 p)
{
    return position_free(p);
}

/* pos를 target 쪽으로 최대 step만큼 옮긴다. 벽에 막히면 벽을 따라 미끄러진다.
 * 아직 이동 중이면 true, 도착했거나 더 갈 수 없으면 false */
bool map_step_toward(Vec2 *pos, Vec2 target, float step)
{
    float dx = target.x - pos->x;
    float dy = target.y - pos->y;
    float len = sqrtf(dx * dx + dy * dy);
    if (len < 0.01f) {
        return false;
    }
    if (len <= step && position_free(target)) {
        *pos = target;
        return false;
    }
    float s = len < step ? len : step;
    Vec2 full = {pos->x + dx / len * s, pos->y + dy / len * s};
    Vec2 onlyX = {full.x, pos->y};
    Vec2 onlyY = {pos->x, full.y};
    Vec2 before = *pos;
    if (position_free(full)) {
        *pos = full;
    } else if (fabsf(dx) > 0.01f && position_free(onlyX)) {
        *pos = onlyX; /* 벽을 따라 미끄러진다 */
    } else if (fabsf(dy) > 0.01f && position_free(onlyY)) {
        *pos = onlyY;
    }
    return dist2(before, *pos) >= 0.0001f; /* 더 갈 수 없으면 멈춘다 */
}

/* 점멸 도착 위치: at 방향으로 최대 BLINK_RANGE, 벽을 넘지 못하도록 2 px씩 나아가며 마지막 빈 위치 */
Vec2 map_blink_target(Vec2 pos, Vec2 at)
{
    float dx = at.x - pos.x;
    float dy = at.y - pos.y;
    float len = sqrtf(dx * dx + dy * dy);
    Vec2 best = pos;
    if (len <= 0.5f) {
        return pos;
    }
    float range = len < BLINK_RANGE ? len : BLINK_RANGE;
    for (float t = 2.0f; t <= range + 0.001f; t += 2.0f) {
        float s = t > range ? range : t;
        Vec2 c = {pos.x + dx / len * s, pos.y + dy / len * s};
        if (!position_free(c)) {
            break;
        }
        best = c;
    }
    return best;
}

static void add_kill(Match *m, int killer, int victim)
{
    if (m->killCount < MAX_KILL_EVENTS) {
        m->kills[m->killCount].killer = killer;
        m->kills[m->killCount].victim = victim;
        ++m->killCount;
    }
}

static void kill_player(Match *m, MatchPlayer *victim, const Projectile *pr)
{
    MatchPlayer *killer = match_find_player(m, pr->owner);
    victim->alive = false;
    victim->hp = 0;
    victim->moving = false;
    victim->respawnMs = RESPAWN_MS;
    victim->speedMs = victim->attackMs = victim->protectMs = 0;
    victim->deaths++;
    m->teamScore[pr->ownerTeam]++;
    if (killer != NULL) {
        killer->kills++;
    }
    add_kill(m, pr->owner, victim->id);
    /* 서든데스: 공동 1위 팀이 먼저 킬하면 즉시 승리 */
    if (m->suddenDeath && !m->finished && (m->tiedTeams & (1u << pr->ownerTeam))) {
        m->finished = true;
        m->winnerTeam = pr->ownerTeam;
    }
}

static void move_projectiles(Match *m)
{
    const float dt = MATCH_TICK_MS / 1000.0f;
    for (int k = 0; k < MAX_PROJECTILES; ++k) {
        Projectile *pr = &m->projectiles[k];
        if (!pr->active) {
            continue;
        }
        float len = PROJ_SPEED * dt;
        if (pr->traveled + len > PROJ_RANGE) {
            len = PROJ_RANGE - pr->traveled;
        }
        Vec2 d = {pr->dir.x * len, pr->dir.y * len};
        float bestT = 2.0f;
        MatchPlayer *hit = NULL;
        bool wall = false;
        for (int i = 0; i < OBSTACLE_COUNT; ++i) {
            Vec2 o = OBSTACLES[i];
            float t = segment_rect(pr->pos, d, o.x - PROJ_RADIUS, o.y - PROJ_RADIUS, o.x + OBSTACLE_SIZE + PROJ_RADIUS,
                                   o.y + OBSTACLE_SIZE + PROJ_RADIUS);
            if (t >= 0.0f && t < bestT) {
                bestT = t;
                wall = true;
            }
        }
        for (int i = 0; i < m->playerCount; ++i) {
            MatchPlayer *p = &m->players[i];
            if (!p->active || !p->alive || p->team == pr->ownerTeam) {
                continue; /* 아군·사망자·이탈자는 통과 */
            }
            float t = segment_circle(pr->pos, d, p->pos, PLAYER_RADIUS + PROJ_RADIUS);
            if (t >= 0.0f && t < bestT) {
                bestT = t;
                hit = p;
                wall = false;
            }
        }
        if (hit != NULL) {
            pr->active = false;
            if (hit->protectMs == 0) {
                hit->hp -= pr->damage;
                if (hit->hp <= 0) {
                    kill_player(m, hit, pr);
                }
            }
            continue;
        }
        if (wall) {
            pr->active = false;
            continue;
        }
        pr->pos.x += d.x;
        pr->pos.y += d.y;
        pr->traveled += len;
        if (pr->traveled >= PROJ_RANGE - 0.01f || pr->pos.x < 0 || pr->pos.y < 0 || pr->pos.x > MAP_W ||
            pr->pos.y > MAP_H) {
            pr->active = false;
        }
    }
}

static void update_items(Match *m)
{
    m->itemTimerMs += MATCH_TICK_MS;
    for (int k = 0; k < MAX_ITEMS; ++k) {
        Item *it = &m->items[k];
        if (it->active) {
            it->ageMs += MATCH_TICK_MS;
            if (it->ageMs >= ITEM_LIFETIME_MS) {
                it->active = false;
            }
        }
    }
    if (m->itemTimerMs >= ITEM_INTERVAL_MS) {
        m->itemTimerMs -= ITEM_INTERVAL_MS;
        int slot = -1;
        bool used[ITEM_SPAWN_COUNT] = {false};
        int freeCount = 0;
        for (int k = 0; k < MAX_ITEMS; ++k) {
            if (m->items[k].active) {
                used[m->items[k].spawnIndex] = true;
            } else if (slot < 0) {
                slot = k;
            }
        }
        for (int s = 0; s < ITEM_SPAWN_COUNT; ++s) {
            freeCount += used[s] ? 0 : 1;
        }
        if (slot >= 0 && freeCount > 0) {
            int pick = (int)(next_rand(m) % (unsigned)freeCount);
            int roll = (int)(next_rand(m) % 100u);
            for (int s = 0; s < ITEM_SPAWN_COUNT; ++s) {
                if (!used[s] && pick-- == 0) {
                    Item *it = &m->items[slot];
                    it->active = true;
                    it->id = m->nextItemId++;
                    it->spawnIndex = s;
                    it->ageMs = 0;
                    it->type = roll < 40 ? ITEM_HEAL : (roll < 70 ? ITEM_SPEED : ITEM_ATTACK);
                    break;
                }
            }
        }
    }
    for (int k = 0; k < MAX_ITEMS; ++k) {
        Item *it = &m->items[k];
        if (!it->active) {
            continue;
        }
        Vec2 at = ITEM_SPAWNS[it->spawnIndex];
        for (int i = 0; i < m->playerCount; ++i) {
            MatchPlayer *p = &m->players[i];
            if (!p->active || !p->alive || dist2(p->pos, at) > ITEM_PICKUP_DIST * ITEM_PICKUP_DIST) {
                continue;
            }
            if (it->type == ITEM_HEAL) {
                if (p->hp >= MAX_HP) {
                    continue; /* 체력이 최대면 먹지 않고 남겨 둔다 */
                }
                p->hp = p->hp + ITEM_HEAL_AMOUNT > MAX_HP ? MAX_HP : p->hp + ITEM_HEAL_AMOUNT;
            } else if (it->type == ITEM_SPEED) {
                p->speedMs = SPEED_BUFF_MS;
            } else {
                p->attackMs = ATTACK_BUFF_MS;
            }
            it->active = false;
            break;
        }
    }
}

static void respawn(Match *m, MatchPlayer *p)
{
    int n = map_start_count(m->mode);
    int safe[MAX_ROOM_PLAYERS];
    int safeCount = 0;
    int best = 0;
    float bestDist = -1.0f;
    for (int s = 0; s < n; ++s) {
        Vec2 c = map_start_pos(m->mode, s);
        float nearest = 1e12f;
        for (int i = 0; i < m->playerCount; ++i) {
            MatchPlayer *e = &m->players[i];
            if (e->active && e->alive && e->team != p->team) {
                float d = dist2(c, e->pos);
                nearest = d < nearest ? d : nearest;
            }
        }
        if (nearest > SAFE_SPAWN_DIST * SAFE_SPAWN_DIST) {
            safe[safeCount++] = s;
        }
        if (nearest > bestDist) {
            bestDist = nearest;
            best = s;
        }
    }
    if (safeCount > 0) {
        best = safe[next_rand(m) % (unsigned)safeCount];
    }
    p->pos = map_start_pos(m->mode, best);
    p->target = p->pos;
    p->moving = false;
    p->alive = true;
    p->hp = MAX_HP;
    p->protectMs = PROTECT_MS;
}

static int dec(int v)
{
    return v > MATCH_TICK_MS ? v - MATCH_TICK_MS : 0;
}

static void update_timers(Match *m)
{
    for (int i = 0; i < m->playerCount; ++i) {
        MatchPlayer *p = &m->players[i];
        if (!p->active) {
            continue;
        }
        p->qCdMs = dec(p->qCdMs);
        p->blinkCdMs = dec(p->blinkCdMs);
        if (p->alive) {
            p->speedMs = dec(p->speedMs);
            p->attackMs = dec(p->attackMs);
            p->protectMs = dec(p->protectMs);
        } else {
            p->respawnMs = dec(p->respawnMs);
            if (p->respawnMs == 0) {
                respawn(m, p);
            }
        }
    }
}

static void check_time(Match *m)
{
    m->timeLeftMs -= MATCH_TICK_MS;
    if (m->finished || m->timeLeftMs > 0) {
        return;
    }
    m->timeLeftMs = 0;
    if (m->suddenDeath) {
        m->finished = true;
        m->winnerTeam = -1; /* 서든데스 동안 공동 1위의 킬이 없으면 무승부 */
        return;
    }
    int top = -1;
    unsigned tied = 0;
    for (int t = 0; t < m->teamCount; ++t) {
        if (m->teamScore[t] > top) {
            top = m->teamScore[t];
            tied = 1u << t;
        } else if (m->teamScore[t] == top) {
            tied |= 1u << t;
        }
    }
    if ((tied & (tied - 1)) == 0) {
        m->finished = true;
        for (int t = 0; t < m->teamCount; ++t) {
            if (tied & (1u << t)) {
                m->winnerTeam = t;
            }
        }
    } else {
        m->suddenDeath = true;
        m->tiedTeams = tied;
        m->timeLeftMs = SUDDEN_DEATH_MS;
    }
}

/* 50ms 한 틱: 입력 → 이동·점멸 → 투사체 → 사망·점수 → 아이템 → 부활·시간 → 종료 판정 */
void match_tick(Match *match)
{
    match->killCount = 0;
    if (match->finished) {
        return;
    }
    apply_inputs(match);
    move_players(match);
    move_projectiles(match);
    update_items(match);
    update_timers(match);
    check_time(match);
    match->tick++;
}

#define APPEND(...)                                                          \
    do {                                                                     \
        int n_ = snprintf(out + used, used < size ? size - used : 0, __VA_ARGS__); \
        if (n_ < 0) {                                                        \
            return -1;                                                       \
        }                                                                    \
        used += (size_t)n_;                                                  \
    } while (0)

int match_write_snapshot(const Match *m, char *out, size_t size)
{
    size_t used = 0;
    int count = 0;
    for (int i = 0; i < m->playerCount; ++i) {
        count += m->players[i].active ? 1 : 0;
    }
    APPEND("RES_SNAPSHOT|%d|%d|%d|%d", m->tick, m->timeLeftMs, m->suddenDeath ? 1 : 0, count);
    for (int i = 0; i < m->playerCount; ++i) {
        const MatchPlayer *p = &m->players[i];
        if (!p->active) {
            continue;
        }
        APPEND("|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d|%d", p->id, p->team, p->character,
               (int)lroundf(p->pos.x), (int)lroundf(p->pos.y), p->hp, p->alive ? 1 : 0, p->respawnMs, p->qCdMs,
               p->blinkCdMs, p->speedMs, p->attackMs, p->protectMs, p->kills, p->deaths, p->lastMoveSeq);
    }
    count = 0;
    for (int k = 0; k < MAX_PROJECTILES; ++k) {
        count += m->projectiles[k].active ? 1 : 0;
    }
    APPEND("|%d", count);
    for (int k = 0; k < MAX_PROJECTILES; ++k) {
        const Projectile *pr = &m->projectiles[k];
        if (pr->active) {
            APPEND("|%d|%d|%d|%d", pr->id, pr->owner, (int)lroundf(pr->pos.x), (int)lroundf(pr->pos.y));
        }
    }
    count = 0;
    for (int k = 0; k < MAX_ITEMS; ++k) {
        count += m->items[k].active ? 1 : 0;
    }
    APPEND("|%d", count);
    for (int k = 0; k < MAX_ITEMS; ++k) {
        const Item *it = &m->items[k];
        if (it->active) {
            Vec2 at = ITEM_SPAWNS[it->spawnIndex];
            APPEND("|%d|%s|%d|%d", it->id, item_type_name(it->type), (int)at.x, (int)at.y);
        }
    }
    APPEND("|%d", m->teamCount);
    for (int t = 0; t < m->teamCount; ++t) {
        APPEND("|%d|%d", t, m->teamScore[t]);
    }
    return used < size ? (int)used : -1;
}
