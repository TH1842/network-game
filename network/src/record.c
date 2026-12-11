#include "record.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

uint32_t record_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

static void sleep_ms(int ms)
{
    struct timespec ts;
    if (ms <= 0) {
        return;
    }
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        /* 신호로 깨면 남은 시간만큼 다시 잔다 */
    }
}

/* 파일에 한 줄을 쓰고, 남은 시간만큼 부른 스레드를 재운다. 걸린 시간은 *elapsed에 넣는다. */
static bool write_record(const char *path, int delayMs, const char *text, int *elapsed)
{
    uint32_t start = record_now_ms();
    bool ok = true;

    if (path[0] != '\0') {
        FILE *file = fopen(path, "a");
        if (file == NULL) {
            ok = false;
        } else {
            char stamp[32] = "";
            struct tm local;
            time_t now = time(NULL);
            if (localtime_r(&now, &local) != NULL) { /* localtime은 스레드에 안전하지 않다 */
                strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
            }
            ok = fprintf(file, "%s | %s\n", stamp, text) > 0;
            ok = fclose(file) == 0 && ok;
        }
    }
    sleep_ms(delayMs - (int)(record_now_ms() - start));
    *elapsed = (int)(record_now_ms() - start);
    return ok;
}

/* lock을 잡은 상태에서 부른다 */
static void count_result(RecordStore *store, bool ok, int elapsed, int slot, int connId)
{
    if (ok) {
        store->savedCount++;
    } else {
        store->failedCount++;
    }
    store->lastElapsedMs = elapsed;
    if (slot >= 0 && store->doneCount < RECORD_QUEUE) {
        RecordDone *d = &store->done[(store->doneHead + store->doneCount) % RECORD_QUEUE];
        d->slot = slot;
        d->connId = connId;
        d->ok = ok;
        store->doneCount++;
    }
}

/* 저장 스레드: 큐에 작업이 들어올 때까지 잠들어 있다가, 하나씩 꺼내 저장한다.
 * 파일 쓰기와 기다리기는 lock을 놓고 하므로 그동안 메인 스레드는 막히지 않는다. */
static void *record_worker(void *arg)
{
    RecordStore *store = arg;
    pthread_mutex_lock(&store->lock);
    for (;;) {
        RecordJob job;
        bool ok;
        int elapsed;
        while (store->jobCount == 0 && !store->quit) {
            pthread_cond_wait(&store->wake, &store->lock);
        }
        if (store->jobCount == 0 && store->quit) {
            break;
        }
        job = store->jobs[store->jobHead];
        store->jobHead = (store->jobHead + 1) % RECORD_QUEUE;
        store->jobCount--;
        store->saving = true;
        pthread_mutex_unlock(&store->lock);

        ok = write_record(store->path, store->delayMs, job.text, &elapsed);

        pthread_mutex_lock(&store->lock);
        store->saving = false;
        count_result(store, ok, elapsed, job.slot, job.connId);
    }
    pthread_mutex_unlock(&store->lock);
    return NULL;
}

void record_init(RecordStore *store, const char *path, int delayMs, bool useThread)
{
    memset(store, 0, sizeof(*store));
    snprintf(store->path, sizeof(store->path), "%s", path != NULL ? path : "");
    store->delayMs = delayMs > 0 ? delayMs : 0;
    store->useThread = useThread;
    pthread_mutex_init(&store->lock, NULL);
    pthread_cond_init(&store->wake, NULL);
}

bool record_start(RecordStore *store)
{
    if (!store->useThread || store->started) {
        return store->started;
    }
    store->quit = false;
    if (pthread_create(&store->thread, NULL, record_worker, store) != 0) {
        store->useThread = false; /* 스레드를 못 만들면 싱글스레드로 계속한다 */
        return false;
    }
    store->started = true;
    return true;
}

void record_stop(RecordStore *store)
{
    if (!store->started) {
        return;
    }
    pthread_mutex_lock(&store->lock);
    store->quit = true;
    pthread_cond_signal(&store->wake);
    pthread_mutex_unlock(&store->lock);
    pthread_join(store->thread, NULL); /* 남은 작업까지 저장하고 끝난다 */
    store->started = false;
}

bool record_save(RecordStore *store, const char *text)
{
    int elapsed;
    bool ok = write_record(store->path, store->delayMs, text, &elapsed);
    pthread_mutex_lock(&store->lock);
    count_result(store, ok, elapsed, -1, 0);
    pthread_mutex_unlock(&store->lock);
    return ok;
}

bool record_submit(RecordStore *store, const char *text, int slot, int connId)
{
    if (!store->started) {
        /* 싱글스레드: 그 자리에서 저장하고 결과를 완료 큐에 넣는다 */
        int elapsed;
        bool ok = write_record(store->path, store->delayMs, text, &elapsed);
        pthread_mutex_lock(&store->lock);
        count_result(store, ok, elapsed, slot, connId);
        pthread_mutex_unlock(&store->lock);
        return true;
    }
    pthread_mutex_lock(&store->lock);
    if (store->jobCount >= RECORD_QUEUE) {
        pthread_mutex_unlock(&store->lock);
        return false;
    }
    RecordJob *job = &store->jobs[(store->jobHead + store->jobCount) % RECORD_QUEUE];
    snprintf(job->text, sizeof(job->text), "%s", text);
    job->slot = slot;
    job->connId = connId;
    store->jobCount++;
    pthread_cond_signal(&store->wake); /* 잠든 저장 스레드를 깨운다 */
    pthread_mutex_unlock(&store->lock);
    return true;
}

bool record_take_done(RecordStore *store, RecordDone *out)
{
    bool has;
    pthread_mutex_lock(&store->lock);
    has = store->doneCount > 0;
    if (has) {
        *out = store->done[store->doneHead];
        store->doneHead = (store->doneHead + 1) % RECORD_QUEUE;
        store->doneCount--;
    }
    pthread_mutex_unlock(&store->lock);
    return has;
}

void record_stats(RecordStore *store, int *saved, int *failed, int *lastMs, int *queued)
{
    pthread_mutex_lock(&store->lock);
    if (saved != NULL) {
        *saved = store->savedCount;
    }
    if (failed != NULL) {
        *failed = store->failedCount;
    }
    if (lastMs != NULL) {
        *lastMs = store->lastElapsedMs;
    }
    if (queued != NULL) {
        *queued = store->jobCount + (store->saving ? 1 : 0);
    }
    pthread_mutex_unlock(&store->lock);
}
