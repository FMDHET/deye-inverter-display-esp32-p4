#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
typedef struct fake_mqtt_client *esp_mqtt_client_handle_t;
typedef const char *esp_event_base_t;
#define ESP_EVENT_ANY_ID (-1)
typedef enum { MQTT_EVENT_ANY = -1, MQTT_EVENT_ERROR = 0, MQTT_EVENT_CONNECTED, MQTT_EVENT_DISCONNECTED,
               MQTT_EVENT_SUBSCRIBED, MQTT_EVENT_UNSUBSCRIBED, MQTT_EVENT_PUBLISHED, MQTT_EVENT_DATA } esp_mqtt_event_id_t;
typedef enum { MQTT_TRANSPORT_OVER_TCP = 1 } esp_mqtt_transport_t;
typedef struct {
    esp_mqtt_event_id_t event_id;
    char *data; int data_len;
    char *topic; int topic_len;
    int msg_id; bool retain;
} esp_mqtt_event_t;
typedef esp_mqtt_event_t *esp_mqtt_event_handle_t;
typedef struct {
    struct { struct { const char *hostname; uint32_t port; esp_mqtt_transport_t transport; } address; } broker;
    struct { const char *username; struct { const char *password; } authentication; } credentials;
    struct { struct { const char *topic, *msg; int qos; int retain; } last_will; } session;
} esp_mqtt_client_config_t;
typedef void (*esp_event_handler_t)(void *, esp_event_base_t, int32_t, void *);
esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t *c);
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t c, int id, esp_event_handler_t h, void *arg);
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t c);
esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t c);
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t c);
int esp_mqtt_client_publish(esp_mqtt_client_handle_t c, const char *topic, const char *data, int len, int qos, int retain);
int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t c, const char *topic, int qos);
