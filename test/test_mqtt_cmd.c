#include "harness.h"

/* MQTT: which command may act, who builds the messages, when the price curve
 * goes out again, whether a refusal is visible -- and which order the one
 * retained exception may end (F15).
 *
 * Two layers. The pure decisions live in mqtt_cmd.h and are tested as such.
 * mqtt_fwd.c itself is included with a fake MQTT client (test/fakes_mqtt) and
 * a fake for every module it calls, all in this file -- so "the broker replays
 * a retained Aus after the reconnect" is a function call, not a WiFi drop. The
 * task loop is never started: the tests call the event handler (the client's
 * task) and serve_requests() / publish_*() (the mqtt task) in the order they
 * want to examine. */

#include <stdarg.h>
#include <stdlib.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* Not linked against fakes.c (its growing set of module fakes would collide
 * with the ones below); the clock the esp_timer fake reads lives here. */
int64_t fake_now_us;
static TickType_t fake_tick_count(void) { return 0; }
#define xTaskGetTickCount fake_tick_count

#include "mqtt_fwd.c"

/* ------------------------------ fake client ---------------------------- */

struct fake_mqtt_client { int dummy; };
static struct fake_mqtt_client f_client;

typedef struct { char topic[160]; char *data; int qos, retain; } pub_t;
#define MAX_PUB 512
static pub_t f_pub[MAX_PUB];
static int   f_npub;
static int   f_nsub;
static const char *f_fail_topic;        /* publishes to a topic containing this return -1 */

esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t *c) { (void)c; return &f_client; }
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t c, int id, esp_event_handler_t h, void *arg)
{ (void)c; (void)id; (void)h; (void)arg; return ESP_OK; }
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t c)   { (void)c; return ESP_OK; }
esp_err_t esp_mqtt_client_stop(esp_mqtt_client_handle_t c)    { (void)c; return ESP_OK; }
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t c) { (void)c; return ESP_OK; }
int esp_mqtt_client_subscribe(esp_mqtt_client_handle_t c, const char *topic, int qos)
{ (void)c; (void)topic; (void)qos; f_nsub++; return 1; }

int esp_mqtt_client_publish(esp_mqtt_client_handle_t c, const char *topic, const char *data, int len, int qos, int retain)
{
    (void)c;
    if (f_fail_topic && strstr(topic, f_fail_topic)) return -1;
    if (f_npub < MAX_PUB) {
        pub_t *p = &f_pub[f_npub];
        snprintf(p->topic, sizeof(p->topic), "%s", topic);
        size_t n = len > 0 ? (size_t)len : strlen(data);
        p->data = malloc(n + 1);
        memcpy(p->data, data, n);
        p->data[n] = '\0';
        p->qos = qos; p->retain = retain;
    }
    f_npub++;
    return 1;
}

static void pubs_clear(void)
{
    for (int i = 0; i < f_npub && i < MAX_PUB; i++) { free(f_pub[i].data); f_pub[i].data = NULL; }
    f_npub = 0;
}

/* Messages on exactly this topic since the last pubs_clear(). */
static int pub_count(const char *topic)
{
    int n = 0;
    for (int i = 0; i < f_npub && i < MAX_PUB; i++) if (!strcmp(f_pub[i].topic, topic)) n++;
    return n;
}

/* The newest one, NULL = none. */
static const char *pub_last(const char *topic)
{
    for (int i = (f_npub < MAX_PUB ? f_npub : MAX_PUB) - 1; i >= 0; i--)
        if (!strcmp(f_pub[i].topic, topic)) return f_pub[i].data;
    return NULL;
}

/* The k-th (0 = oldest) on this topic. */
static const char *pub_nth(const char *topic, int k)
{
    for (int i = 0; i < f_npub && i < MAX_PUB; i++)
        if (!strcmp(f_pub[i].topic, topic) && k-- == 0) return f_pub[i].data;
    return NULL;
}

static bool is_object(const char *j)
{
    size_t n = j ? strlen(j) : 0;
    return n >= 2 && j[0] == '{' && j[n - 1] == '}';
}

/* ----------------------------- module fakes ---------------------------- */

static struct {
    /* BYD */
    int byd_stop, byd_start;
    esp_err_t byd_start_ret;
    fronius_storage_status_t fs;
    /* timed Deye */
    int df_calls; deye_force_mode_t df_mode; uint16_t df_w;
    esp_err_t df_ret;
    deye_force_t df;
    /* classic Deye */
    int apply; deye_mode_t apply_mode; int apply_w;
    esp_err_t apply_ret;
    int retune, preset;
    /* The order in force as deye_ctrl keeps it: mode, source and a running
     * number that every new order raises (fake_order). */
    deye_mode_t mode; deye_src_t src; uint32_t seq;
    int release; uint32_t release_seq;
    esp_err_t release_ret;              /* deye_ctrl cannot end the order for a reason of its own */
    void (*before_release)(void);       /* runs between the handler's look and deye_ctrl's own test */
    /* energy manager */
    int set_mode; uint8_t set_mode_val;
    int cfg_set; em_cfg_t cfg;
    int request, want_fronius, lock_set;
    /* control log */
    int log; char log_src[CTL_LOG_SRC]; char log_text[CTL_LOG_TEXT];
    /* called in the middle of publish_em_state() */
    void (*mid_build)(void);
} F;

static price_set_t f_ps;
static uint32_t    f_rev;

void ctl_log(const char *src, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(F.log_text, sizeof(F.log_text), fmt, ap);
    va_end(ap);
    snprintf(F.log_src, sizeof(F.log_src), "%s", src);
    F.log++;
}

void fronius_storage_force_stop(const char *why) { (void)why; F.byd_stop++; F.fs.force = FRONIUS_FORCE_OFF; }
esp_err_t fronius_storage_force_start(fronius_force_t mode, uint16_t w, uint16_t minutes, float soc_pct,
                                      int64_t now, fronius_src_t src, uint32_t *seq)
{
    (void)w; (void)minutes; (void)soc_pct; (void)now; (void)src; (void)seq;
    F.byd_start++;
    if (F.byd_start_ret == ESP_OK) F.fs.force = mode;
    return F.byd_start_ret;
}
void fronius_storage_get(fronius_storage_status_t *out) { *out = F.fs; }

/* deye_ctrl's order book, as far as MQTT can see it: ONE order in force,
 * every new one gets the next number (order_put in deye_ctrl.c). Also what
 * the display, the web page or the plan do when a test lets them place an
 * order. */
static uint32_t fake_order(deye_src_t src, deye_mode_t mode)
{
    F.mode = mode; F.src = src;
    return ++F.seq;
}

/* The timed order, with what the real deye_force.c does to deye_ctrl: a start
 * is an order of deye_ctrl's under the caller's source -- DEYE_SRC_MQTT from
 * here, the SAME source the classic select uses -- and "Aus" ends its own
 * session by its number. */
esp_err_t deye_force_set_from(deye_src_t src, deye_force_mode_t mode, uint16_t w, uint16_t minutes, uint8_t soc,
                              int64_t now)
{
    (void)minutes; (void)soc; (void)now;
    F.df_calls++; F.df_mode = mode; F.df_w = w;
    if (F.df_ret != ESP_OK) return F.df_ret;
    if (mode == DEYE_FORCE_OFF) {
        if (F.df.mode && F.df.seq == F.seq && F.mode != DEYE_MODE_NORMAL) fake_order(src, DEYE_MODE_NORMAL);
        F.df.mode = DEYE_FORCE_OFF;
    } else {
        F.df.seq = fake_order(src, mode == DEYE_FORCE_CHARGE ? DEYE_MODE_FORCE_CHARGE : DEYE_MODE_FORCE_DISCHARGE);
        F.df.mode = (uint8_t)mode; F.df.src = (uint8_t)src;
    }
    return ESP_OK;
}
void deye_force_get(deye_force_t *out) { *out = F.df; }

esp_err_t deye_ctrl_apply_from(deye_src_t src, deye_mode_t mode, int power_w, uint32_t *seq)
{
    F.apply++; F.apply_mode = mode; F.apply_w = power_w;
    if (F.apply_ret != ESP_OK) return F.apply_ret;
    uint32_t n = fake_order(src, mode);
    if (seq) *seq = n;
    return ESP_OK;
}
/* Back to Normal for order `seq` and no other -- the number is tested in the
 * step that replaces the order, as in deye_ctrl.c. */
esp_err_t deye_ctrl_release(uint32_t seq, deye_src_t src)
{
    F.release++; F.release_seq = seq;
    if (F.before_release) { void (*f)(void) = F.before_release; F.before_release = NULL; f(); }
    if (seq != F.seq || F.mode == DEYE_MODE_NORMAL) return ESP_ERR_INVALID_STATE;
    if (F.release_ret != ESP_OK) return F.release_ret;
    fake_order(src, DEYE_MODE_NORMAL);
    return ESP_OK;
}
esp_err_t   deye_ctrl_retune(int power_w)     { (void)power_w; F.retune++; return ESP_OK; }   /* same order, same number */
esp_err_t   deye_ctrl_set_preset(int power_w) { (void)power_w; F.preset++; return ESP_OK; }
deye_mode_t deye_ctrl_get_mode(void)          { return F.mode; }
deye_src_t  deye_ctrl_get_source(void)        { return F.src; }
uint32_t    deye_ctrl_get_seq(void)           { return F.seq; }
int         deye_ctrl_get_user_power(void)    { return 3000; }
const char *deye_ctrl_mode_name(deye_mode_t m) { (void)m; return "x"; }

void em_cfg_get(em_cfg_t *out) { *out = F.cfg; }
esp_err_t em_cfg_set(const em_cfg_t *in, char *err, size_t errlen)
{
    (void)err; (void)errlen;
    F.cfg_set++; F.cfg = *in;
    return ESP_OK;
}
esp_err_t em_mgr_set_mode(uint8_t mode, char *err, size_t errlen)
{
    (void)err; (void)errlen;
    F.set_mode++; F.set_mode_val = mode;
    return ESP_OK;
}
void  em_mgr_get_status(em_status_t *out) { memset(out, 0, sizeof(*out)); out->mode = F.set_mode_val; }
void  em_mgr_request(const char *what)    { (void)what; F.request++; }
void  em_mgr_want_fronius(void)           { F.want_fronius++; }
float em_byd_soc_now(void)                { return 50.0f; }

void bat_cost_get(bat_cost_status_t *out)
{
    memset(out, 0, sizeof(*out));
    /* Half-way through the energy message: the status structs are read, part
     * of the JSON is written. */
    if (F.mid_build) { void (*f)(void) = F.mid_build; F.mid_build = NULL; f(); }
}
void      bat_lock_get(bat_t which, bat_lock_t *out) { (void)which; memset(out, 0, sizeof(*out)); }
esp_err_t bat_lock_set(bat_t which, bool on, uint32_t minutes, int64_t now)
{ (void)which; (void)on; (void)minutes; (void)now; F.lock_set++; return ESP_OK; }
bool byd_energy_get(double *chg_kwh, double *dis_kwh) { *chg_kwh = 1; *dis_kwh = 2; return true; }
int  em_savings_get(em_sav_day_t *out, int max) { (void)out; (void)max; return 0; }

void     price_feed_get(price_set_t *out) { *out = f_ps; }
uint32_t price_feed_rev(void)             { return f_rev; }

void modbus_rtu_get_deye_live(mb_deye_live_t *out) { memset(out, 0, sizeof(*out)); }
int  modbus_tcp_get_device_live(mb_dev_live_t *out, int max) { (void)out; (void)max; return 0; }
bool modbus_tcp_get_energy(int idx, mb_energy_t *out) { (void)idx; (void)out; return false; }
void modbus_tcp_get_status(modbus_tcp_status_t *out) { memset(out, 0, sizeof(*out)); }
const char *modbus_tcp_mfr_name(uint8_t mfr) { (void)mfr; return ""; }

static mqtt_cfg_t f_nvs_mqtt;
static bool       f_nvs_have;
esp_err_t nvs_store_get_mqtt(void *buf, size_t len)
{
    if (!f_nvs_have || len != sizeof(f_nvs_mqtt)) return ESP_FAIL;
    memcpy(buf, &f_nvs_mqtt, len);
    return ESP_OK;
}
esp_err_t nvs_store_set_mqtt(const void *buf, size_t len)
{
    if (len != sizeof(f_nvs_mqtt)) return ESP_FAIL;
    memcpy(&f_nvs_mqtt, buf, len);
    f_nvs_have = true;
    return ESP_OK;
}
esp_err_t nvs_store_set_mbt(uint8_t level, uint8_t mask) { (void)level; (void)mask; return ESP_OK; }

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
size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 100000; }
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type) { (void)type; memset(mac, 0xAB, 6); return ESP_OK; }

/* -------------------------------- helpers ------------------------------ */

#define T_STATE   "tb/state"
#define T_EM      "tb/energy"
#define T_PRICES  "tb/energy/prices"

static void broker_connects(void)
{
    mqtt_event_handler(NULL, NULL, MQTT_EVENT_CONNECTED, NULL);
}

/* The broker delivers a message; retained = replayed on (re)subscribe. */
static void deliver(const char *topic, const char *data, bool retained)
{
    esp_mqtt_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.event_id = MQTT_EVENT_DATA;
    ev.topic = (char *)topic;  ev.topic_len = (int)strlen(topic);
    ev.data = (char *)data;    ev.data_len = (int)strlen(data);
    ev.retain = retained;
    mqtt_event_handler(NULL, NULL, MQTT_EVENT_DATA, &ev);
}

static void set_base(const char *base)
{
    mqtt_cfg_t c;
    memset(&c, 0, sizeof(c));
    c.enabled = 1; c.retain = 1; c.discovery = 1; c.lastwill = 1;
    snprintf(c.host, sizeof(c.host), "broker");
    snprintf(c.base, sizeof(c.base), "%s", base);
    CHECK(mqtt_fwd_set_cfg(&c) == ESP_OK);
    s_restart = false;
    mqtt_apply();                       /* what the mqtt task does on s_restart */
}

/* A fresh device, connected to the broker with base topic "tb", everything
 * of the first connection already sent. */
static void boot(void)
{
    memset(&F, 0, sizeof(F));
    F.cfg.byd_ctrl = 1;
    memset(&f_ps, 0, sizeof(f_ps));
    f_ps.fetched = 1000; f_ps.fc_fetched = 2000;
    f_ps.total.t0 = 1766275200; f_ps.total.n = 4; f_ps.known = 4;
    for (int i = 0; i < 4; i++) f_ps.total.v[i] = 30.0f + (float)i;
    snprintf(f_ps.src, sizeof(f_ps.src), "tibber");
    f_rev = 1;
    f_fail_topic = NULL;
    memset(&s_cmd, 0, sizeof(s_cmd));
    s_retained_logged = false;
    s_classic_seq = 0;                  /* a restart forgets it, with the order it names */
    s_ff = (force_par_t){ 2000, 60, 80 };
    s_df = (force_par_t){ 3000, 60, 80 };
    snprintf(s_devid, sizeof(s_devid), "deyedisp_test");
    set_base("tb");
    broker_connects();
    serve_requests();
    pubs_clear();
    F.log = 0;
}

/* ------------------------- mqtt_cmd.h, pure ----------------------------- */

static void test_only_the_classic_stop_of_its_own_mode_survives_retain(void)
{
    /* not retained: everything acts */
    CHECK(mqtt_cmd_may_act(MQTT_CMD_EM, false, false));
    CHECK(mqtt_cmd_may_act(MQTT_CMD_DEYE_MODE, false, false));
    CHECK(mqtt_cmd_may_act(MQTT_CMD_DEYE_POWER, false, false));
    CHECK(mqtt_cmd_may_act(MQTT_CMD_TRACE, false, false));
    /* retained: nothing, ... */
    CHECK(!mqtt_cmd_may_act(MQTT_CMD_EM, true, false));
    CHECK(!mqtt_cmd_may_act(MQTT_CMD_EM, true, true));      /* no exception for the timed orders */
    CHECK(!mqtt_cmd_may_act(MQTT_CMD_DEYE_POWER, true, true));
    CHECK(!mqtt_cmd_may_act(MQTT_CMD_TRACE, true, true));
    CHECK(!mqtt_cmd_may_act(MQTT_CMD_DEYE_MODE, true, false));
    /* ... except "Normal" for a forced mode the classic select itself started */
    CHECK(mqtt_cmd_may_act(MQTT_CMD_DEYE_MODE, true, true));
}

/* F15: "its own" is an order NUMBER, not the source MQTT. */
static void test_the_selects_own_order_is_a_number(void)
{
    /* the select's order 7 is in force, a forced mode: "Normal" is its stop */
    CHECK(mqtt_cmd_stops_own(true, 7, 7, true));
    /* another payload is never a stop */
    CHECK(!mqtt_cmd_stops_own(false, 7, 7, true));
    /* nothing on record -- also when deye_ctrl has no order yet (number 0) */
    CHECK(!mqtt_cmd_stops_own(true, 0, 7, true));
    CHECK(!mqtt_cmd_stops_own(true, 0, 0, true));
    /* any other order in force, older or newer: void */
    CHECK(!mqtt_cmd_stops_own(true, 7, 8, true));
    CHECK(!mqtt_cmd_stops_own(true, 7, 6, true));
    CHECK(!mqtt_cmd_stops_own(true, 7, 0xFFFFFFFFu, true));
    /* the number still stands but nothing is forced: nothing to end */
    CHECK(!mqtt_cmd_stops_own(true, 7, 7, false));
}

static void test_curve_mark(void)
{
    mqtt_curve_mark_t m;
    memset(&m, 0, sizeof(m));
    CHECK(!mqtt_curve_due(&m, 1, 10, 20, 0));       /* no prices yet: nothing to send */
    CHECK(mqtt_curve_due(&m, 1, 10, 20, 96));       /* never sent */
    mqtt_curve_book(&m, -1, 1, 10, 20);             /* the client refused it */
    CHECK(mqtt_curve_due(&m, 1, 10, 20, 96));
    mqtt_curve_book(&m, 0, 1, 10, 20);              /* msg id 0 is a success (QoS 0) */
    CHECK(!mqtt_curve_due(&m, 1, 10, 20, 96));
    CHECK(mqtt_curve_due(&m, 2, 10, 20, 96));       /* content changed, stamps did not */
    CHECK(mqtt_curve_due(&m, 1, 11, 20, 96));
    CHECK(mqtt_curve_due(&m, 1, 10, 21, 96));
    mqtt_curve_book(&m, 7, 2, 10, 20);
    CHECK(!mqtt_curve_due(&m, 2, 10, 20, 96));
    mqtt_curve_reset(&m);                           /* new connection / base topic */
    CHECK(mqtt_curve_due(&m, 2, 10, 20, 96));
}

static void test_a_new_connection_asks_for_everything(void)
{
    CHECK_I(mqtt_req_expand(0), 0);
    CHECK_I(mqtt_req_expand(MQTT_REQ_STATE), MQTT_REQ_STATE);
    uint32_t r = mqtt_req_expand(MQTT_REQ_CONNECT);
    CHECK(r & MQTT_REQ_STATE);
    CHECK(r & MQTT_REQ_EM);
    CHECK(r & MQTT_REQ_ENERGY);
    CHECK(r & MQTT_REQ_TRACE_CFG);
}

static void test_result_text_is_json_safe(void)
{
    char a[16];
    mqtt_cmd_ascii(a, sizeof(a), "La\"d\\en\xc3\xa4\n!");
    CHECK(!strcmp(a, "Laden!"));
    mqtt_cmd_ascii(a, 4, "abcdefg");
    CHECK(!strcmp(a, "abc"));

    char t[32];
    snprintf(t, sizeof(t), "ab\"c\\d\te");
    mqtt_cmd_json_text(t);
    CHECK(!strcmp(t, "abcde"));

    /* "ä" = C3 A4, cut after the lead byte by a full buffer */
    char cut[4];
    snprintf(cut, sizeof(cut), "ab\xc3\xa4");
    CHECK_I((unsigned char)cut[2], 0xC3);
    mqtt_cmd_json_text(cut);
    CHECK(!strcmp(cut, "ab"));

    /* "–" = E2 80 93, cut after two of three bytes */
    char cut3[5];
    snprintf(cut3, sizeof(cut3), "ab\xe2\x80\x93");
    mqtt_cmd_json_text(cut3);
    CHECK(!strcmp(cut3, "ab"));

    /* complete characters stay */
    snprintf(t, sizeof(t), "gr\xc3\xb6\xc3\x9f" "e \xe2\x80\x93");
    mqtt_cmd_json_text(t);
    CHECK(!strcmp(t, "gr\xc3\xb6\xc3\x9f" "e \xe2\x80\x93"));
    snprintf(t, sizeof(t), "x");
    mqtt_cmd_json_text(t);
    CHECK(!strcmp(t, "x"));
    t[0] = '\0';
    mqtt_cmd_json_text(t);
    CHECK(t[0] == '\0');
}

/* ------------------- D1: retained stop, mode, settings ------------------ */

static void test_a_retained_byd_stop_leaves_the_web_order_alone(void)
{
    boot();
    F.fs.force = FRONIUS_FORCE_CHARGE;          /* started on the web page meanwhile */
    broker_connects();                          /* reconnect: the broker replays */
    deliver("tb/em/byd_force/set", "Aus", true);
    CHECK_I(F.byd_stop, 0);
    CHECK_I(F.fs.force, FRONIUS_FORCE_CHARGE);

    deliver("tb/em/byd_force/set", "Aus", false);   /* someone presses stop now */
    CHECK_I(F.byd_stop, 1);
    CHECK_I(F.fs.force, FRONIUS_FORCE_OFF);
}

static void test_a_retained_deye_stop_leaves_the_web_order_alone(void)
{
    boot();
    F.df.mode = DEYE_FORCE_CHARGE;              /* started on the web page meanwhile */
    broker_connects();
    deliver("tb/em/deye_force/set", "Aus", true);
    CHECK_I(F.df_calls, 0);
    CHECK_I(F.df.mode, DEYE_FORCE_CHARGE);

    deliver("tb/em/deye_force/set", "Aus", false);
    CHECK_I(F.df_calls, 1);
    CHECK_I(F.df_mode, DEYE_FORCE_OFF);
}

static void test_a_retained_start_still_does_not_act(void)
{
    boot();
    deliver("tb/em/byd_force/set", "Laden", true);
    deliver("tb/em/deye_force/set", "Entladen", true);
    CHECK_I(F.byd_start, 0);
    CHECK_I(F.df_calls, 0);
    deliver("tb/em/byd_force/set", "Laden", false);
    deliver("tb/em/deye_force/set", "Entladen", false);
    CHECK_I(F.byd_start, 1);
    CHECK_I(F.df_calls, 1);
}

static void test_retained_mode_and_settings_do_not_overwrite_local_changes(void)
{
    boot();
    F.cfg.soc_max_pct = 90;                     /* changed on the web page */
    F.set_mode_val = EM_MODE_AUTO;
    broker_connects();
    deliver("tb/em/mode/set", "Aus", true);
    deliver("tb/em/soc_max/set", "50", true);
    deliver("tb/em/byd_ctrl/set", "0", true);
    deliver("tb/em/deye_lock/set", "1", true);
    deliver("tb/em/refresh/set", "prices", true);
    deliver("tb/em/byd_force_w/set", "4000", true);
    CHECK_I(F.set_mode, 0);
    CHECK_I(F.cfg_set, 0);
    CHECK_I(F.cfg.soc_max_pct, 90);
    CHECK_I(F.lock_set, 0);
    CHECK_I(F.request, 0);
    CHECK_I(s_ff.w, 2000);
    /* the first ignored one is in the control log, the rest are not repeated */
    CHECK_I(F.log, 1);
    CHECK(strstr(F.log_text, "retained") != NULL);
    /* not a command result: nobody pressed anything */
    CHECK(s_cmd.text[0] == '\0');

    deliver("tb/em/mode/set", "Aus", false);
    deliver("tb/em/soc_max/set", "50", false);
    CHECK_I(F.set_mode, 1);
    CHECK_I(F.set_mode_val, EM_MODE_OFF);
    CHECK_I(F.cfg_set, 1);
    CHECK_I(F.cfg.soc_max_pct, 50);
}

static void test_classic_retained_normal_only_ends_the_selects_own_order(void)
{
    boot();
    /* somebody else's forced mode: never */
    fake_order(DEYE_SRC_WEB, DEYE_MODE_FORCE_CHARGE);
    deliver("tb/deye/mode/set", "Normal", true);
    fake_order(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE);
    deliver("tb/deye/mode/set", "Normal", true);
    deliver("tb/deye/mode/set", "Laden", true);     /* a retained start: never */
    deliver("tb/deye/power/set", "5000", true);
    CHECK_I(F.apply, 0);
    CHECK_I(F.release, 0);
    CHECK_I(F.retune + F.preset, 0);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(F.src, DEYE_SRC_PLAN);

    /* The select's own: started live, the stop published retained while the
     * display was offline and replayed at the reconnect. */
    deliver("tb/deye/mode/set", "Laden", false);
    uint32_t own = F.seq;
    CHECK_I(F.apply, 1);
    CHECK_I(F.src, DEYE_SRC_MQTT);
    CHECK_I(s_classic_seq, own);
    F.log = 0;
    broker_connects();
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.release, 1);
    CHECK_I(F.release_seq, own);                    /* that order, by its number */
    CHECK_I(F.apply, 1);                            /* not a plain apply of Normal, which ends whatever runs */
    CHECK_I(F.mode, DEYE_MODE_NORMAL);
    CHECK_I(F.src, DEYE_SRC_MQTT);
    CHECK_I(s_classic_seq, 0);
    /* it acted, so it is visible: control log and command result */
    CHECK_I(F.log, 1);
    CHECK(!strcmp(F.log_src, "MQTT"));
    CHECK(strstr(F.log_text, "retained") != NULL);
    CHECK(strstr(s_cmd.text, "Normal (retained) angenommen") != NULL);
    CHECK(!s_cmd.refused);

    /* used up: the replay of the next reconnect ends nothing -- not even a
     * forced mode under MQTT's source, when the select did not start it */
    fake_order(DEYE_SRC_MQTT, DEYE_MODE_FORCE_CHARGE);
    broker_connects();
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.release, 1);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
}

/* ---------- F15: the exception hangs on the order number, not on MQTT ---- */

/* The Prüffall: a timed MQTT order runs, the broker replays the classic
 * select's retained "Normal" at the reconnect. Both carry DEYE_SRC_MQTT. */
static void test_f15_a_retained_normal_does_not_end_the_timed_mqtt_order(void)
{
    boot();
    deliver("tb/em/deye_force/set", "Laden", false);
    uint32_t timed = F.seq;
    CHECK(timed != 0);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(F.src, DEYE_SRC_MQTT);                  /* the source that used to open the exception */
    CHECK_I(F.df.mode, DEYE_FORCE_CHARGE);
    char before[sizeof(s_cmd.text)];
    memcpy(before, s_cmd.text, sizeof(before));
    F.log = 0;

    broker_connects();                              /* reconnect: the broker replays */
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.seq, timed);                          /* the timed order is still the one in force */
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(F.df.mode, DEYE_FORCE_CHARGE);
    CHECK_I(F.release, 0);
    CHECK_I(F.apply, 0);
    /* an ignored retained command: one line in the control log, no command result */
    CHECK_I(F.log, 1);
    CHECK(strstr(F.log_text, "ignoriert") != NULL);
    CHECK(!strcmp(s_cmd.text, before));
    CHECK(s_req & MQTT_REQ_STATE);                  /* and Home Assistant is shown the real mode */
    serve_requests();
    CHECK(strstr(pub_last(T_STATE), "\"deye_mode\":\"Laden\"") != NULL);

    /* every later reconnect the same */
    broker_connects();
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.seq, timed);
    CHECK_I(F.release, 0);

    /* a stop that is meant still ends it: the timed "Aus", sent anew ... */
    deliver("tb/em/deye_force/set", "Aus", false);
    CHECK_I(F.mode, DEYE_MODE_NORMAL);
    CHECK_I(F.df.mode, DEYE_FORCE_OFF);

    /* ... or a "Normal" of the select that somebody presses now */
    deliver("tb/em/deye_force/set", "Entladen", false);
    CHECK_I(F.mode, DEYE_MODE_FORCE_DISCHARGE);
    deliver("tb/deye/mode/set", "Normal", false);
    CHECK_I(F.mode, DEYE_MODE_NORMAL);
    CHECK_I(F.release, 0);                          /* a fresh Normal is a plain order, as before */
}

/* "Bei einem dazwischenliegenden Auftragswechsel die Freigabe verwerfen":
 * the select did start a forced mode, but another order replaced it. */
static void test_f15_an_order_in_between_voids_the_exception(void)
{
    /* replaced by MQTT's timed order: same source, same mode */
    boot();
    deliver("tb/deye/mode/set", "Laden", false);
    uint32_t own = F.seq;
    deliver("tb/em/deye_force/set", "Laden", false);
    uint32_t timed = F.seq;
    CHECK(timed != own);
    CHECK_I(F.src, DEYE_SRC_MQTT);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
    broker_connects();
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.seq, timed);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(F.release, 0);

    /* replaced on the web page */
    boot();
    deliver("tb/deye/mode/set", "Laden", false);
    uint32_t web = fake_order(DEYE_SRC_WEB, DEYE_MODE_FORCE_DISCHARGE);
    broker_connects();
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.seq, web);
    CHECK_I(F.mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(F.release, 0);

    /* it ran out (deye_ctrl's time limit), later the plan charges */
    boot();
    deliver("tb/deye/mode/set", "Entladen", false);
    fake_order(DEYE_SRC_SYSTEM, DEYE_MODE_NORMAL);
    uint32_t plan = fake_order(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE);
    broker_connects();
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.seq, plan);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(F.release, 0);

    /* The plan charges and the classic power NUMBER takes it over: an order
     * with source MQTT, but its mode was not the select's choice. */
    boot();
    fake_order(DEYE_SRC_PLAN, DEYE_MODE_FORCE_CHARGE);
    deliver("tb/deye/power/set", "5000", false);
    uint32_t taken = F.seq;
    CHECK_I(F.apply, 1);
    CHECK_I(F.src, DEYE_SRC_MQTT);
    CHECK_I(s_classic_seq, 0);
    broker_connects();
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.seq, taken);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(F.release, 0);

    /* A new power for the select's OWN order is no new order: the session and
     * its number stay, and so does the exception. */
    boot();
    deliver("tb/deye/mode/set", "Laden", false);
    own = F.seq;
    deliver("tb/deye/power/set", "4000", false);
    CHECK_I(F.retune, 1);
    CHECK_I(F.seq, own);
    broker_connects();
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.release, 1);
    CHECK_I(F.release_seq, own);
    CHECK_I(F.mode, DEYE_MODE_NORMAL);
}

/* The handler looks first and ends then. An order placed in between -- the
 * web page, on another task -- must not be ended in place of the select's:
 * deye_ctrl tests the number again in the step that places Normal. */
static void web_discharge_right_now(void)
{
    fake_order(DEYE_SRC_WEB, DEYE_MODE_FORCE_DISCHARGE);
}

static void test_f15_an_order_placed_during_the_stop_is_not_ended(void)
{
    boot();
    deliver("tb/deye/mode/set", "Laden", false);
    uint32_t own = F.seq;
    char before[sizeof(s_cmd.text)];
    memcpy(before, s_cmd.text, sizeof(before));
    F.log = 0;
    F.before_release = web_discharge_right_now;
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK(F.before_release == NULL);                /* the hook ran */
    CHECK_I(F.release, 1);                          /* it was tried, with the select's number ... */
    CHECK_I(F.release_seq, own);
    CHECK_I(F.seq, own + 1);                        /* ... and the web's order stands */
    CHECK_I(F.mode, DEYE_MODE_FORCE_DISCHARGE);
    CHECK_I(F.src, DEYE_SRC_WEB);
    CHECK_I(s_classic_seq, 0);                      /* nothing of the select's is left */
    CHECK(!strcmp(s_cmd.text, before));             /* an ignored replay, not a command result */
    CHECK_I(F.log, 1);
    CHECK(strstr(F.log_text, "ignoriert") != NULL);

    broker_connects();                              /* and it stays void */
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.release, 1);
    CHECK_I(F.mode, DEYE_MODE_FORCE_DISCHARGE);
}

static void test_f15_the_record_follows_the_selects_orders(void)
{
    boot();
    CHECK_I(s_classic_seq, 0);
    deliver("tb/deye/mode/set", "Normal", true);    /* nothing on record, nothing forced */
    CHECK_I(F.release, 0);
    CHECK_I(F.apply, 0);

    deliver("tb/deye/mode/set", "Laden", false);
    uint32_t a = F.seq;
    CHECK_I(s_classic_seq, a);

    /* a refused change: order a still runs and is still the select's */
    F.apply_ret = ESP_FAIL;
    deliver("tb/deye/mode/set", "Entladen", false);
    CHECK_I(F.seq, a);
    CHECK_I(s_classic_seq, a);

    /* an accepted one: the new number */
    F.apply_ret = ESP_OK;
    deliver("tb/deye/mode/set", "Entladen", false);
    uint32_t b = F.seq;
    CHECK(b != a);
    CHECK_I(s_classic_seq, b);

    /* a "Normal" somebody presses ends it; nothing of the select's is left */
    deliver("tb/deye/mode/set", "Normal", false);
    CHECK_I(F.mode, DEYE_MODE_NORMAL);
    CHECK_I(s_classic_seq, 0);
    fake_order(DEYE_SRC_DISPLAY, DEYE_MODE_FORCE_CHARGE);
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.release, 0);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
}

/* deye_ctrl refuses to end the order for a reason of its own (none today;
 * the order number was right): that is a refusal the operator sees, and the
 * order stays the select's -- the next replay, or a fresh Normal, can end it. */
static void test_f15_a_stop_deye_ctrl_refuses_is_reported_and_stays_possible(void)
{
    boot();
    deliver("tb/deye/mode/set", "Laden", false);
    uint32_t own = F.seq;
    F.log = 0;
    F.release_ret = ESP_FAIL;
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.release, 1);
    CHECK_I(F.seq, own);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK_I(s_classic_seq, own);
    CHECK(s_cmd.refused);
    CHECK(strstr(s_cmd.text, "Normal (retained) abgelehnt") != NULL);
    CHECK_I(F.log, 1);
    CHECK(!strcmp(F.log_src, "MQTT"));

    F.release_ret = ESP_OK;
    broker_connects();
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.release, 2);
    CHECK_I(F.mode, DEYE_MODE_NORMAL);
    CHECK_I(s_classic_seq, 0);
    CHECK(!s_cmd.refused);
}

/* Control switched off beats the exception as it beats everything else. */
static void test_f15_the_exception_loses_to_control_switched_off(void)
{
    boot();
    deliver("tb/deye/mode/set", "Laden", false);
    uint32_t own = F.seq;
    s_cfg.deny_ctrl = 1;                            /* a subscription the broker still holds */
    deliver("tb/deye/mode/set", "Normal", true);
    CHECK_I(F.release, 0);
    CHECK_I(F.seq, own);
    CHECK_I(F.mode, DEYE_MODE_FORCE_CHARGE);
    CHECK(s_cmd.refused);
    s_cfg.deny_ctrl = 0;
}

/* --------------- D2: only the mqtt task builds the messages ------------- */

static void test_the_event_handler_publishes_no_state(void)
{
    boot();
    deliver("tb/deye/mode/set", "Laden", false);
    deliver("tb/em/soc_max/set", "70", false);
    deliver("tb/em/byd_force/set", "Aus", false);
    deliver("tb/deye/mode/set", "Unsinn", false);
    CHECK_I(f_npub, 0);                         /* nothing at all from the handler */
    CHECK(s_req & MQTT_REQ_STATE);
    CHECK(s_req & MQTT_REQ_EM);

    serve_requests();                           /* the mqtt task */
    CHECK_I(pub_count(T_STATE), 1);
    CHECK_I(pub_count(T_EM), 1);
    CHECK_I(s_req, 0);
    serve_requests();                           /* nothing asked, nothing sent */
    CHECK_I(pub_count(T_STATE), 1);
}

static void test_on_connect_the_handler_only_announces_and_subscribes(void)
{
    boot();
    f_nsub = 0;
    broker_connects();
    CHECK_I(f_npub, 1);                         /* "online" */
    CHECK_I(pub_count("tb/availability"), 1);
    CHECK(f_nsub >= 4);
    CHECK(s_req & MQTT_REQ_CONNECT);

    serve_requests();
    CHECK_I(pub_count(T_STATE), 1);
    CHECK_I(pub_count(T_EM), 1);
    CHECK_I(pub_count(T_PRICES), 1);
    CHECK(f_npub > 40);                         /* the discovery configs */
}

static int f_mid_pubs_before, f_mid_pubs_after;
static void command_in_the_middle(void)
{
    f_mid_pubs_before = f_npub;
    deliver("tb/em/byd_force_w/set", "4000", false);
    deliver("tb/em/byd_force_min/set", "30", false);
    deliver("tb/em/byd_force_soc/set", "55", false);
    f_mid_pubs_after = f_npub;
}

static void test_a_command_during_the_build_gets_its_own_message(void)
{
    boot();
    F.mid_build = command_in_the_middle;
    publish_em_state();                         /* the periodic message, interrupted half-way */
    CHECK(F.mid_build == NULL);                 /* the hook ran */
    CHECK_I(f_mid_pubs_after, f_mid_pubs_before);   /* the handler sent nothing into it */
    CHECK_I(pub_count(T_EM), 1);
    const char *first = pub_last(T_EM);
    CHECK(is_object(first));
    /* one state: all three parameters as they were when the build began */
    CHECK(strstr(first, "\"byd_force_w\":2000,\"byd_force_min\":60,\"byd_force_soc\":80") != NULL);

    serve_requests();                           /* the requested second message */
    CHECK_I(pub_count(T_EM), 2);
    const char *second = pub_last(T_EM);
    CHECK(is_object(second));
    CHECK(strstr(second, "\"byd_force_w\":4000,\"byd_force_min\":30,\"byd_force_soc\":55") != NULL);
    CHECK(is_object(pub_nth(T_EM, 0)));         /* the first one is still what it was */
    CHECK(strstr(pub_nth(T_EM, 0), "\"byd_force_w\":2000") != NULL);
}

/* ------------------------- B3: the price curve -------------------------- */

static void test_curve_goes_out_when_the_content_changes(void)
{
    boot();
    publish_em_state();
    publish_em_state();
    CHECK_I(pub_count(T_PRICES), 0);            /* sent at the connect, unchanged since */

    /* Energy-Charts fills in tomorrow: both timestamps stay as they are. */
    f_ps.total.n = 8;
    for (int i = 4; i < 8; i++) f_ps.total.v[i] = 20.0f;
    f_rev++;
    publish_em_state();
    CHECK_I(pub_count(T_PRICES), 1);
    CHECK(strstr(pub_last(T_PRICES), "20.00") != NULL);
    publish_em_state();
    CHECK_I(pub_count(T_PRICES), 1);

    f_ps.fetched++;                             /* the timestamps still count */
    publish_em_state();
    CHECK_I(pub_count(T_PRICES), 2);
}

static void test_curve_is_booked_only_when_the_client_took_it(void)
{
    boot();
    f_rev++;
    f_fail_topic = "energy/prices";
    publish_em_state();
    publish_em_state();
    CHECK_I(pub_count(T_PRICES), 0);
    f_fail_topic = NULL;
    publish_em_state();                         /* still due */
    CHECK_I(pub_count(T_PRICES), 1);
    publish_em_state();
    CHECK_I(pub_count(T_PRICES), 1);
}

static void test_everything_goes_out_again_after_reconnect_and_base_change(void)
{
    boot();
    s_bat_disc = 3; s_en_disc = 0;              /* announced on the old connection */

    broker_connects();                          /* plain reconnect, nothing changed */
    serve_requests();
    CHECK_I(pub_count(T_PRICES), 1);
    CHECK_I(pub_count(T_STATE), 1);
    CHECK_I(pub_count(T_EM), 1);
    CHECK(pub_count("homeassistant/sensor/deyedisp_test/byd_bat_charge_kwh/config") >= 1);
    pubs_clear();

    set_base("neu");                            /* new base topic (or broker) */
    CHECK(!s_curve.sent);
    CHECK_I(s_req, 0);                          /* requests for the old client are void */
    broker_connects();
    serve_requests();
    CHECK_I(pub_count("neu/energy/prices"), 1);
    CHECK_I(pub_count("neu/state"), 1);
    CHECK_I(pub_count("neu/energy"), 1);
    CHECK_I(pub_count(T_PRICES), 0);
}

/* --------------------- A5: a refusal is visible ------------------------- */

static void test_a_refused_deye_command_shows_in_log_and_state(void)
{
    boot();
    F.apply_ret = ESP_ERR_INVALID_STATE;
    deliver("tb/deye/mode/set", "Laden", false);
    CHECK_I(F.apply, 1);
    CHECK_I(F.log, 1);
    CHECK(!strcmp(F.log_src, "MQTT"));
    CHECK(strstr(F.log_text, "abgelehnt") != NULL);
    serve_requests();
    const char *j = pub_last(T_STATE);
    CHECK(is_object(j));
    CHECK(strstr(j, "\"cmd_refused\":1") != NULL);
    CHECK(strstr(j, "\"cmd_result\":\"Deye Laden 3000 W abgelehnt") != NULL);
    CHECK(strstr(j, "\"cmd_at\":\"20") != NULL);

    /* the next accepted command clears the flag and leaves no log line */
    F.apply_ret = ESP_OK;
    deliver("tb/deye/mode/set", "Laden", false);
    CHECK_I(F.log, 1);
    serve_requests();
    j = pub_last(T_STATE);
    CHECK(strstr(j, "\"cmd_refused\":0") != NULL);
    CHECK(strstr(j, "angenommen") != NULL);
}

static void test_refused_timed_orders_show_too(void)
{
    boot();
    F.cfg.byd_ctrl = 0;
    deliver("tb/em/byd_force/set", "Entladen", false);
    CHECK_I(F.byd_start, 0);
    CHECK_I(F.log, 1);
    CHECK(strstr(F.log_text, "BYD-Steuerung nicht erlaubt") != NULL);

    F.cfg.byd_ctrl = 1;
    F.byd_start_ret = ESP_ERR_INVALID_STATE;
    deliver("tb/em/byd_force/set", "Laden", false);
    CHECK_I(F.byd_start, 1);
    CHECK_I(F.log, 2);

    F.df_ret = DEYE_FORCE_ERR_NO_SOC;
    deliver("tb/em/deye_force/set", "Entladen", false);
    CHECK_I(F.log, 3);
    CHECK(strstr(F.log_text, "kein aktueller Ladestand") != NULL);
    serve_requests();
    const char *j = pub_last(T_STATE);
    CHECK(is_object(j));
    CHECK(strstr(j, "\"cmd_refused\":1") != NULL);
    CHECK(strstr(j, "kein aktueller Ladestand") != NULL);

    /* F16: a charge without a control bus is no "missing SoC" */
    F.df_ret = DEYE_ERR_NO_BUS;
    deliver("tb/em/deye_force/set", "Laden", false);
    CHECK_I(F.log, 4);
    CHECK(strstr(F.log_text, "kein Steuerbus") != NULL);
    CHECK(strstr(F.log_text, "Ladestand") == NULL);
    /* ... the manager not running, nor a clock not set */
    F.df_ret = DEYE_ERR_NO_MONITOR;
    deliver("tb/em/deye_force/set", "Laden", false);
    CHECK(strstr(F.log_text, "Energiemanager") != NULL);
    F.df_ret = DEYE_ERR_NO_CLOCK;
    deliver("tb/em/deye_force/set", "Laden", false);
    CHECK(strstr(F.log_text, "Uhrzeit") != NULL);
}

static void test_a_garbage_payload_cannot_break_the_state_json(void)
{
    boot();
    deliver("tb/deye/mode/set", "La\"den\\\xc3", false);
    CHECK_I(F.apply, 0);
    serve_requests();
    const char *j = pub_last(T_STATE);
    CHECK(is_object(j));
    CHECK(strstr(j, "\"cmd_result\":\"Deye-Modus '?' unbekannt\"") != NULL);
    bool ascii = true;                          /* nothing of the payload's bytes got in */
    for (const char *p = j; *p; p++) if ((unsigned char)*p >= 0x80) ascii = false;
    CHECK(ascii);

    /* before any command */
    boot();
    publish_state();
    j = pub_last(T_STATE);
    CHECK(strstr(j, "\"cmd_result\":\"noch kein Befehl\",\"cmd_refused\":0,\"cmd_at\":null") != NULL);
}

int main(void)
{
    RUN(test_only_the_classic_stop_of_its_own_mode_survives_retain);
    RUN(test_the_selects_own_order_is_a_number);
    RUN(test_curve_mark);
    RUN(test_a_new_connection_asks_for_everything);
    RUN(test_result_text_is_json_safe);

    RUN(test_a_retained_byd_stop_leaves_the_web_order_alone);
    RUN(test_a_retained_deye_stop_leaves_the_web_order_alone);
    RUN(test_a_retained_start_still_does_not_act);
    RUN(test_retained_mode_and_settings_do_not_overwrite_local_changes);
    RUN(test_classic_retained_normal_only_ends_the_selects_own_order);

    RUN(test_f15_a_retained_normal_does_not_end_the_timed_mqtt_order);
    RUN(test_f15_an_order_in_between_voids_the_exception);
    RUN(test_f15_an_order_placed_during_the_stop_is_not_ended);
    RUN(test_f15_the_record_follows_the_selects_orders);
    RUN(test_f15_a_stop_deye_ctrl_refuses_is_reported_and_stays_possible);
    RUN(test_f15_the_exception_loses_to_control_switched_off);

    RUN(test_the_event_handler_publishes_no_state);
    RUN(test_on_connect_the_handler_only_announces_and_subscribes);
    RUN(test_a_command_during_the_build_gets_its_own_message);

    RUN(test_curve_goes_out_when_the_content_changes);
    RUN(test_curve_is_booked_only_when_the_client_took_it);
    RUN(test_everything_goes_out_again_after_reconnect_and_base_change);

    RUN(test_a_refused_deye_command_shows_in_log_and_state);
    RUN(test_refused_timed_orders_show_too);
    RUN(test_a_garbage_payload_cannot_break_the_state_json);

    (void)mqtt_task;                    /* never started on the host */
    return t_report("mqtt_cmd");
}
