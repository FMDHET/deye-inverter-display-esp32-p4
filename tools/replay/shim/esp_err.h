#pragma once
/* Host stand-in for the one IDF header main/em_cfg.h pulls in. The replay
 * only uses em_cfg.h's record, defaults and inline helpers -- nothing here
 * ever returns an error. */
typedef int esp_err_t;
#define ESP_OK   0
#define ESP_FAIL (-1)
