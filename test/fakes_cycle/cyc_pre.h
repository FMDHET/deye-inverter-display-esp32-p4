#pragma once
/* Included in front of every wrapped module of the cycle suite (cyc_*.c):
 * the wall clock comes from the world, and the tasks a module creates or
 * wakes are noted for the suite's own scheduler instead of being dropped. */
#include <stdlib.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "cyc_world.h"

time_t     cyc_time(time_t *out);
BaseType_t cyc_task_create(void (*fn)(void *), const char *name, uint32_t stack, void *arg, unsigned prio,
                           TaskHandle_t *out, int core);
BaseType_t cyc_task_create_any(void (*fn)(void *), const char *name, uint32_t stack, void *arg, unsigned prio,
                               TaskHandle_t *out);
BaseType_t cyc_task_notify(TaskHandle_t h);

#define time(x)                 cyc_time(x)
#define xTaskCreatePinnedToCore cyc_task_create
#define xTaskCreate             cyc_task_create_any
#define xTaskNotifyGive         cyc_task_notify
