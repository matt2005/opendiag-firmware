/* SPDX-License-Identifier: GPL-3.0-only */
/**
 * @file fake_clock.h
 * @brief The single source of time for host tests.
 *
 * Nothing in a host test ever sleeps. Time moves only when something that
 * would have blocked on target says how long it waited: a ring buffer receive
 * that timed out, a faked bus driver delivering a frame, vTaskDelay().
 *
 * That is what makes the ELM327 timeout loops testable. ATZ waits a second,
 * elm327_can_protocol_xfer() spins on Timer_is_expired() for the AT ST
 * timeout; both terminate in microseconds here, deterministically, and still
 * observe the elapsed milliseconds they were written against.
 */

#pragma once

#include <stdint.h>

/** Milliseconds since the clock was reset. */
uint32_t fake_clock_ms(void);

void fake_clock_advance_ms(uint32_t ms);

/** Advance by @p us microseconds, running scheduled events on the way. */
void fake_clock_advance_us(int64_t us);

/** Virtual time in microseconds. Reading it does not move the clock, unlike
 *  esp_timer_get_time(). */
int64_t fake_clock_now_us(void);

/** Run @p fn when virtual time reaches @p at_us, with the clock standing at
 *  @p at_us. A time already past runs at the next advance. */
void fake_clock_at(int64_t at_us, void (*fn)(void *), void *arg);

/** Time of the earliest scheduled event, or -1 when none is pending. */
int64_t fake_clock_next_event_us(void);

/** Rewinds to zero and drops scheduled events. Call from the per-test
 *  fixture. */
void fake_clock_reset(void);
