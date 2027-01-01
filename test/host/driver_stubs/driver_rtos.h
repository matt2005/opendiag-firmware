/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
extern int driver_allocations, driver_live_objects, driver_fail_allocation;
extern int driver_set_joins, driver_fail_set_join;
extern bool driver_fail_task, driver_exit_on_wait;

/* Opt-in, for suites whose worker idles in a queue-set wait between commands.
 * An empty wait then advances the fake clock, and the worker returns to the
 * caller once the caller's result is ready. Off, the wait returns at once. */
extern bool driver_yield_on_select;
extern int driver_task_starts, driver_task_exits, driver_notifications;
void driver_rtos_reset(void);
/* For a suite that keeps its RTOS objects across cases: forget a worker run
 * that a failed assertion cut short. */
void driver_rtos_clear_worker_state(void);
/* The worker runs while a caller waits on it, and returns once the caller's
 * result is ready (the opt-in mode the K-line emulation suite uses). */
void driver_rtos_serve_callers(void);

/* The threaded contract (driver_rtos_threaded.c): the peer takes the firmware
 * lock around each call, and leaves it once the worker has waited again. */
void driver_rtos_enter(void);
void driver_rtos_leave(void);
/* Moves the fake clock by @p us, settling the worker at each scheduled event.
 */
void driver_rtos_advance_us(int64_t us);
/* Moves the fake clock by at most @p us, and stops at the next scheduled event,
 * so a caller that polls between steps sees what each event delivered. */
void driver_rtos_advance_step_us(int64_t us);
void driver_run_worker(void);

extern int driver_queue_set_waits;

/* Optional script for ulTaskNotifyTake(). When set, the stub returns whatever
 * the hook returns; it may also change test state. When NULL (the default,
 * restored by driver_rtos_reset()) the stub returns 0 after advancing the
 * fake clock by the wait, as a timed-out wait would. */
extern uint32_t (*driver_notify_take_hook)(void);
