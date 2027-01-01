/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
/* Suites that link idf_stub.c's semaphores too take the driver_ names, so the
 * two do not clash. The K-line contract leaves idf_stub's out and sets
 * DRIVER_RTOS_PLAIN_SEMAPHORES, so the frontend and the driver share one set.
 */
#ifndef DRIVER_RTOS_PLAIN_SEMAPHORES
#define xSemaphoreCreateMutex driver_create_mutex
#define xSemaphoreTake driver_sem_take
#define xSemaphoreGive driver_sem_give
#define vSemaphoreDelete driver_sem_delete
#endif
#include "../../stubs/freertos/semphr.h"
SemaphoreHandle_t xSemaphoreCreateBinary(void);
BaseType_t xSemaphoreGiveFromISR(SemaphoreHandle_t sem, BaseType_t *woken);
