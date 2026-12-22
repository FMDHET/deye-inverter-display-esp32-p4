/* The real mqtt_fwd.c for the cycle suite, with a fake MQTT client (the
 * header stubs of test/fakes_mqtt). Unlike test_mqtt_cmd.c nothing behind it
 * is faked here: a command the "broker" delivers runs into the real
 * deye_ctrl / deye_force / fronius_storage / energy manager of this binary,
 * and the state messages are built from their real status.
 *
 * The task loop is never started: the suite delivers events (the client's
 * task) and calls cyc_mqtt_publish_all() (the mqtt task) itself. */
#include "cyc_pre.h"
static TickType_t cyc_tick_count(void) { return 0; }
#define xTaskGetTickCount cyc_tick_count

#include "mqtt_fwd.c"

struct fake_mqtt_client { int dummy; };
static struct fake_mqtt_client f_client;

typedef struct { char topic[160]; char *data; } pub_t;
#define MAX_PUB 256
static pub_t f_pub[MAX_PUB];
static int   f_npub;

esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t *c) { (void)c; return &f_client; }
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t c, int id, esp_event_handler_t h, void *arg)
{ (void)c; (void)id; (void)h; (void)arg; return ESP_OK; }
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t c)   { (void)c; return ESP_OK; }
esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t c)    { (void)c; return ESP_OK; }
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t c) { (void)c; return ESP_OK; }
int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t c, const char *topic, int qos)
{ (void)c; (void)topic; (void)qos; return 1; }

/* Keeps the newest message per topic: that is what a subscriber sees. */
int esp_mqtt_client_publish(esp_mqtt_client_handle_t c, const char *topic, const char *data, int len, int qos, int retain)
{
    (void)c; (void)qos; (void)retain;
    int i;
    for (i = 0; i < f_npub; i++) if (!strcmp(f_pub[i].topic, topic)) break;
    if (i == f_npub) {
        if (f_npub >= MAX_PUB) return 1;
        snprintf(f_pub[i].topic, sizeof(f_pub[i].topic), "%s", topic);
        f_npub++;
    }
    size_t n = len > 0 ? (size_t)len : strlen(data);
    free(f_pub[i].data);
    f_pub[i].data = malloc(n + 1);
    memcpy(f_pub[i].data, data, n);
    f_pub[i].data[n] = '\0';
    return 1;
}

const char *cyc_mqtt_last(const char *topic)
{
    for (int i = 0; i < f_npub; i++) if (!strcmp(f_pub[i].topic, topic)) return f_pub[i].data;
    return NULL;
}

const char *cyc_mqtt_topic(const char *which)
{
    if (!strcmp(which, "state"))    return s_t_state;
    if (!strcmp(which, "em"))       return s_t_em;
    if (!strcmp(which, "mode_cmd")) return s_t_mode_cmd;
    if (!strcmp(which, "pwr_cmd"))  return s_t_pwr_cmd;
    if (!strcmp(which, "em_cmd"))   return s_t_em_cmd;
    return "";
}

void cyc_mqtt_boot(void)
{
    /* The stored settings as load_cfg() would deliver them: a broker, base
     * topic "tb", control allowed. Set directly so that the degraded-NVS
     * boot has its MQTT side as well. */
    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.enabled = 1; s_cfg.retain = 1; s_cfg.discovery = 1; s_cfg.lastwill = 1;
    snprintf(s_cfg.host, sizeof(s_cfg.host), "broker");
    snprintf(s_cfg.base, sizeof(s_cfg.base), "tb");
    normalize_cfg(&s_cfg);
    s_loaded = true;
    snprintf(s_devid, sizeof(s_devid), "deyedisp_cycle");
    mqtt_apply();
    mqtt_event_handler(NULL, NULL, MQTT_EVENT_CONNECTED, NULL);
    serve_requests();
}

void cyc_mqtt_deliver(const char *topic, const char *data, bool retained)
{
    esp_mqtt_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.event_id = MQTT_EVENT_DATA;
    ev.topic = (char *)topic;  ev.topic_len = (int)strlen(topic);
    ev.data = (char *)data;    ev.data_len = (int)strlen(data);
    ev.retain = retained;
    mqtt_event_handler(NULL, NULL, MQTT_EVENT_DATA, &ev);
}

void cyc_mqtt_publish_all(void)
{
    serve_requests();
    publish_state();
    publish_em_state();
}

/* What mqtt_fwd.c reads besides the control path: none of it takes part. */
void     mbt_get_cfg(uint8_t *level, uint8_t *mask) { *level = MBT_LVL_OFF; *mask = 0; }
void     mbt_set_cfg(uint8_t level, uint8_t mask) { (void)level; (void)mask; }
uint32_t mbt_last_seq(void) { return 0; }
const char *mbt_level_name(uint8_t level) { (void)level; return "off"; }
int      mbt_level_parse(const char *s) { (void)s; return 0; }
int      mbt_mask_parse(const char *s) { (void)s; return 0; }
int      mbt_rec_json(const mbt_rec_t *r, const char *name, const char *ip, char *buf, size_t cap)
{ (void)r; (void)name; (void)ip; (void)buf; (void)cap; return 0; }
int      mbt_since(uint32_t after, mbt_rec_t *out, int max, uint32_t *lost)
{ (void)after; (void)out; (void)max; if (lost) *lost = 0; return 0; }
bool     mbt_stats(int dev, bool window, bool reset_window, uint32_t now_up_ms, mbt_stats_t *out)
{ (void)dev; (void)window; (void)reset_window; (void)now_up_ms; memset(out, 0, sizeof(*out)); return false; }
int      mbt_stats_json(int dev, const mbt_stats_t *s, uint32_t now_up_ms, const char *name, const char *extra,
                        char *buf, size_t cap)
{ (void)dev; (void)s; (void)now_up_ms; (void)name; (void)extra; (void)buf; (void)cap; return -1; }
bool     mbt_wanted(const mbt_rec_t *r, uint8_t level, uint8_t mask) { (void)r; (void)level; (void)mask; return false; }
int    sock_census_json(char *buf, size_t cap) { (void)buf; (void)cap; return 0; }
void   sock_census_poll(void) {}
void   wifi_mgr_get_status(wifi_mgr_status_t *out) { memset(out, 0, sizeof(*out)); }
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type) { (void)type; memset(mac, 0xAB, 6); return ESP_OK; }
