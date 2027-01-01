/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The driver RTOS for the threaded contract (j2534_contract_kline). The K-line
 * worker is a real thread; the peer's thread is the caller. Everything runs
 * under one firmware lock, big. The worker gives it up only while it waits, and
 * the peer gives it up in driver_rtos_leave(), which lets the worker run until
 * it waits again. So the firmware is settled between calls, and runs are
 * deterministic.
 *
 * A thread that waits for a deadline or a scheduled event moves the fake clock
 * to that point instead of sleeping, so no test waits on wall time. A wait with
 * neither blocks the worker until the peer changes something, and aborts a
 * caller, so a test cannot hang silently.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "driver_rtos.h"
#include "fake_clock.h"

struct driver_queue {
    struct driver_queue *set;
    bool deleted, mutex;
    unsigned count, capacity, item_size, selected;
    void *data;
};

static pthread_mutex_t big = PTHREAD_MUTEX_INITIALIZER;
/* Signalled on every state change; a blocked worker rechecks what it waits for.
 */
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
/* Signalled when the worker blocks or exits; the peer waits here to settle it.
 */
static pthread_cond_t settled = PTHREAD_COND_INITIALIZER;
static uint64_t wakeups, blocked_at;
static bool worker_waiting, worker_alive;
static pthread_t worker_tid;
static TaskFunction_t worker_fn;
static void *worker_arg;
static uint32_t notify_count;

static void abort_wait(const char *what) {
    fprintf(stderr, "driver_rtos_threaded: %s would wait forever\n", what);
    abort();
}

static void notify_change(void) {
    wakeups++;
    pthread_cond_broadcast(&changed);
}

static int64_t deadline_for(TickType_t wait) {
    return wait == portMAX_DELAY ? -1
                                 : fake_clock_now_us() + (int64_t)wait * 1000;
}

static bool timed_out(int64_t deadline) {
    return deadline >= 0 && fake_clock_now_us() >= deadline;
}

static bool on_worker(void) {
    return worker_alive && pthread_equal(pthread_self(), worker_tid);
}

/* The worker waits here with big released. It rechecks only after a change. */
static void block_worker(void) {
    uint64_t seen = wakeups;

    blocked_at = wakeups;
    worker_waiting = true;
    pthread_cond_broadcast(&settled);
    while (wakeups == seen)
        pthread_cond_wait(&changed, &big);
    worker_waiting = false;
}

static void settle(void);

/* The deadline the worker last armed a wake-up for, or -1. */
static int64_t armed_until = -1;

static void wake_at_deadline(void *arg) {
    (void)arg;
    armed_until = -1;
    notify_change();
}

/* One step of a wait. The worker blocks: scheduled events and the peer's clock
 * moves wake it, so the worker never moves time itself, and holds the firmware
 * lock only while it has work. The peer is the one thread that can move time
 * on its own, so it moves to the next event or the deadline. */
static void wait_step(int64_t deadline) {
    if (deadline >= 0 && deadline != armed_until) {
        fake_clock_at(deadline, wake_at_deadline, NULL);
        armed_until = deadline;
    }
    if (on_worker()) {
        block_worker();
        return;
    }
    /* The worker acts at the present time before the caller's wait passes any.
     */
    settle();
    int64_t target = deadline;
    int64_t next = fake_clock_next_event_us();

    if (next >= 0 && (target < 0 || next < target))
        target = next;
    if (target < 0)
        abort_wait("the caller");
    int64_t now = fake_clock_now_us();
    fake_clock_advance_us(target > now ? target - now : 1);
    settle();
}

static void settle(void) {
    while (worker_alive && !(worker_waiting && blocked_at == wakeups))
        pthread_cond_wait(&settled, &big);
}

void driver_rtos_enter(void) { pthread_mutex_lock(&big); }

void driver_rtos_leave(void) {
    settle();
    pthread_mutex_unlock(&big);
}

void driver_rtos_advance_step_us(int64_t us) {
    int64_t target = fake_clock_now_us() + us;
    int64_t next = fake_clock_next_event_us();

    if (next >= 0 && next < target)
        target = next;
    int64_t now = fake_clock_now_us();
    fake_clock_advance_us(target > now ? target - now : 1);
    settle();
}

void driver_rtos_advance_us(int64_t us) {
    int64_t target = fake_clock_now_us() + us;

    for (;;) {
        int64_t next = fake_clock_next_event_us();
        if (next < 0 || next > target)
            break;
        int64_t now = fake_clock_now_us();
        fake_clock_advance_us(next > now ? next - now : 1);
        settle();
    }
    int64_t now = fake_clock_now_us();
    if (target > now)
        fake_clock_advance_us(target - now);
    settle();
}

QueueHandle_t xQueueCreate(UBaseType_t count, UBaseType_t size) {
    struct driver_queue *q = calloc(1, sizeof(*q));
    if (!q)
        return NULL;
    q->capacity = count;
    q->item_size = size;
    q->data = calloc(count, size ? size : 1);
    if (!q->data) {
        free(q);
        return NULL;
    }
    return q;
}

void vQueueDelete(QueueHandle_t q) {
    if (!q || q->deleted)
        abort_wait("deleting a queue that is gone");
    q->deleted = true;
    free(q->data);
    q->data = NULL;
}

UBaseType_t uxQueueMessagesWaitingFromISR(QueueHandle_t q) { return q->count; }

BaseType_t xQueueReset(QueueHandle_t q) {
    q->count = 0;
    notify_change();
    return pdPASS;
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait) {
    int64_t deadline = deadline_for(wait);

    while (q->count == q->capacity) {
        if (!wait || timed_out(deadline))
            return pdFALSE;
        wait_step(deadline);
    }
    if (q->item_size)
        memcpy((char *)q->data + q->count * q->item_size, item, q->item_size);
    q->count++;
    if (q->set) {
        if (xQueueSend(q->set, &q, 0) != pdTRUE)
            abort_wait("a full queue set");
    }
    notify_change();
    return pdTRUE;
}

BaseType_t xQueueSendFromISR(QueueHandle_t q, const void *item,
                             BaseType_t *woken) {
    if (woken)
        *woken = pdFALSE;
    return xQueueSend(q, item, 0);
}

BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t wait) {
    int64_t deadline = deadline_for(wait);

    while (q->count == 0) {
        if (!wait || timed_out(deadline))
            return pdFALSE;
        wait_step(deadline);
    }
    if (q->set && q->selected)
        q->selected--;
    if (q->item_size) {
        memcpy(item, q->data, q->item_size);
        memmove(q->data, (char *)q->data + q->item_size,
                (q->count - 1) * q->item_size);
    }
    q->count--;
    notify_change();
    return pdTRUE;
}

QueueSetHandle_t xQueueCreateSet(UBaseType_t n) {
    return xQueueCreate(n, sizeof(void *));
}

BaseType_t xQueueAddToSet(QueueSetMemberHandle_t q, QueueSetHandle_t set) {
    if (q->set || q->count)
        return pdFAIL;
    q->set = set;
    return pdPASS;
}

BaseType_t xQueueRemoveFromSet(QueueSetMemberHandle_t q, QueueSetHandle_t set) {
    if (q->set != set)
        return pdFAIL;
    q->set = NULL;
    return pdPASS;
}

QueueSetMemberHandle_t xQueueSelectFromSet(QueueSetHandle_t set,
                                           TickType_t wait) {
    int64_t deadline = deadline_for(wait);

    while (set->count == 0) {
        if (!wait || timed_out(deadline))
            return NULL;
        wait_step(deadline);
    }
    QueueHandle_t member = NULL;
    if (xQueueReceive(set, &member, 0) != pdTRUE)
        return NULL;
    member->selected++;
    return member;
}

SemaphoreHandle_t xSemaphoreCreateMutex(void) {
    struct driver_queue *q = xQueueCreate(1, 0);
    if (q) {
        q->mutex = true;
        q->count = 1;
    }
    return q;
}

SemaphoreHandle_t xSemaphoreCreateBinary(void) { return xQueueCreate(1, 0); }

BaseType_t xSemaphoreGive(SemaphoreHandle_t sem) {
    return xQueueSend(sem, NULL, 0);
}

BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t sem, BaseType_t *woken) {
    return xSemaphoreGive(sem);
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t sem, TickType_t wait) {
    return xQueueReceive(sem, NULL, wait);
}

void vSemaphoreDelete(SemaphoreHandle_t sem) { vQueueDelete(sem); }

static void *worker_main(void *unused) {
    (void)unused;
    pthread_mutex_lock(&big);
    worker_fn(worker_arg);
    /* A worker that returns without deleting itself is gone all the same. */
    worker_alive = false;
    notify_change();
    pthread_cond_broadcast(&settled);
    pthread_mutex_unlock(&big);
    return NULL;
}

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack,
                       void *arg, UBaseType_t priority, TaskHandle_t *created) {
    (void)name;
    (void)stack;
    (void)priority;
    if (worker_alive)
        abort_wait("starting a second worker");
    pthread_t tid;
    if (pthread_create(&tid, NULL, worker_main, NULL) != 0)
        return pdFAIL;
    pthread_detach(tid);
    /* The peer holds big until it leaves the firmware, so the worker cannot run
     * before these are set. */
    worker_tid = tid;
    worker_fn = fn;
    worker_arg = arg;
    worker_alive = true;
    if (created)
        *created = (TaskHandle_t)&worker_tid;
    return pdPASS;
}

void vTaskDelete(TaskHandle_t task) {
    (void)task;
    if (!on_worker())
        abort_wait("deleting a task that is not the worker");
    worker_alive = false;
    notify_change();
    pthread_cond_broadcast(&settled);
    pthread_mutex_unlock(&big);
    pthread_exit(NULL);
}

void vTaskNotifyGiveFromISR(TaskHandle_t task, BaseType_t *woken) {
    (void)task;
    notify_count++;
    notify_change();
    if (woken)
        *woken = pdFALSE;
}

uint32_t ulTaskNotifyTake(BaseType_t clear_on_exit, TickType_t ticks_to_wait) {
    int64_t deadline = deadline_for(ticks_to_wait);

    while (notify_count == 0) {
        if (!ticks_to_wait || timed_out(deadline))
            return 0;
        wait_step(deadline);
    }
    uint32_t n = notify_count;
    notify_count = clear_on_exit ? 0 : n - 1;
    return n;
}
