#ifndef RECORD_H
#define RECORD_H

/* 게임 기록 저장 (3주차 실습 → 11주차 멀티스레드 해결).
 * 경기가 끝날 때와 DEMO_SAVE 요청을 받을 때 기록 한 줄을 파일에 덧붙이고,
 * 저장 한 번이 delayMs만큼 걸리게 한다(DB 저장처럼 오래 걸리는 작업을 흉내).
 *
 * - 싱글스레드(record_save): 부른 스레드가 저장이 끝날 때까지 멈춘다. 서버 메인 루프에서 부르면
 *   그동안 모든 방의 경기와 송수신이 같이 멈춘다 (3주차에서 관찰한 문제).
 * - 저장 스레드(record_submit): 메인 스레드는 작업을 큐에 넣고 바로 돌아간다. 별도의 저장 스레드가
 *   큐에서 꺼내 저장하고, 끝난 결과를 완료 큐에 넣는다. 메인 스레드는 매 갱신마다 완료 큐를 확인해
 *   클라이언트에게 응답한다. 소켓은 메인 스레드만 만지므로 소켓 쪽에는 잠금이 필요 없다. */

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#define RECORD_PATH_LEN 256
#define RECORD_TEXT_LEN 4200 /* 경기 결과 한 줄(최대 4096) + 방 정보 */
#define RECORD_QUEUE 64      /* 저장 대기 작업 수 상한. 넘치면 요청을 거절한다 (SAVE_BUSY) */

/* 저장 스레드에 넘기는 작업 */
typedef struct RecordJob {
    char text[RECORD_TEXT_LEN];
    int slot;   /* 응답할 접속자 슬롯, -1 = 응답 없음 (경기 결과) */
    int connId; /* 그 슬롯이 아직 같은 접속인지 확인용 */
} RecordJob;

/* 저장 스레드가 돌려주는 결과 */
typedef struct RecordDone {
    int slot;
    int connId;
    bool ok;
} RecordDone;

typedef struct RecordStore {
    /* 설정: 저장 스레드를 시작하기 전에 정하고, 그 뒤에는 읽기만 한다 */
    char path[RECORD_PATH_LEN]; /* 기록 파일, 빈 문자열이면 파일에 쓰지 않는다 (테스트용) */
    int delayMs;                /* 저장 1번에 걸리게 할 시간 */
    bool useThread;             /* false면 저장 스레드 없이 싱글스레드로 저장한다 (비교 실험용) */

    /* 저장 스레드와 함께 쓰는 값: 아래는 모두 lock을 잡고 읽고 쓴다 */
    bool started;
    bool quit;
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    RecordJob jobs[RECORD_QUEUE]; /* 원형 큐: 메인 → 저장 스레드 */
    int jobHead;
    int jobCount;
    RecordDone done[RECORD_QUEUE]; /* 원형 큐: 저장 스레드 → 메인 */
    int doneHead;
    int doneCount;
    bool saving;       /* 저장 스레드가 지금 저장하는 중인지 */
    int savedCount;    /* 성공한 저장 수 */
    int failedCount;   /* 파일을 쓰지 못한 수 */
    int lastElapsedMs; /* 마지막 저장에 실제로 걸린 시간 */
} RecordStore;

/* 경로·지연 시간·스레드 사용 여부를 정한다. 횟수는 0부터 센다. */
void record_init(RecordStore *store, const char *path, int delayMs, bool useThread);
/* useThread면 저장 스레드를 시작한다. 실패하면 false이고 그 뒤로는 싱글스레드로 저장한다. */
bool record_start(RecordStore *store);
/* 남은 작업을 마저 저장하고 저장 스레드를 끝낸다. */
void record_stop(RecordStore *store);

/* 싱글스레드 저장: "날짜 시각 | text" 한 줄을 쓰고 delayMs가 지날 때까지 돌아오지 않는다. */
bool record_save(RecordStore *store, const char *text);
/* 저장 작업을 맡긴다. 저장 스레드가 있으면 바로 돌아오고, 없으면 그 자리에서 저장한다.
 * 결과는 record_take_done으로 받는다 (slot이 -1이면 결과를 만들지 않는다). 큐가 가득 차면 false */
bool record_submit(RecordStore *store, const char *text, int slot, int connId);
/* 끝난 저장 결과를 하나 꺼낸다. 없으면 false */
bool record_take_done(RecordStore *store, RecordDone *out);
/* 화면·로그용 값 (NULL이면 건너뜀) */
void record_stats(RecordStore *store, int *saved, int *failed, int *lastMs, int *queued);

/* 단조 증가 시계 (ms) */
uint32_t record_now_ms(void);

#endif
