#pragma once
/* Host fake for the cycle suite: PSRAM is the heap. (A superset of
 * fakes_mqtt/esp_heap_caps.h, which this one shadows in that suite.) */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT     (1u << 2)
#define MALLOC_CAP_SPIRAM   (1u << 10)
static inline void *heap_caps_malloc(size_t n, uint32_t caps) { (void)caps; return malloc(n); }
size_t heap_caps_get_free_size(unsigned caps);
