#include "mqtt_fwd.h"
#include "modbus_tcp.h"
#include "nvs_store.h"
#include "deye_ctrl.h"
#include "em_cfg.h"
#include "energy_mgr.h"
#include "price_feed.h"
#include "fronius_storage.h"
#include "bat_lock.h"
#include "deye_force.h"
#include "modbus_rtu.h"
#include "byd_energy.h"
#include "bat_cost.h"
#include "em_savings.h"
#include "deye_ctrl.h"
#include "mb_trace.h"
#include "sock_census.h"
#include "wifi_mgr.h"
#include "ctl_log.h"
#include "mqtt_cmd.h"

#include <stdarg.h>
#include <stdlib.h>
#include <math.h>
#include <time.h>

#include <string.h>
#include <strings.h>
#include <stdio.h>

#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "mqtt_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "mqtt";

static mqtt_cfg_t              s_cfg;
static mqtt_fwd_status_t       s_st;
static esp_mqtt_client_handle_t s_client;
static portMUX_TYPE            s_mux = portMUX_INITIALIZER_UNLOCKED;

static char s_devid[20];                 /* "deyedisp_aabbcc"        */
static char s_t_avail[64], s_t_state[80];/* availability / state topics */
static char s_t_mode_cmd[96], s_t_pwr_cmd[96]; /* Deye control command topics */
static char s_t_em[80], s_t_em_prices[96], s_t_em_cmd[96];  /* energy manager */
static bool s_loaded;                    /* config loaded from NVS yet? */

/* ------------------------- "publish now" -------------------------------
 * ONLY the mqtt task builds and publishes the messages: the status structs
 * and JSON buffers below are static and shared, and the client's event
 * handler used to call the same publish functions from its own task -- a
 * command arriving during the periodic message could change the content
 * half-way through. The handler now raises a request (MQTT_REQ_*) and wakes
 * the task; the task takes the requests and builds each message from one
 * snapshot. */
static TaskHandle_t s_task;
static uint32_t     s_req;               /* MQTT_REQ_*, under s_mux */

static void req_raise(uint32_t bits)
{
    portENTER_CRITICAL(&s_mux); s_req |= bits; portEXIT_CRITICAL(&s_mux);
    if (s_task) xTaskNotifyGive(s_task);
}

/* --------------------- result of the last command -----------------------
 * A command refused at acceptance used to leave a line on the serial console
 * and nothing else: Home Assistant showed the switch snapping back without a
 * word. The result of the last command (accepted or refused, and why) is kept
 * here and goes out in the state JSON (cmd_result, cmd_refused, cmd_at); a
 * refusal also leaves a line in the control log, like its neighbours. */
static struct { char text[120]; int64_t t; bool refused; } s_cmd;   /* under s_mux */

static void cmd_note(bool ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void cmd_note(bool ok, const char *fmt, ...)
{
    char t[sizeof(s_cmd.text)];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof(t), fmt, ap);
    va_end(ap);
    mqtt_cmd_json_text(t);
    int64_t now = (int64_t)time(NULL);
    portENTER_CRITICAL(&s_mux);
    memcpy(s_cmd.text, t, sizeof(s_cmd.text));
    s_cmd.t = now;
    s_cmd.refused = !ok;
    portEXIT_CRITICAL(&s_mux);
    if (!ok) {
        ESP_LOGW(TAG, "%s", t);
        ctl_log("MQTT", "%s", t);
    }
    req_raise(MQTT_REQ_STATE);
}

/* A retained command that was ignored. Not a command result -- nobody pressed
 * anything, and the broker replays it at every reconnect: the first one since
 * boot goes into the control log (so the operator learns it sits on the
 * broker), the rest only to the console. */
static bool s_retained_logged;

static void retained_note(const char *topic_key, const char *payload)
{
    ESP_LOGW(TAG, "MQTT %s '%s' is retained -- ignored (clear it on the broker)", topic_key, payload);
    if (s_retained_logged) return;
    s_retained_logged = true;
    ctl_log("MQTT", "Gespeicherter (retained) Befehl %s '%s' ignoriert – am Broker löschen", topic_key, payload);
}

/* One code, one text per cause (F16): deye_ctrl and deye_force share one
 * table (deye_ctrl_refusal_de), so MQTT, web and display say the same. */
static const char *deye_refusal(esp_err_t e)
{
    return deye_ctrl_refusal_de(e);
}

/* HA select labels for the three Deye modes (cmd_t payloads + state value). */
static const char *deye_ha_mode(deye_mode_t m)
{
    switch (m) {
    case DEYE_MODE_FORCE_CHARGE:    return "Laden";
    case DEYE_MODE_FORCE_DISCHARGE: return "Entladen";
    case DEYE_MODE_NORMAL:
    default:                        return "Normal";
    }
}

/* DEYE_MODE_COUNT = not one of ours. Anything else on the command topic used
 * to map to NORMAL and be APPLIED -- a typo in an automation reset the
 * inverter's battery mode. Unknown payloads are rejected instead. */
static deye_mode_t deye_mode_from_ha(const char *s)
{
    if (!strcmp(s, "Laden"))    return DEYE_MODE_FORCE_CHARGE;
    if (!strcmp(s, "Entladen")) return DEYE_MODE_FORCE_DISCHARGE;
    if (!strcmp(s, "Normal"))   return DEYE_MODE_NORMAL;
    return DEYE_MODE_COUNT;
}

/* HA-discovery sensor table (value_json keys match the state JSON below). */
static const struct { const char *key, *name, *unit, *dc; } SENS[] = {
    { "pv_w",     "PV Leistung",   "W", "power"   },
    { "house_w",  "Hausverbrauch", "W", "power"   },
    { "grid_w",   "Netz",          "W", "power"   },
    { "byd_w",    "BYD Leistung",  "W", "power"   },
    { "byd_soc",  "BYD SoC",       "%", "battery" },
    { "deye_w",   "Deye Leistung", "W", "power"   },
    { "deye_soc", "Deye SoC",      "%", "battery" },
};
#define N_SENS (sizeof(SENS) / sizeof(SENS[0]))

/* Energy counters of the Eltako meters, one topic per meter role:
 * <base>/meter/<key> = {"import_kwh":..,"export_kwh":..}. Both counters come
 * from one Modbus read, so they always travel together -- a key missing from
 * a shared JSON would make HA log template errors. The first enabled Eltako
 * device of a role is the one reported. */
static const struct { uint8_t role; const char *key, *imp, *exp; } EN_ROLE[] = {
    { MB_ROLE_GRID,       "grid",     "Netz Bezug",        "Netz Einspeisung"     },
    { MB_ROLE_PRODMETER,  "pv_meter", "PV-Zähler Bezug",   "PV-Zähler Lieferung"  },
    { MB_ROLE_DEYE_METER, "deye_ac",  "Deye-Zähler Bezug", "Deye-Zähler Lieferung" },
};
#define N_EN_ROLE (sizeof(EN_ROLE) / sizeof(EN_ROLE[0]))
/* A reading older than this is not sent again (meter gone quiet). */
#define EN_MAX_AGE_MS (6 * MB_ENERGY_POLL_MS)

/* Fill in what the user left unset. Applied to the RAM copy only -- NVS keeps
 * an empty field as 0/"" ("not configured"), so a device that never chose a
 * value still picks up a changed default later instead of having the UI's
 * literal frozen into its config. */
static void normalize_cfg(mqtt_cfg_t *c)
{
    if (c->port == 0)       c->port = 1883;
    if (c->base[0] == '\0') snprintf(c->base, sizeof(c->base), "deye-display");
}

static void load_cfg(void)
{
    mqtt_cfg_t c;
    memset(&c, 0, sizeof(c));
    if (nvs_store_get_mqtt(&c, sizeof(c)) != ESP_OK) {
        c.retain = 1; c.discovery = 1; c.lastwill = 1;
    }
    normalize_cfg(&c);
    portENTER_CRITICAL(&s_mux);
    s_cfg = c;
    s_loaded = true;
    portEXIT_CRITICAL(&s_mux);
}

static void publish_discovery(void)
{
    if (!s_cfg.discovery || !s_client) return;
    for (unsigned i = 0; i < N_SENS; i++) {
        char topic[120], payload[420];
        snprintf(topic, sizeof(topic),
                 "homeassistant/sensor/%s/%s/config", s_devid, SENS[i].key);
        snprintf(payload, sizeof(payload),
            "{\"name\":\"%s\",\"stat_t\":\"%s\",\"avty_t\":\"%s\","
            "\"val_tpl\":\"{{ value_json.%s }}\",\"unit_of_meas\":\"%s\","
            "\"dev_cla\":\"%s\",\"stat_cla\":\"measurement\",\"uniq_id\":\"%s_%s\","
            "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Deye Display\",\"mdl\":\"ESP32-P4\",\"mf\":\"DIY\"}}",
            SENS[i].name, s_t_state, s_t_avail, SENS[i].key, SENS[i].unit,
            SENS[i].dc, s_devid, SENS[i].key, s_devid);
        esp_mqtt_client_publish(s_client, topic, payload, 0, 1, true);
    }

    /* Control entities: a select for the Deye mode + a number slider for power.
     * Both report their current value from the shared state JSON.
     *
     * When control is switched off they are DELETED, not merely skipped: a
     * discovery config is a retained message, so leaving it in place would keep
     * two controls in Home Assistant that quietly do nothing -- worse than no
     * controls at all. An empty retained payload on the config topic is how HA
     * is told to forget an entity. The sensors above stay either way, so
     * reporting keeps working. */
    {
        /* payload: the "Deye Leistung" entity needs up to 567 bytes with the
         * longest topics the buffers above allow; 560 would cut the JSON short
         * and HA would ignore the entity. */
        char sel_topic[120], num_topic[120], payload[640];
        snprintf(sel_topic, sizeof(sel_topic),
                 "homeassistant/select/%s/deye_mode/config", s_devid);
        snprintf(num_topic, sizeof(num_topic),
                 "homeassistant/number/%s/deye_power/config", s_devid);

        if (s_cfg.deny_ctrl) {
            /* Empty retained payload = "forget this entity". */
            esp_mqtt_client_publish(s_client, sel_topic, "", 0, 1, true);
            esp_mqtt_client_publish(s_client, num_topic, "", 0, 1, true);
            ESP_LOGW(TAG, "MQTT control is off -- the two HA controls were removed");
        } else {
            snprintf(payload, sizeof(payload),
                "{\"name\":\"Deye Modus\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                "\"avty_t\":\"%s\",\"val_tpl\":\"{{ value_json.deye_mode }}\","
                "\"options\":[\"Normal\",\"Laden\",\"Entladen\"],"
                "\"uniq_id\":\"%s_deye_mode\",\"icon\":\"mdi:home-battery\","
                "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Deye Display\",\"mdl\":\"ESP32-P4\",\"mf\":\"DIY\"}}",
                s_t_mode_cmd, s_t_state, s_t_avail, s_devid, s_devid);
            esp_mqtt_client_publish(s_client, sel_topic, payload, 0, 1, true);

            snprintf(payload, sizeof(payload),
                "{\"name\":\"Deye Leistung\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                "\"avty_t\":\"%s\",\"val_tpl\":\"{{ value_json.deye_power }}\","
                "\"min\":1000,\"max\":20000,\"step\":100,\"unit_of_meas\":\"W\","
                "\"mode\":\"slider\",\"uniq_id\":\"%s_deye_power\","
                "\"icon\":\"mdi:battery-charging\","
                "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Deye Display\",\"mdl\":\"ESP32-P4\",\"mf\":\"DIY\"}}",
                s_t_pwr_cmd, s_t_state, s_t_avail, s_devid, s_devid);
            esp_mqtt_client_publish(s_client, num_topic, payload, 0, 1, true);
        }
    }

    /* Result of the last MQTT command (see cmd_note). Diagnostics, offered
     * with or without control: "ignored -- control is off" is a result too. */
    {
        char topic[120], payload[480];
        snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/cmd_result/config", s_devid);
        snprintf(payload, sizeof(payload),
            "{\"name\":\"MQTT letzter Befehl\",\"stat_t\":\"%s\",\"avty_t\":\"%s\","
            "\"val_tpl\":\"{{ value_json.cmd_result }}\",\"ent_cat\":\"diagnostic\","
            "\"uniq_id\":\"%s_cmd_result\",\"icon\":\"mdi:message-alert-outline\","
            "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Deye Display\",\"mdl\":\"ESP32-P4\",\"mf\":\"DIY\"}}",
            s_t_state, s_t_avail, s_devid, s_devid);
        esp_mqtt_client_publish(s_client, topic, payload, 0, 1, true);

        snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/cmd_at/config", s_devid);
        snprintf(payload, sizeof(payload),
            "{\"name\":\"MQTT letzter Befehl um\",\"stat_t\":\"%s\",\"avty_t\":\"%s\","
            "\"val_tpl\":\"{{ value_json.cmd_at }}\",\"dev_cla\":\"timestamp\",\"ent_cat\":\"diagnostic\","
            "\"uniq_id\":\"%s_cmd_at\","
            "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Deye Display\",\"mdl\":\"ESP32-P4\",\"mf\":\"DIY\"}}",
            s_t_state, s_t_avail, s_devid, s_devid);
        esp_mqtt_client_publish(s_client, topic, payload, 0, 1, true);

        snprintf(topic, sizeof(topic), "homeassistant/binary_sensor/%s/cmd_refused/config", s_devid);
        snprintf(payload, sizeof(payload),
            "{\"name\":\"MQTT-Befehl abgelehnt\",\"stat_t\":\"%s\",\"avty_t\":\"%s\","
            "\"val_tpl\":\"{{ value_json.cmd_refused }}\",\"pl_on\":\"1\",\"pl_off\":\"0\","
            "\"dev_cla\":\"problem\",\"ent_cat\":\"diagnostic\",\"uniq_id\":\"%s_cmd_refused\","
            "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Deye Display\",\"mdl\":\"ESP32-P4\",\"mf\":\"DIY\"}}",
            s_t_state, s_t_avail, s_devid, s_devid);
        esp_mqtt_client_publish(s_client, topic, payload, 0, 1, true);
    }

    ESP_LOGI(TAG, "published %u HA-discovery configs%s", (unsigned)N_SENS,
             s_cfg.deny_ctrl ? " (no controls: MQTT control is off)" : " + 2 controls");
}

/* ------------------------- energy manager --------------------------
 * Own state topic (<base>/energy), so the meter state above stays small and
 * keeps its 5-s cadence; the energy state changes per quarter hour at most
 * and goes out every 30 s. The price curve (today + tomorrow) is a separate
 * retained message, published only when new prices arrive, and attached as
 * attributes of the price sensor -- that is what HA chart cards read.
 * Controls (mode, charge power, ...) follow the same deny_ctrl rule as the
 * Deye controls: switched off means deleted from HA, not just ignored. */

static const char *em_mode_name(uint8_t m)
{
    return m == EM_MODE_AUTO ? "Automatik" : (m == EM_MODE_SHADOW ? "Nur planen" : "Aus");
}
static const char *em_act_name(uint8_t a)
{
    return a == EM_ACT_CHARGE ? "Laden" : (a == EM_ACT_HOLD ? "Halten" : "Normal");
}

#define EM_DEV "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Deye Display\",\"mdl\":\"ESP32-P4\",\"mf\":\"DIY\"}"

static void em_disc(const char *comp, const char *key, const char *body)
{
    char topic[128], payload[900];
    snprintf(topic, sizeof(topic), "homeassistant/%s/%s/em_%s/config", comp, s_devid, key);
    if (!body) { esp_mqtt_client_publish(s_client, topic, "", 0, 1, true); return; }
    int n = snprintf(payload, sizeof(payload), "{%s,\"avty_t\":\"%s\",\"uniq_id\":\"%s_em_%s\"," EM_DEV "}",
                     body, s_t_avail, s_devid, key, s_devid);
    if (n >= (int)sizeof(payload)) { ESP_LOGE(TAG, "discovery em_%s too long", key); return; }
    esp_mqtt_client_publish(s_client, topic, payload, 0, 1, true);
}

static void publish_em_discovery(void)
{
    if (!s_cfg.discovery || !s_client) return;
    char b[640];
    struct { const char *key, *name, *unit, *dc, *sc, *icon; } S[] = {
        { "price",      "Strompreis",              "ct/kWh", NULL,        "measurement", "mdi:currency-eur" },
        { "ren",        "Anteil Erneuerbare",      "%",      NULL,        "measurement", "mdi:leaf" },
        { "solar",      "Anteil Sonne",            "%",      NULL,        "measurement", "mdi:white-balance-sunny" },
        { "wind",       "Anteil Wind",             "%",      NULL,        "measurement", "mdi:wind-turbine" },
        { "pv_today",   "PV-Prognose heute",       "kWh",    "energy",    NULL,          "mdi:solar-power" },
        { "pv_tomorrow","PV-Prognose morgen",      "kWh",    "energy",    NULL,          "mdi:solar-power" },
        { "saving",     "Ersparnis laut Plan",     "EUR",    "monetary",  NULL,          "mdi:piggy-bank" },
        { "byd_soc",    "BYD SoC (Fronius)",       "%",      "battery",   "measurement", NULL },
        /* price of the stored energy (bat_cost.h) */
        { "deye_bat_ct",   "Deye Akkustrom Preis",     "ct/kWh", NULL,       "measurement", "mdi:battery-heart-variant" },
        { "deye_bat_grid", "Deye Akkustrom Netzanteil","%",      NULL,       "measurement", "mdi:transmission-tower" },
        { "deye_bat_eur",  "Deye Akkuinhalt Wert",     "EUR",    "monetary", NULL,          "mdi:cash" },
        { "byd_bat_ct",    "BYD Akkustrom Preis",      "ct/kWh", NULL,       "measurement", "mdi:battery-heart-variant" },
        { "byd_bat_grid",  "BYD Akkustrom Netzanteil", "%",      NULL,       "measurement", "mdi:transmission-tower" },
        { "byd_bat_eur",   "BYD Akkuinhalt Wert",      "EUR",    "monetary", NULL,          "mdi:cash" },
        /* what the batteries saved, from the record (em_savings.h) */
        { "saved_today",   "Ersparnis heute",          "EUR",    "monetary", NULL,          "mdi:piggy-bank-outline" },
        { "saved_month",   "Ersparnis Monat",          "EUR",    "monetary", NULL,          "mdi:piggy-bank" },
        /* for automations of flexible loads */
        { "surplus_kw",    "PV-Überschuss Leistung",   "kW",     "power",    "measurement", "mdi:solar-power-variant" },
        { "win_ct",        "Günstigstes Fenster Preis","ct/kWh", NULL,       "measurement", "mdi:cash-clock" },
    };
    for (unsigned i = 0; i < sizeof(S) / sizeof(S[0]); i++) {
        int o = snprintf(b, sizeof(b), "\"name\":\"%s\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.%s }}\","
                         "\"unit_of_meas\":\"%s\"", S[i].name, s_t_em, S[i].key, S[i].unit);
        if (S[i].dc)   o += snprintf(b + o, sizeof(b) - o, ",\"dev_cla\":\"%s\"", S[i].dc);
        if (S[i].sc)   o += snprintf(b + o, sizeof(b) - o, ",\"stat_cla\":\"%s\"", S[i].sc);
        if (S[i].icon) o += snprintf(b + o, sizeof(b) - o, ",\"icon\":\"%s\"", S[i].icon);
        if (!strcmp(S[i].key, "price"))
            snprintf(b + o, sizeof(b) - o, ",\"json_attr_t\":\"%s\"", s_t_em_prices);
        em_disc("sensor", S[i].key, b);
    }
    snprintf(b, sizeof(b), "\"name\":\"Plan jetzt\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.act }}\","
             "\"dev_cla\":\"enum\",\"options\":[\"Normal\",\"Halten\",\"Laden\"],\"icon\":\"mdi:calendar-clock\"", s_t_em);
    em_disc("sensor", "act", b);
    snprintf(b, sizeof(b), "\"name\":\"Plan Begründung\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.why }}\","
             "\"icon\":\"mdi:text\"", s_t_em);
    em_disc("sensor", "why", b);
    snprintf(b, sizeof(b), "\"name\":\"Nächstes Laden ab\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.next_from }}\","
             "\"dev_cla\":\"timestamp\"", s_t_em);
    em_disc("sensor", "next_from", b);
    snprintf(b, sizeof(b), "\"name\":\"Nächstes Laden bis\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.next_to }}\","
             "\"dev_cla\":\"timestamp\"", s_t_em);
    em_disc("sensor", "next_to", b);
    snprintf(b, sizeof(b), "\"name\":\"BYD-Entladung gesperrt\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.byd_blocked }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"icon\":\"mdi:battery-lock\"", s_t_em);
    em_disc("binary_sensor", "byd_blocked", b);
    /* Flexible loads: switch a wallbox, heat pump or dishwasher on these. */
    snprintf(b, sizeof(b), "\"name\":\"Strom günstig jetzt\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.cheap_now }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"icon\":\"mdi:cash-check\"", s_t_em);
    em_disc("binary_sensor", "cheap_now", b);
    snprintf(b, sizeof(b), "\"name\":\"PV-Überschuss\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.surplus }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"icon\":\"mdi:solar-power\"", s_t_em);
    em_disc("binary_sensor", "surplus", b);
    snprintf(b, sizeof(b), "\"name\":\"Günstigstes Fenster ab\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.win_from }}\","
             "\"dev_cla\":\"timestamp\",\"icon\":\"mdi:clock-start\"", s_t_em);
    em_disc("sensor", "win_from", b);
    snprintf(b, sizeof(b), "\"name\":\"Günstigstes Fenster bis\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.win_to }}\","
             "\"dev_cla\":\"timestamp\",\"icon\":\"mdi:clock-end\"", s_t_em);
    em_disc("sensor", "win_to", b);
    snprintf(b, sizeof(b), "\"name\":\"BYD wird aufgespart\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.byd_hold }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"icon\":\"mdi:battery-clock-outline\"", s_t_em);
    em_disc("binary_sensor", "byd_hold", b);
    /* Something is wrong: an automation can push it to the phone. */
    snprintf(b, sizeof(b), "\"name\":\"Energiemanager Problem\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.problem }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"dev_cla\":\"problem\"", s_t_em);
    em_disc("binary_sensor", "problem", b);
    /* Three states worth a message of their own -- on when they begin, off
     * when they end, never per poll cycle. */
    snprintf(b, sizeof(b), "\"name\":\"R\xc3\xbc" "cknahme offen\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.alert_undo }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"dev_cla\":\"problem\"", s_t_em);
    em_disc("binary_sensor", "alert_undo", b);
    snprintf(b, sizeof(b), "\"name\":\"Regelz\xc3\xa4hler veraltet\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.alert_meter }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"dev_cla\":\"problem\"", s_t_em);
    em_disc("binary_sensor", "alert_meter", b);
    snprintf(b, sizeof(b), "\"name\":\"Sperre ohne Wirkung\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.alert_lock }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"dev_cla\":\"problem\"", s_t_em);
    em_disc("binary_sensor", "alert_lock", b);
    snprintf(b, sizeof(b), "\"name\":\"Deye-Akku gegen den Auftrag\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.alert_dir }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"dev_cla\":\"problem\"", s_t_em);
    em_disc("binary_sensor", "alert_dir", b);
    snprintf(b, sizeof(b), "\"name\":\"BYD gegen den Auftrag\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.alert_dir_byd }}\","
             "\"pl_on\":\"1\",\"pl_off\":\"0\",\"dev_cla\":\"problem\"", s_t_em);
    em_disc("binary_sensor", "alert_dir_byd", b);
    snprintf(b, sizeof(b), "\"name\":\"Energiemanager Problembeschreibung\",\"stat_t\":\"%s\","
             "\"val_tpl\":\"{{ value_json.problems }}\",\"icon\":\"mdi:alert-circle-outline\"", s_t_em);
    em_disc("sensor", "problems", b);
    snprintf(b, sizeof(b), "\"name\":\"BYD-Zwangsbetrieb bis\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.byd_force_until }}\","
             "\"dev_cla\":\"timestamp\",\"icon\":\"mdi:timer-sand\"", s_t_em);
    em_disc("sensor", "byd_force_until", b);
    snprintf(b, sizeof(b), "\"name\":\"BYD-Zwangsbetrieb zuletzt beendet\",\"stat_t\":\"%s\","
             "\"val_tpl\":\"{{ value_json.byd_force_end }}\",\"icon\":\"mdi:text\"", s_t_em);
    em_disc("sensor", "byd_force_end", b);
    snprintf(b, sizeof(b), "\"name\":\"Deye-Akku gesperrt bis\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.deye_lock_until }}\","
             "\"dev_cla\":\"timestamp\",\"icon\":\"mdi:battery-clock\"", s_t_em);
    em_disc("sensor", "deye_lock_until", b);
    snprintf(b, sizeof(b), "\"name\":\"BYD-Akku gesperrt bis\",\"stat_t\":\"%s\",\"val_tpl\":\"{{ value_json.byd_lock_until }}\","
             "\"dev_cla\":\"timestamp\",\"icon\":\"mdi:battery-clock\"", s_t_em);
    em_disc("sensor", "byd_lock_until", b);

    /* Controls. */
    bool ctl = !s_cfg.deny_ctrl;
    char cmd[120];
#define CMD(k) (snprintf(cmd, sizeof(cmd), "%s/%s/set", s_t_em_cmd, k), cmd)
    if (ctl) {
        snprintf(b, sizeof(b), "\"name\":\"Energiemanager\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.mode }}\",\"options\":[\"Aus\",\"Nur planen\",\"Automatik\"],"
                 "\"icon\":\"mdi:home-lightning-bolt\"", CMD("mode"), s_t_em);
        em_disc("select", "mode", b);
        snprintf(b, sizeof(b), "\"name\":\"Netzladen Leistung\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.charge_kw }}\",\"min\":0.25,\"max\":20,\"step\":0.25,"
                 "\"unit_of_meas\":\"kW\",\"mode\":\"box\",\"icon\":\"mdi:battery-charging\"", CMD("charge_kw"), s_t_em);
        em_disc("number", "charge_kw", b);
        snprintf(b, sizeof(b), "\"name\":\"Netzladen bis SoC\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.soc_max }}\",\"min\":20,\"max\":100,\"step\":1,"
                 "\"unit_of_meas\":\"%%\",\"mode\":\"slider\",\"icon\":\"mdi:battery-arrow-up\"", CMD("soc_max"), s_t_em);
        em_disc("number", "soc_max", b);
        snprintf(b, sizeof(b), "\"name\":\"Mindestvorteil\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.spread }}\",\"min\":0,\"max\":50,\"step\":0.5,"
                 "\"unit_of_meas\":\"ct/kWh\",\"mode\":\"box\",\"icon\":\"mdi:scale-balance\"", CMD("spread"), s_t_em);
        em_disc("number", "spread", b);
        snprintf(b, sizeof(b), "\"name\":\"BYD-Steuerung erlaubt\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.byd_ctrl }}\",\"pl_on\":\"1\",\"pl_off\":\"0\","
                 "\"icon\":\"mdi:battery-lock-open\"", CMD("byd_ctrl"), s_t_em);
        em_disc("switch", "byd_ctrl", b);
        /* BYD forced operation: the numbers are the parameters, the select
         * starts/stops with them (needs byd_ctrl, like on the web page). */
        snprintf(b, sizeof(b), "\"name\":\"BYD-Zwangsbetrieb\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.byd_force }}\",\"options\":[\"Aus\",\"Laden\",\"Entladen\"],"
                 "\"icon\":\"mdi:battery-sync\"", CMD("byd_force"), s_t_em);
        em_disc("select", "byd_force", b);
        /* The battery locks, e.g. switched by an automation while the car
         * charges. Until lifted; a timed lock comes from the web page. */
        snprintf(b, sizeof(b), "\"name\":\"Deye-Akku sperren\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.deye_lock }}\",\"pl_on\":\"1\",\"pl_off\":\"0\","
                 "\"icon\":\"mdi:battery-lock\"", CMD("deye_lock"), s_t_em);
        em_disc("switch", "deye_lock", b);
        snprintf(b, sizeof(b), "\"name\":\"BYD-Akku sperren\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.byd_lock }}\",\"pl_on\":\"1\",\"pl_off\":\"0\","
                 "\"icon\":\"mdi:battery-lock\"", CMD("byd_lock"), s_t_em);
        em_disc("switch", "byd_lock", b);
        snprintf(b, sizeof(b), "\"name\":\"BYD-Zwangsbetrieb Leistung\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.byd_force_w }}\",\"min\":%d,\"max\":%d,\"step\":100,"
                 "\"unit_of_meas\":\"W\",\"mode\":\"box\",\"icon\":\"mdi:flash\"",
                 CMD("byd_force_w"), s_t_em, FRONIUS_FORCE_MIN_W, FRONIUS_FORCE_MAX_W);
        em_disc("number", "byd_force_w", b);
        snprintf(b, sizeof(b), "\"name\":\"BYD-Zwangsbetrieb Dauer\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.byd_force_min }}\",\"min\":1,\"max\":%d,\"step\":1,"
                 "\"unit_of_meas\":\"min\",\"mode\":\"box\",\"icon\":\"mdi:timer\"",
                 CMD("byd_force_min"), s_t_em, FRONIUS_FORCE_MAX_MIN);
        em_disc("number", "byd_force_min", b);
        snprintf(b, sizeof(b), "\"name\":\"BYD-Zwangsbetrieb bis SoC\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.byd_force_soc }}\",\"min\":0,\"max\":100,\"step\":1,"
                 "\"unit_of_meas\":\"%%\",\"mode\":\"slider\",\"icon\":\"mdi:battery-arrow-up-outline\"",
                 CMD("byd_force_soc"), s_t_em);
        em_disc("number", "byd_force_soc", b);
        /* The Deye's forced mode with time and SoC target, like the BYD's. */
        snprintf(b, sizeof(b), "\"name\":\"Deye-Zwangsbetrieb\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.deye_force }}\",\"options\":[\"Aus\",\"Laden\",\"Entladen\"],"
                 "\"icon\":\"mdi:battery-sync\"", CMD("deye_force"), s_t_em);
        em_disc("select", "deye_force", b);
        snprintf(b, sizeof(b), "\"name\":\"Deye-Zwangsbetrieb Leistung\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.deye_force_w }}\",\"min\":%d,\"max\":%d,\"step\":250,"
                 "\"unit_of_meas\":\"W\",\"mode\":\"box\",\"icon\":\"mdi:flash\"",
                 CMD("deye_force_w"), s_t_em, DEYE_FORCE_MIN_W, DEYE_POWER_MAX);
        em_disc("number", "deye_force_w", b);
        snprintf(b, sizeof(b), "\"name\":\"Deye-Zwangsbetrieb Dauer\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.deye_force_min }}\",\"min\":1,\"max\":%d,\"step\":1,"
                 "\"unit_of_meas\":\"min\",\"mode\":\"box\",\"icon\":\"mdi:timer\"",
                 CMD("deye_force_min"), s_t_em, DEYE_FORCE_MAX_MIN);
        em_disc("number", "deye_force_min", b);
        snprintf(b, sizeof(b), "\"name\":\"Deye-Zwangsbetrieb bis SoC\",\"cmd_t\":\"%s\",\"stat_t\":\"%s\","
                 "\"val_tpl\":\"{{ value_json.deye_force_soc }}\",\"min\":10,\"max\":100,\"step\":1,"
                 "\"unit_of_meas\":\"%%\",\"mode\":\"slider\",\"icon\":\"mdi:battery-arrow-up-outline\"",
                 CMD("deye_force_soc"), s_t_em);
        em_disc("number", "deye_force_soc", b);
        snprintf(b, sizeof(b), "\"name\":\"Preise neu holen\",\"cmd_t\":\"%s\",\"pl_prs\":\"prices\","
                 "\"icon\":\"mdi:refresh\"", CMD("refresh"));
        em_disc("button", "refresh_prices", b);
        snprintf(b, sizeof(b), "\"name\":\"Neu planen\",\"cmd_t\":\"%s\",\"pl_prs\":\"plan\","
                 "\"icon\":\"mdi:calendar-refresh\"", CMD("refresh"));
        em_disc("button", "replan", b);
    } else {
        em_disc("select", "mode", NULL);
        em_disc("number", "charge_kw", NULL);
        em_disc("number", "soc_max", NULL);
        em_disc("number", "spread", NULL);
        em_disc("switch", "byd_ctrl", NULL);
        em_disc("select", "byd_force", NULL);
        em_disc("switch", "deye_lock", NULL);
        em_disc("switch", "byd_lock", NULL);
        em_disc("number", "byd_force_w", NULL);
        em_disc("number", "byd_force_min", NULL);
        em_disc("number", "byd_force_soc", NULL);
        em_disc("select", "deye_force", NULL);
        em_disc("number", "deye_force_w", NULL);
        em_disc("number", "deye_force_min", NULL);
        em_disc("number", "deye_force_soc", NULL);
        em_disc("button", "refresh_prices", NULL);
        em_disc("button", "replan", NULL);
    }
#undef CMD
}

/* NAN -> JSON null; HA shows "unknown" instead of a made-up 0. */
static int jf(char *b, size_t cap, int o, const char *key, float v, int dec)
{
    if (o < 0 || (size_t)o >= cap) return o;
    int n = isnan(v) ? snprintf(b + o, cap - o, ",\"%s\":null", key)
                     : snprintf(b + o, cap - o, ",\"%s\":%.*f", key, dec, v);
    return n < 0 ? o : o + n;
}

static void iso(char *b, size_t n, int64_t t)
{
    if (!t) { snprintf(b, n, "null"); return; }
    time_t tt = (time_t)t;
    struct tm tm;
    localtime_r(&tt, &tm);
    strftime(b, n, "\"%Y-%m-%dT%H:%M:%S%z\"", &tm);
}

/* Parameters for the BYD's forced operation from Home Assistant. RAM only:
 * a forced mode is never resumed after a restart either. */
typedef struct { uint16_t w, min; uint8_t soc; } force_par_t;
static force_par_t s_ff = { 2000, 60, 80 };
static force_par_t s_df = { 3000, 60, 80 };   /* the Deye's */

/* Send mark of the price curve (mqtt_cmd.h). File scope, so a new connection
 * or base topic can reset it -- as a function-local static it survived both
 * and the curve never reached the new topic. Touched by the mqtt task only. */
static mqtt_curve_mark_t s_curve;

static void publish_em_state(void)
{
    if (!s_client || !s_st.connected) return;
    static EXT_RAM_BSS_ATTR em_status_t st;
    static EXT_RAM_BSS_ATTR em_cfg_t c;
    static EXT_RAM_BSS_ATTR fronius_storage_status_t fs;
    em_mgr_get_status(&st);
    em_cfg_get(&c);
    fronius_storage_get(&fs);
    /* The parameters are written by the command handler on the client's task:
     * take all of one set at once. */
    portENTER_CRITICAL(&s_mux);
    force_par_t ff = s_ff, df = s_df;
    portEXIT_CRITICAL(&s_mux);
    static EXT_RAM_BSS_ATTR char j[3072];
    char nf[40], nt[40], why[160];
    iso(nf, sizeof(nf), st.next_charge_from);
    iso(nt, sizeof(nt), st.next_charge_to);
    /* the reason may hold quotes from a feed error */
    size_t k = 0;
    for (const char *s = st.why; *s && k + 2 < sizeof(why); s++) {
        if (*s == '"' || *s == '\\') why[k++] = '\\';
        why[k++] = *s;
    }
    why[k] = '\0';
    int o = snprintf(j, sizeof(j), "{\"mode\":\"%s\",\"act\":\"%s\",\"why\":\"%s\"",
                     em_mode_name(st.mode), em_act_name(st.act_now), why);
    o = jf(j, sizeof(j), o, "price", st.price_now_ct, 2);
    o = jf(j, sizeof(j), o, "ren", st.ren_now_pct, 1);
    o = jf(j, sizeof(j), o, "solar", st.solar_now_pct, 1);
    o = jf(j, sizeof(j), o, "wind", st.wind_now_pct, 1);
    o = jf(j, sizeof(j), o, "pv_today", st.pv_today_kwh, 2);
    o = jf(j, sizeof(j), o, "pv_tomorrow", st.pv_tomorrow_kwh, 2);
    o = jf(j, sizeof(j), o, "saving", st.saving_ct / 100.0f, 2);
    o = jf(j, sizeof(j), o, "byd_soc", em_byd_soc_now(), 1);
    bat_cost_status_t bs;
    bat_cost_get(&bs);
    o = jf(j, sizeof(j), o, "deye_bat_ct",   bs.deye.valid ? bs.deye.out_ct : NAN, 2);
    o = jf(j, sizeof(j), o, "deye_bat_grid", bs.deye.valid ? bs.deye.grid_pct : NAN, 1);
    o = jf(j, sizeof(j), o, "deye_bat_eur",  bs.deye.valid ? bs.deye.value_eur : NAN, 2);
    o = jf(j, sizeof(j), o, "byd_bat_ct",    bs.byd.valid ? bs.byd.out_ct : NAN, 2);
    o = jf(j, sizeof(j), o, "byd_bat_grid",  bs.byd.valid ? bs.byd.grid_pct : NAN, 1);
    o = jf(j, sizeof(j), o, "byd_bat_eur",   bs.byd.valid ? bs.byd.value_eur : NAN, 2);
    {   /* savings: today and this month, EUR */
        static EXT_RAM_BSS_ATTR em_sav_day_t sd[EM_SAV_DAYS];
        int nd = em_savings_get(sd, EM_SAV_DAYS);
        float today = NAN, month = NAN;
        if (nd) {
            const em_sav_day_t *t = &sd[nd - 1];
            today = (t->base_ct - (t->cost_ct - t->stored_ct)) / 100.0f;
            time_t tt = (time_t)t->t0;
            struct tm tm0; localtime_r(&tt, &tm0);
            month = 0;
            for (int i = 0; i < nd; i++) {
                time_t ti = (time_t)sd[i].t0;
                struct tm tmi; localtime_r(&ti, &tmi);
                if (tmi.tm_mon == tm0.tm_mon && tmi.tm_year == tm0.tm_year)
                    month += (sd[i].base_ct - (sd[i].cost_ct - sd[i].stored_ct)) / 100.0f;
            }
        }
        o = jf(j, sizeof(j), o, "saved_today", today, 2);
        o = jf(j, sizeof(j), o, "saved_month", month, 2);
    }
    o = jf(j, sizeof(j), o, "surplus_kw", st.surplus_kw, 2);
    o = jf(j, sizeof(j), o, "win_ct", st.win_ct, 2);
    {
        char wf[40], wt[40];
        iso(wf, sizeof(wf), st.win_from);
        iso(wt, sizeof(wt), st.win_to);
        char pr[200];
        size_t q = 0;
        for (const char *p = st.problems; *p && q + 2 < sizeof(pr); p++) {
            if (*p == '"' || *p == '\\') pr[q++] = '\\';
            pr[q++] = *p;
        }
        pr[q] = '\0';
        if (o > 0 && (size_t)o < sizeof(j))
            o += snprintf(j + o, sizeof(j) - o, ",\"cheap_now\":%d,\"surplus\":%d,\"win_from\":%s,\"win_to\":%s,"
                          "\"byd_hold\":%d,\"problem\":%d,\"problems\":\"%s\","
                          "\"alert_undo\":%d,\"alert_meter\":%d,\"alert_lock\":%d,\"alert_dir\":%d,"
                          "\"alert_dir_byd\":%d,\"feeds_off\":%d",
                          st.cheap_now ? 1 : 0, st.surplus_on ? 1 : 0, wf, wt,
                          st.byd_hold_now ? 1 : 0, st.problem ? 1 : 0, pr[0] ? pr : "OK",
                          st.alert_undo ? 1 : 0, st.alert_meter ? 1 : 0, st.alert_lock ? 1 : 0, st.alert_dir ? 1 : 0,
                          st.alert_dir_byd ? 1 : 0, st.feeds_off ? 1 : 0);
    }
    o = jf(j, sizeof(j), o, "charge_kw", c.charge_kw, 2);
    o = jf(j, sizeof(j), o, "spread", c.min_spread_ct, 1);
    char fu[40], lu[40], bu[40];
    iso(fu, sizeof(fu), fs.force ? fs.force_until : 0);
    deye_force_t dfs;
    deye_force_get(&dfs);
    bat_lock_t dl, bl;
    bat_lock_get(BAT_DEYE, &dl);
    bat_lock_get(BAT_BYD, &bl);
    iso(lu, sizeof(lu), dl.on ? dl.until : 0);
    iso(bu, sizeof(bu), bl.on ? bl.until : 0);
    if (o > 0 && (size_t)o < sizeof(j))
        o += snprintf(j + o, sizeof(j) - o, ",\"soc_max\":%u,\"byd_ctrl\":%u,\"byd_blocked\":%d,"
                      "\"next_from\":%s,\"next_to\":%s,\"byd_force\":\"%s\",\"byd_force_until\":%s,"
                      "\"byd_force_w\":%u,\"byd_force_min\":%u,\"byd_force_soc\":%u,\"byd_force_end\":\"%.47s\","
                      "\"deye_lock\":%d,\"deye_lock_until\":%s,\"byd_lock\":%d,\"byd_lock_until\":%s,"
                      "\"deye_force\":\"%s\",\"deye_force_w\":%u,\"deye_force_min\":%u,\"deye_force_soc\":%u}",
                      c.soc_max_pct, c.byd_ctrl, fs.blocked ? 1 : 0, nf, nt,
                      fs.force == FRONIUS_FORCE_CHARGE ? "Laden" : fs.force == FRONIUS_FORCE_DISCHARGE ? "Entladen" : "Aus",
                      fu, ff.w, ff.min, ff.soc, fs.force_end, dl.on ? 1 : 0, lu, bl.on ? 1 : 0, bu,
                      dfs.mode == DEYE_FORCE_CHARGE ? "Laden" : dfs.mode == DEYE_FORCE_DISCHARGE ? "Entladen" : "Aus",
                      df.w, df.min, df.soc);
    esp_mqtt_client_publish(s_client, s_t_em, j, 0, 0, s_cfg.retain);

    /* The price curve, only when its content changed or it has not reached
     * this connection yet (mqtt_cmd.h). The revision is read BEFORE the
     * series: a change in between is then booked under the older number and
     * simply sent once more. */
    static EXT_RAM_BSS_ATTR price_set_t ps;
    uint32_t rev = price_feed_rev();
    price_feed_get(&ps);
    if (mqtt_curve_due(&s_curve, rev, ps.fetched, ps.fc_fetched, ps.total.n)) {
        static EXT_RAM_BSS_ATTR char pj[8192];      /* six days: 576 x "45.36," */
        int p = snprintf(pj, sizeof(pj), "{\"src\":\"%s\",\"t0\":%lld,\"step\":%d,\"known\":%u,\"total\":[",
                         ps.src, (long long)ps.total.t0, EM_SLOT_S, ps.known);
        for (int i = 0; i < ps.total.n && p < (int)sizeof(pj) - 16; i++)
            p += isnan(ps.total.v[i]) ? snprintf(pj + p, sizeof(pj) - p, "%snull", i ? "," : "")
                                      : snprintf(pj + p, sizeof(pj) - p, "%s%.2f", i ? "," : "", ps.total.v[i]);
        snprintf(pj + p, sizeof(pj) - p, "]}");
        int id = esp_mqtt_client_publish(s_client, s_t_em_prices, pj, 0, 1, true);
        /* Booked only when the client took it; refused, it stays due. */
        mqtt_curve_book(&s_curve, id, rev, ps.fetched, ps.fc_fetched);
        if (id < 0) ESP_LOGW(TAG, "price curve not accepted by the client -- sent again later");
    }
}

/* <base>/em/byd_force[_w|_min|_soc]/set. Never called for a retained message
 * (handle_em_cmd): neither a replayed start nor a replayed "Aus" may act --
 * the stop used to run BEFORE the retain check and ended whatever the web
 * page or the plan had started since. Every refusal is reported (cmd_note). */
static void handle_byd_force(const char *sub, const char *d)
{
    if (!*sub) {
        fronius_force_t m = !strcmp(d, "Laden") ? FRONIUS_FORCE_CHARGE
                          : !strcmp(d, "Entladen") ? FRONIUS_FORCE_DISCHARGE
                          : !strcmp(d, "Aus") ? FRONIUS_FORCE_OFF : (fronius_force_t)255;
        if ((int)m == 255) { cmd_note(false, "BYD-Zwangsbetrieb '%s' unbekannt", d); return; }
        if (m == FRONIUS_FORCE_OFF) {
            fronius_storage_force_stop("über MQTT beendet");
            cmd_note(true, "BYD-Zwangsbetrieb Aus angenommen");
            return;
        }
        em_cfg_t c;
        em_cfg_get(&c);
        int64_t now = (int64_t)time(NULL);
        force_par_t ff = s_ff;                 /* written on this task only */
        if (!c.byd_ctrl)        { cmd_note(false, "BYD %s abgelehnt – BYD-Steuerung nicht erlaubt", d); return; }
        if (now < 1700000000LL) { cmd_note(false, "BYD %s abgelehnt – Uhr nicht gestellt", d); return; }
        esp_err_t e = fronius_storage_force_start(m, ff.w, ff.min, ff.soc, now, FRONIUS_SRC_MQTT, NULL);
        if (e == ESP_OK) {
            em_mgr_want_fronius();
            cmd_note(true, "BYD %s %u W, %u min, bis %u %% angenommen", d, ff.w, ff.min, ff.soc);
        } else if (e == ESP_ERR_INVALID_STATE) {
            cmd_note(false, "BYD %s abgelehnt – Fronius ersetzt, erst Rücknahme am alten Gerät", d);
        } else {
            cmd_note(false, "BYD %s abgelehnt (%u W, %u min, %u %%, Fehler 0x%x)", d, ff.w, ff.min, ff.soc,
                     (unsigned)e);
        }
        return;
    }
    char *end = NULL;
    float v = strtof(d, &end);
    if (end == d || !isfinite(v)) { cmd_note(false, "byd_force%s '%s' ist keine Zahl", sub, d); return; }
    force_par_t ff = s_ff;
    if (!strcmp(sub, "_w") && v >= FRONIUS_FORCE_MIN_W && v <= FRONIUS_FORCE_MAX_W) ff.w = (uint16_t)(v + 0.5f);
    else if (!strcmp(sub, "_min") && v >= 1 && v <= FRONIUS_FORCE_MAX_MIN)      ff.min = (uint16_t)(v + 0.5f);
    else if (!strcmp(sub, "_soc") && v >= 0 && v <= 100)                         ff.soc = (uint8_t)(v + 0.5f);
    else { cmd_note(false, "byd_force%s '%s' außerhalb des Bereichs", sub, d); return; }
    portENTER_CRITICAL(&s_mux); s_ff = ff; portEXIT_CRITICAL(&s_mux);
}

/* <base>/em/deye_force[_w|_min|_soc]/set -- as the BYD's above. "Aus" used to
 * be exempt from the retain check here; it no longer gets this far. */
static void handle_deye_force(const char *sub, const char *d)
{
    if (!*sub) {
        deye_force_mode_t m = !strcmp(d, "Laden") ? DEYE_FORCE_CHARGE
                            : !strcmp(d, "Entladen") ? DEYE_FORCE_DISCHARGE
                            : !strcmp(d, "Aus") ? DEYE_FORCE_OFF : (deye_force_mode_t)255;
        if ((int)m == 255) { cmd_note(false, "Deye-Zwangsbetrieb '%s' unbekannt", d); return; }
        force_par_t df = s_df;                 /* written on this task only */
        esp_err_t e = deye_force_set_from(DEYE_SRC_MQTT, m, df.w, df.min, df.soc, (int64_t)time(NULL));
        if (m == DEYE_FORCE_OFF) {
            if (e == ESP_OK) cmd_note(true, "Deye-Zwangsbetrieb Aus angenommen");
            else cmd_note(false, "Deye-Zwangsbetrieb Aus abgelehnt – %s (0x%x)", deye_refusal(e), (unsigned)e);
        } else if (e == ESP_OK) {
            cmd_note(true, "Deye %s %u W, %u min, bis %u %% angenommen", d, df.w, df.min, df.soc);
        } else {
            cmd_note(false, "Deye %s %u W abgelehnt – %s (0x%x)", d, df.w, deye_refusal(e), (unsigned)e);
        }
        return;
    }
    char *end = NULL;
    float v = strtof(d, &end);
    if (end == d || !isfinite(v)) { cmd_note(false, "deye_force%s '%s' ist keine Zahl", sub, d); return; }
    force_par_t df = s_df;
    if (!strcmp(sub, "_w") && v >= DEYE_FORCE_MIN_W && v <= DEYE_POWER_MAX)   df.w = (uint16_t)(v + 0.5f);
    else if (!strcmp(sub, "_min") && v >= 1 && v <= DEYE_FORCE_MAX_MIN)      df.min = (uint16_t)(v + 0.5f);
    else if (!strcmp(sub, "_soc") && v >= 10 && v <= 100)                    df.soc = (uint8_t)(v + 0.5f);
    else { cmd_note(false, "deye_force%s '%s' außerhalb des Bereichs", sub, d); return; }
    portENTER_CRITICAL(&s_mux); s_df = df; portEXIT_CRITICAL(&s_mux);
}

/* <base>/em/<key>/set -> timed orders, locks, mode, settings. Same strictness
 * as the Deye commands: anything unparsable is refused and the real state
 * re-published (by the caller's request to the mqtt task).
 *
 * Retained is ignored for ALL of them (mqtt_cmd.h): the broker replays a
 * retained message at every (re)subscribe, and by then the web page, the
 * display or the plan may have decided otherwise. That covers the timed
 * orders including their "Aus", the locks, the "refresh" buttons -- and mode
 * and settings: a local change is the newer one, the broker's old value must
 * not come back over it after a reconnect. The settings live in NVS; nothing
 * needs the broker to remember them. */
static void handle_em_cmd(const char *key, const char *d, bool retained)
{
    if (!mqtt_cmd_may_act(MQTT_CMD_EM, retained, false)) { retained_note(key, d); return; }
    if (s_cfg.deny_ctrl) {
        cmd_note(false, "Befehl %s '%s' abgelehnt – MQTT-Steuerung ist ausgeschaltet", key, d);
        return;
    }
    char err[100] = "";
    if (!strcmp(key, "refresh")) { em_mgr_request(d); return; }
    if (!strncmp(key, "byd_force", 9)) { handle_byd_force(key + 9, d); return; }
    if (!strncmp(key, "deye_force", 10)) { handle_deye_force(key + 10, d); return; }
    if (!strcmp(key, "deye_lock") || !strcmp(key, "byd_lock")) {
        bool on = !strcmp(d, "1") || !strcasecmp(d, "ON");
        bool off = !strcmp(d, "0") || !strcasecmp(d, "OFF");
        if (!on && !off) { cmd_note(false, "%s '%s' unbekannt", key, d); return; }
        bool byd = key[0] == 'b';
        if (byd && on) {
            em_cfg_t c;
            em_cfg_get(&c);
            if (!c.byd_ctrl) { cmd_note(false, "BYD-Sperre abgelehnt – BYD-Steuerung nicht erlaubt"); return; }
        }
        bat_lock_set(byd ? BAT_BYD : BAT_DEYE, on, 0, (int64_t)time(NULL));
        if (byd) em_mgr_want_fronius();
        cmd_note(true, "%s-Sperre %s angenommen", byd ? "BYD" : "Deye", on ? "ein" : "aus");
        return;
    }
    if (!strcmp(key, "mode")) {
        uint8_t m = !strcmp(d, "Automatik") ? EM_MODE_AUTO : !strcmp(d, "Nur planen") ? EM_MODE_SHADOW
                  : !strcmp(d, "Aus") ? EM_MODE_OFF : 255;
        if (m == 255) { cmd_note(false, "Energiemanager-Betriebsart '%s' unbekannt", d); return; }
        esp_err_t e = em_mgr_set_mode(m, err, sizeof(err));
        if (e != ESP_OK && !err[0]) snprintf(err, sizeof(err), "Fehler 0x%x", (unsigned)e);
    } else {
        em_cfg_t c;
        em_cfg_get(&c);
        char *end = NULL;
        float v = strtof(d, &end);
        if (end == d || !isfinite(v)) { cmd_note(false, "%s '%s' ist keine Zahl", key, d); return; }
        if      (!strcmp(key, "charge_kw")) c.charge_kw = v;
        else if (!strcmp(key, "soc_max"))   c.soc_max_pct = (v >= 0 && v <= 100) ? (uint8_t)(v + 0.5f) : 255;
        else if (!strcmp(key, "spread"))    c.min_spread_ct = v;
        else if (!strcmp(key, "byd_ctrl"))  c.byd_ctrl = v != 0.0f;
        else { cmd_note(false, "Einstellung '%s' unbekannt", key); return; }
        esp_err_t e = em_cfg_set(&c, err, sizeof(err));
        if (e == ESP_OK) em_mgr_request("plan");
        else if (!err[0]) snprintf(err, sizeof(err), "Fehler 0x%x", (unsigned)e);
    }
    if (err[0]) cmd_note(false, "%s '%s' abgelehnt – %s", key, d, err);
    else        cmd_note(true, "%s '%s' angenommen", key, d);
}

static void publish_state(void)
{
    if (!s_client || !s_st.connected) return;
    modbus_tcp_status_t st;
    modbus_tcp_get_status(&st);
    /* Room for the result text of the last command (120 bytes) on top of the
     * measurements. On the mqtt task's stack -- nobody else builds this. */
    char j[576];
    int o = snprintf(j, sizeof(j), "{\"deye_mode\":\"%s\",\"deye_power\":%d",
        /* The HA number entity is the USER setpoint. Reporting the throttled
         * value made the slider jump every time the SLS guard stepped in. */
        deye_ha_mode(deye_ctrl_get_mode()), deye_ctrl_get_user_power());
    /* A quantity whose source is not answering is NAN in the status and goes
     * out as null ("unknown" in HA) -- not as the last number it had. */
    o = jf(j, sizeof(j), o, "pv_w",     st.pv_w,     0);
    o = jf(j, sizeof(j), o, "house_w",  st.house_w,  0);
    o = jf(j, sizeof(j), o, "grid_w",   st.grid_w,   0);
    o = jf(j, sizeof(j), o, "byd_w",    st.byd_w,    0);
    o = jf(j, sizeof(j), o, "byd_soc",  st.byd_soc,  0);
    o = jf(j, sizeof(j), o, "deye_w",   st.deye_w,   0);
    o = jf(j, sizeof(j), o, "deye_soc", st.deye_soc, 0);
    {   /* Result of the last MQTT command: text, refused yes/no, when. */
        char txt[sizeof(s_cmd.text)], at[40];
        int64_t t; bool refused;
        portENTER_CRITICAL(&s_mux);
        memcpy(txt, s_cmd.text, sizeof(txt));
        t = s_cmd.t; refused = s_cmd.refused;
        portEXIT_CRITICAL(&s_mux);
        txt[sizeof(txt) - 1] = '\0';
        iso(at, sizeof(at), t >= 1700000000LL ? t : 0);     /* null without a clock */
        if (o > 0 && (size_t)o < sizeof(j))
            o += snprintf(j + o, sizeof(j) - o, ",\"cmd_result\":\"%s\",\"cmd_refused\":%d,\"cmd_at\":%s",
                          txt[0] ? txt : "noch kein Befehl", refused ? 1 : 0, at);
    }
    if (o < 0 || (size_t)o + 2 > sizeof(j)) return;
    j[o++] = '}'; j[o] = '\0';
    esp_mqtt_client_publish(s_client, s_t_state, j, 0, 0, s_cfg.retain);
    portENTER_CRITICAL(&s_mux); s_st.published++; portEXIT_CRITICAL(&s_mux);
}

/* Slot of the first enabled Eltako device per EN_ROLE entry, -1 = none. From
 * the live list (RAM), not modbus_tcp_get_devices(), which reads NVS. */
static void en_slots(int slot[N_EN_ROLE])
{
    mb_dev_live_t dl[MB_MAX_DEVICES];
    int n = modbus_tcp_get_device_live(dl, MB_MAX_DEVICES);
    for (unsigned r = 0; r < N_EN_ROLE; r++) {
        slot[r] = -1;
        for (int i = 0; i < n && slot[r] < 0; i++)
            if (dl[i].enabled && dl[i].mfr == MB_MFR_ELTAKO && dl[i].role == EN_ROLE[r].role)
                slot[r] = i;
    }
}

/* Roles whose energy sensors HA currently knows about, bit r = EN_ROLE[r];
 * -1 = not announced since this connection. */
static int s_en_disc = -1;

/* Announce the counter sensors of every role that has an Eltako meter, and
 * delete those of roles that have none (retained config, see the controls in
 * publish_discovery). Re-run whenever that set changes. */
static void publish_meter_discovery(int mask)
{
    if (!s_cfg.discovery || !s_client) return;
    for (unsigned r = 0; r < N_EN_ROLE; r++) {
        for (int k = 0; k < 2; k++) {
            const char *dir = k ? "export" : "import";
            char topic[128], payload[560];
            snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/%s_%s_kwh/config",
                     s_devid, EN_ROLE[r].key, dir);
            if (!(mask & (1 << r))) {
                esp_mqtt_client_publish(s_client, topic, "", 0, 1, true);
                continue;
            }
            snprintf(payload, sizeof(payload),
                "{\"name\":\"%s\",\"stat_t\":\"%s/meter/%s\",\"avty_t\":\"%s\","
                "\"val_tpl\":\"{{ value_json.%s_kwh }}\",\"unit_of_meas\":\"kWh\","
                "\"dev_cla\":\"energy\",\"stat_cla\":\"total_increasing\","
                "\"sug_dsp_prc\":2,\"uniq_id\":\"%s_%s_%s_kwh\","
                "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Deye Display\",\"mdl\":\"ESP32-P4\",\"mf\":\"DIY\"}}",
                k ? EN_ROLE[r].exp : EN_ROLE[r].imp, s_cfg.base, EN_ROLE[r].key, s_t_avail,
                dir, s_devid, EN_ROLE[r].key, dir, s_devid);
            esp_mqtt_client_publish(s_client, topic, payload, 0, 1, true);
        }
    }
    s_en_disc = mask;
}

static void publish_meter_energy(void)
{
    if (!s_client || !s_st.connected) return;
    int slot[N_EN_ROLE], mask = 0;
    en_slots(slot);
    for (unsigned r = 0; r < N_EN_ROLE; r++) if (slot[r] >= 0) mask |= 1 << r;
    if (mask != s_en_disc) publish_meter_discovery(mask);

    for (unsigned r = 0; r < N_EN_ROLE; r++) {
        mb_energy_t e;
        if (slot[r] < 0 || !modbus_tcp_get_energy(slot[r], &e) || e.age_ms > EN_MAX_AGE_MS)
            continue;
        char topic[96], j[80];
        snprintf(topic, sizeof(topic), "%s/meter/%s", s_cfg.base, EN_ROLE[r].key);
        snprintf(j, sizeof(j), "{\"import_kwh\":%.2f,\"export_kwh\":%.2f}",
                 e.import_kwh, e.export_kwh);
        esp_mqtt_client_publish(s_client, topic, j, 0, 0, s_cfg.retain);
    }
}

/* Battery energy for HA's energy dashboard, one topic per battery:
 * <base>/battery/<key> = {"charge_kwh":..,"discharge_kwh":..}. The Deye's come
 * from its own counters (modbus_rtu.h), the BYD's are integrated on the
 * display (byd_energy.h). The SoC sensors already exist (deye_soc, byd_soc
 * in the state JSON). A battery's sensors are announced once it has
 * delivered values and are never deleted automatically: a Deye that misses a
 * poll round at boot must not make HA drop and re-create its entities. */
static const struct { const char *key, *chg, *dis; } BAT[] = {
    { "deye", "Deye Akku geladen", "Deye Akku entladen" },
    { "byd",  "BYD Akku geladen",  "BYD Akku entladen"  },
};
#define N_BAT (sizeof(BAT) / sizeof(BAT[0]))
/* The Deye counters stop being sent when older than this (bus outage). */
#define BAT_DEYE_MAX_AGE_MS (4 * MB_DEYE_ECTR_POLL_MS)

static int s_bat_disc;          /* bit b = BAT[b] announced on this connection */

static void publish_battery_discovery(unsigned b)
{
    for (int k = 0; k < 2; k++) {
        const char *dir = k ? "discharge" : "charge";
        char topic[128], payload[560];
        snprintf(topic, sizeof(topic), "homeassistant/sensor/%s/%s_bat_%s_kwh/config",
                 s_devid, BAT[b].key, dir);
        snprintf(payload, sizeof(payload),
            "{\"name\":\"%s\",\"stat_t\":\"%s/battery/%s\",\"avty_t\":\"%s\","
            "\"val_tpl\":\"{{ value_json.%s_kwh }}\",\"unit_of_meas\":\"kWh\","
            "\"dev_cla\":\"energy\",\"stat_cla\":\"total_increasing\","
            "\"sug_dsp_prc\":1,\"uniq_id\":\"%s_%s_bat_%s_kwh\","
            "\"dev\":{\"ids\":[\"%s\"],\"name\":\"Deye Display\",\"mdl\":\"ESP32-P4\",\"mf\":\"DIY\"}}",
            k ? BAT[b].dis : BAT[b].chg, s_cfg.base, BAT[b].key, s_t_avail,
            dir, s_devid, BAT[b].key, dir, s_devid);
        esp_mqtt_client_publish(s_client, topic, payload, 0, 1, true);
    }
    s_bat_disc |= 1 << b;
}

/* Own frame, so the live snapshot is off the stack again before the
 * discovery payloads go on it. */
static bool deye_bat_energy(double *chg, double *dis)
{
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    *chg = l.bat_chg_kwh; *dis = l.bat_dis_kwh;
    return l.ectr_ok && l.ectr_age_ms <= BAT_DEYE_MAX_AGE_MS;
}

static void publish_battery_energy(void)
{
    if (!s_client || !s_st.connected) return;
    double chg[N_BAT], dis[N_BAT];
    bool have[N_BAT];
    have[0] = deye_bat_energy(&chg[0], &dis[0]);
    have[1] = byd_energy_get(&chg[1], &dis[1]);

    for (unsigned b = 0; b < N_BAT; b++) {
        if (!have[b]) continue;
        if (s_cfg.discovery && !(s_bat_disc & (1 << b))) publish_battery_discovery(b);
        char topic[96], j[96];
        snprintf(topic, sizeof(topic), "%s/battery/%s", s_cfg.base, BAT[b].key);
        snprintf(j, sizeof(j), "{\"charge_kwh\":%.3f,\"discharge_kwh\":%.3f}", chg[b], dis[b]);
        esp_mqtt_client_publish(s_client, topic, j, 0, 0, s_cfg.retain);
    }
}

/* ---------------- Modbus-TCP trace (mb_trace.h) -----------------------
 * Every Modbus-TCP request, connect and close the poll workers record goes
 * out as one message on <base>/mbtrace/dev<N> -- filtered by the level and
 * device mask (<base>/mbtrace/set, "all 0" / "errors *" / "off"). Once a
 * minute each traced device gets a summary on <base>/mbtrace/stats/dev<N>.
 * Drained here, on the MQTT task, every 200 ms: a slow broker delays the
 * messages, never a poll. Not retained -- it is a log, not a state. */
static char     s_t_trace[64], s_t_trace_cmd[80];
static uint32_t s_trace_seq;           /* last record looked at                */
static uint32_t s_trace_lost;          /* overwritten before they could be sent */
static EXT_RAM_BSS_ATTR mbt_rec_t s_trace_buf[24];

/* Device labels come from the settings screen: keep them JSON-safe. */
static void json_safe(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    for (; src && *src && o + 1 < cap; src++)
        if (*src != '"' && *src != '\\' && (unsigned char)*src >= 0x20) dst[o++] = *src;
    dst[o] = '\0';
}

static void publish_trace_cfg(void)
{
    if (!s_client || !s_st.connected) return;
    uint8_t lvl, mask;
    mbt_get_cfg(&lvl, &mask);
    char t[96], j[64];
    snprintf(t, sizeof(t), "%s/cfg", s_t_trace);
    snprintf(j, sizeof(j), "{\"level\":\"%s\",\"mask\":%u}", mbt_level_name(lvl), mask);
    esp_mqtt_client_publish(s_client, t, j, 0, 1, true);
}

/* "<level>[ <devices>]", e.g. "all 0", "errors *", "off". */
static void handle_trace_cmd(const char *d)
{
    char lv[12] = "", dv[16] = "";
    if (sscanf(d, "%11s %15s", lv, dv) < 1) return;
    int level = mbt_level_parse(lv);
    uint8_t cur_lvl, mask;
    mbt_get_cfg(&cur_lvl, &mask);
    int m = dv[0] ? mbt_mask_parse(dv) : mask;
    if (level < 0 || m < 0) {
        ESP_LOGW(TAG, "trace cmd '%s' not understood (e.g. \"all 0\", \"errors *\", \"off\")", d);
        req_raise(MQTT_REQ_TRACE_CFG);
        return;
    }
    mbt_set_cfg((uint8_t)level, (uint8_t)m);
    nvs_store_set_mbt((uint8_t)level, (uint8_t)m);
    ESP_LOGI(TAG, "Modbus trace -> %s, devices 0x%02x", mbt_level_name(level), m);
    req_raise(MQTT_REQ_TRACE_CFG);
}

static void drain_trace(void)
{
    if (!s_client || !s_st.connected) return;     /* keep the place, send later */
    uint8_t lvl, mask;
    mbt_get_cfg(&lvl, &mask);
    if (lvl == MBT_LVL_OFF) { s_trace_seq = mbt_last_seq(); return; }

    mb_dev_live_t dl[MB_MAX_DEVICES];
    int nd = -1;
    int8_t rssi = 0; bool have_rssi = false;
    for (int round = 0; round < 4; round++) {        /* at most 96 per call */
        uint32_t lost = 0;
        int n = mbt_since(s_trace_seq, s_trace_buf, 24, &lost);
        s_trace_lost += lost;
        for (int i = 0; i < n; i++) {
            const mbt_rec_t *r = &s_trace_buf[i];
            s_trace_seq = r->seq;
            if (!mbt_wanted(r, lvl, mask)) continue;
            if (nd < 0) nd = modbus_tcp_get_device_live(dl, MB_MAX_DEVICES);
            char nm[28] = "", ip[34] = "";
            if (r->dev < nd) {
                json_safe(nm, sizeof(nm), dl[r->dev].name[0] ? dl[r->dev].name
                                                            : modbus_tcp_mfr_name(dl[r->dev].mfr));
                json_safe(ip, sizeof(ip), dl[r->dev].ip);
            }
            char j[360];
            int len = mbt_rec_json(r, nm, ip, j, sizeof(j) - 16);
            if (len < 2) continue;
            /* Anything that went wrong carries the WiFi signal of the moment:
             * the first suspect for a gateway that "does not answer". */
            if (!(r->kind == MBT_READ && r->res == MBT_OK)) {
                if (!have_rssi) {
                    wifi_mgr_status_t ws;
                    wifi_mgr_get_status(&ws);
                    rssi = ws.rssi; have_rssi = true;
                }
                len = len - 1 + snprintf(j + len - 1, sizeof(j) - (size_t)len + 1,
                                         ",\"rssi\":%d}", rssi);
            }
            char t[96];
            snprintf(t, sizeof(t), "%s/dev%u", s_t_trace, r->dev);
            esp_mqtt_client_publish(s_client, t, j, len, 0, 0);
        }
        if (n < 24) break;
    }
}

/* Once a minute: the window of every traced device that saw traffic. */
static void publish_trace_stats(void)
{
    uint8_t lvl, mask;
    mbt_get_cfg(&lvl, &mask);
    bool send = s_client && s_st.connected && lvl != MBT_LVL_OFF;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    mb_dev_live_t dl[MB_MAX_DEVICES];
    int nd = send ? modbus_tcp_get_device_live(dl, MB_MAX_DEVICES) : 0;
    wifi_mgr_status_t ws;
    if (send) wifi_mgr_get_status(&ws);
    for (int d = 0; d < MBT_DEVS; d++) {
        mbt_stats_t st;
        mbt_stats(d, true, true, now, &st);          /* windows restart either way */
        if (!send || !(mask & (1u << d))) continue;
        if (!st.req && !st.conn_ok && !st.conn_fail && !st.closes) continue;
        char nm[28] = "", extra[96], j[640], t[96];
        if (d < nd) json_safe(nm, sizeof(nm), dl[d].name[0] ? dl[d].name : modbus_tcp_mfr_name(dl[d].mfr));
        snprintf(extra, sizeof(extra), "\"rssi\":%d,\"heap_int\":%u,\"lost\":%lu",
                 ws.rssi, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned long)s_trace_lost);
        int len = mbt_stats_json(d, &st, now, nm, extra, j, sizeof(j));
        if (len < 0) continue;
        snprintf(t, sizeof(t), "%s/stats/dev%d", s_t_trace, d);
        esp_mqtt_client_publish(s_client, t, j, len, 0, 0);
    }
    if (!send) return;
    /* Who holds the 16 lwIP sockets: the cause behind most "no answer". */
    static EXT_RAM_BSS_ATTR char sj[2048];
    int len = sock_census_json(sj, sizeof(sj));
    if (len > 0) {
        char t[96];
        snprintf(t, sizeof(t), "%s/sockets", s_t_trace);
        esp_mqtt_client_publish(s_client, t, sj, len, 0, 0);
    }
}

/* Nothing counts as sent or announced any more: after a new connection, a
 * new broker or a new base topic everything goes out once in full. mqtt task
 * only. */
static void marks_reset(void)
{
    mqtt_curve_reset(&s_curve);
    s_en_disc = -1;                        /* announce the counters afresh */
    s_bat_disc = 0;
}

/* deye_ctrl's number of the forced mode the classic select (<base>/deye/mode/set)
 * itself started, 0 = none. It is what the one retained exception hangs on
 * (mqtt_cmd_stops_own): a replayed "Normal" may end THIS order and no other.
 * The source alone (DEYE_SRC_MQTT) is not enough -- a timed order under
 * em/deye_force/set carries it too, and so does a takeover by the power
 * number; neither is the select's order, neither is recorded here.
 * RAM only, like the order it names. Touched by the event handler only. */
static uint32_t s_classic_seq;

/* Runs on the MQTT client's task. It takes commands and hands them to the
 * modules; it never builds or publishes a state message itself -- it asks the
 * mqtt task to (req_raise), see "publish now" at the top. What it does send
 * is the constant "online" and the subscriptions. */
static void mqtt_event_handler(void *args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)args; (void)base; (void)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "connected");
        portENTER_CRITICAL(&s_mux); s_st.connected = true; portEXIT_CRITICAL(&s_mux);
        esp_mqtt_client_publish(s_client, s_t_avail, "online", 0, 1, true);
        /* Diagnostics, not control: offered even when MQTT may not steer. */
        esp_mqtt_client_subscribe(s_client, s_t_trace_cmd, 1);
        if (!s_cfg.deny_ctrl) {
            esp_mqtt_client_subscribe(s_client, s_t_mode_cmd, 1);
            esp_mqtt_client_subscribe(s_client, s_t_pwr_cmd, 1);
            char t[112];
            snprintf(t, sizeof(t), "%s/+/set", s_t_em_cmd);
            esp_mqtt_client_subscribe(s_client, t, 1);
        } else {
            ESP_LOGW(TAG, "MQTT control is off -- not subscribing to the command topics");
        }
        /* Discovery and every state once in full, whatever the send marks
         * say -- built by the mqtt task (serve_requests). */
        req_raise(MQTT_REQ_CONNECT);
        break;
    case MQTT_EVENT_DISCONNECTED:
        portENTER_CRITICAL(&s_mux); s_st.connected = false; portEXIT_CRITICAL(&s_mux);
        break;
    case MQTT_EVENT_DATA: {
        esp_mqtt_event_handle_t ev = event_data;
        char raw[24], d[24];
        int n = ev->data_len < (int)sizeof(raw) - 1 ? ev->data_len : (int)sizeof(raw) - 1;
        memcpy(raw, ev->data, n); raw[n] = '\0';
        /* Every valid payload is plain ASCII. Anything else (also a quote or
         * a backslash) cannot be a command and must not reach a result text
         * in the state JSON: it becomes "?", which nothing accepts. */
        mqtt_cmd_ascii(d, sizeof(d), raw);
        if (strlen(d) != strlen(raw) || (int)strlen(raw) != n) snprintf(d, sizeof(d), "?");

        if (ev->topic_len == (int)strlen(s_t_trace_cmd) &&
            !strncmp(ev->topic, s_t_trace_cmd, ev->topic_len)) {
            /* no replay of an old order */
            if (mqtt_cmd_may_act(MQTT_CMD_TRACE, ev->retain, false)) handle_trace_cmd(d);
            break;
        }

        bool is_mode = (ev->topic_len == (int)strlen(s_t_mode_cmd) &&
                        !strncmp(ev->topic, s_t_mode_cmd, ev->topic_len));
        bool is_pwr  = (ev->topic_len == (int)strlen(s_t_pwr_cmd) &&
                        !strncmp(ev->topic, s_t_pwr_cmd, ev->topic_len));

        /* <base>/em/<key>/set */
        size_t pl = strlen(s_t_em_cmd);
        if (ev->topic_len > (int)pl + 5 && !strncmp(ev->topic, s_t_em_cmd, pl) && ev->topic[pl] == '/' &&
            !strncmp(ev->topic + ev->topic_len - 4, "/set", 4)) {
            char kraw[24], key[24];
            int kl = ev->topic_len - (int)pl - 5;
            if (kl > 0 && kl < (int)sizeof(kraw)) {
                memcpy(kraw, ev->topic + pl + 1, kl); kraw[kl] = '\0';
                mqtt_cmd_ascii(key, sizeof(key), kraw);         /* as the payload above */
                if (strlen(key) != (size_t)kl) snprintf(key, sizeof(key), "?");
                handle_em_cmd(key, d, ev->retain);
                req_raise(MQTT_REQ_EM);        /* show HA the real state, accepted or not */
            }
            break;
        }

        /* A RETAINED command is not someone pressing a button now: the broker
         * replays it at every (re)subscribe -- after each WiFi drop, each
         * broker restart. A replayed start would begin a new forced session
         * each time, a replayed power command would rewrite registers and
         * restart the clock. State messages may be retained, commands not.
         * The one exception is spelled out: a retained "Normal" may end the
         * forced mode that the classic select ITSELF started -- that order,
         * by its number (s_classic_seq), and only while it is still the one
         * in force. Never one from the display, the web page or the energy
         * manager, and never MQTT's timed order (em/deye_force/set): it has
         * the same source, DEYE_SRC_MQTT, which is why the source used to
         * let a replayed "Normal" end a timed session. Here it is only
         * decided whether to try; deye_ctrl_release() below tests the number
         * again in the step that ends the order. */
        if (is_mode || is_pwr) {
            bool stop_own = is_mode &&
                            mqtt_cmd_stops_own(deye_mode_from_ha(d) == DEYE_MODE_NORMAL, s_classic_seq,
                                               deye_ctrl_get_seq(), deye_ctrl_get_mode() != DEYE_MODE_NORMAL);
            if (!mqtt_cmd_may_act(is_mode ? MQTT_CMD_DEYE_MODE : MQTT_CMD_DEYE_POWER, ev->retain, stop_own)) {
                retained_note(is_mode ? "deye/mode" : "deye/power", d);
                req_raise(MQTT_REQ_STATE);
                break;
            }
        }

        /* A belt to go with the braces above: a subscription the broker still
         * holds must not slip through after the switch was turned off -- nor
         * may the retained exception just above. */
        if ((is_mode || is_pwr) && s_cfg.deny_ctrl) {
            cmd_note(false, "Deye-Befehl '%s' abgelehnt – MQTT-Steuerung ist ausgeschaltet", d);
            break;                             /* cmd_note asks for the state: HA snaps back */
        }

        if (is_mode) {
            deye_mode_t m = deye_mode_from_ha(d);
            if (m == DEYE_MODE_COUNT) {
                /* cmd_note re-asserts the real state to HA */
                cmd_note(false, "Deye-Modus '%s' unbekannt", d);
                break;
            }
            if (ev->retain) {
                /* Only the exception gets here: a replayed "Normal" while the
                 * select's own order was seen in force. End THAT order, by
                 * its number -- a plain apply of Normal ends whatever runs.
                 * deye_ctrl compares the number in the same step that places
                 * Normal, so an order given a moment ago (after the look
                 * above) is not ended in its place: ESP_ERR_INVALID_STATE,
                 * and the replay is one more ignored retained command. */
                uint32_t own = s_classic_seq;
                esp_err_t e = deye_ctrl_release(own, DEYE_SRC_MQTT);
                /* Ended, or no longer the order in force: either way there is
                 * nothing of the select's left that a replay could end. */
                if (e == ESP_OK || e == ESP_ERR_INVALID_STATE) s_classic_seq = 0;
                if (e == ESP_OK) {
                    ESP_LOGW(TAG, "retained 'Normal' ended the classic select's own order #%u", (unsigned)own);
                    ctl_log("MQTT", "Gespeichertes (retained) Normal beendet den Zwangsmodus der klassischen Auswahl");
                    cmd_note(true, "Deye Normal (retained) angenommen – eigener Zwangsmodus beendet");
                } else if (e == ESP_ERR_INVALID_STATE) {
                    retained_note("deye/mode", d);
                    req_raise(MQTT_REQ_STATE);
                } else {
                    cmd_note(false, "Deye Normal (retained) abgelehnt – %s (0x%x)", deye_refusal(e), (unsigned)e);
                }
                break;
            }
            ESP_LOGI(TAG, "MQTT mode cmd '%s' -> %s", d, deye_ctrl_mode_name(m));
            int w = deye_ctrl_get_user_power();
            uint32_t seq = 0;
            esp_err_t e = deye_ctrl_apply_from(DEYE_SRC_MQTT, m, w, &seq);
            /* Refused at acceptance (restore owed to another device, marker
             * not storable, ...): say so where the operator looks. */
            if (e == ESP_OK) {
                /* A forced mode: this order is the select's own from now on.
                 * "Normal": whatever ran is ended, nothing of the select's is
                 * left. (Refused: the order before still runs, and so does
                 * its record.) */
                s_classic_seq = m == DEYE_MODE_NORMAL ? 0 : seq;
                cmd_note(true, "Deye %s %d W angenommen", d, w);
            } else {
                cmd_note(false, "Deye %s %d W abgelehnt – %s (0x%x)", d, w, deye_refusal(e), (unsigned)e);
            }
        } else if (is_pwr) {
            /* atoi("abc") is 0, which the clamp turned into 1000 W and applied.
             * Parse strictly: digits only, within the advertised range. */
            char *end = NULL;
            long w = strtol(d, &end, 10);
            if (end == d || (*end != '\0' && *end != '.') ||
                w < DEYE_POWER_MIN || w > DEYE_POWER_MAX) {
                cmd_note(false, "Deye-Leistung '%s' ungültig (%d bis %d W)", d, DEYE_POWER_MIN, DEYE_POWER_MAX);
                break;
            }
            ESP_LOGI(TAG, "MQTT power cmd %ld W", w);
            /* The power alone -- this used to be a full apply: 17 register
             * writes in Normal, and in a forced mode the session's clock
             * started over with every value.
             *   Normal:          only the preset for the next forced mode.
             *   a person's mode: the power changes, the session does not.
             *   the automation's: a person takes over -- a new order. Its
             *                    mode was the automation's choice, not the
             *                    mode select's: s_classic_seq does not learn
             *                    this number, so a replayed "Normal" does
             *                    not end it. */
            deye_mode_t cur = deye_ctrl_get_mode();
            esp_err_t e;
            if (cur == DEYE_MODE_NORMAL)
                e = deye_ctrl_set_preset((int)w);
            else if (deye_src_is_manual(deye_ctrl_get_source()))
                e = deye_ctrl_retune((int)w);
            else
                e = deye_ctrl_apply_from(DEYE_SRC_MQTT, cur, (int)w, NULL);
            if (e == ESP_OK) cmd_note(true, "Deye-Leistung %ld W angenommen", w);
            else cmd_note(false, "Deye-Leistung %ld W abgelehnt – %s (0x%x)", w, deye_refusal(e), (unsigned)e);
        }
        break;
    }
    default:
        break;
    }
}

/* (Re)create the client from the current config. Runs ONLY on the mqtt task:
 * mqtt_fwd_set_cfg() used to call this on the LVGL task, which destroyed
 * s_client while publish_state() on this task could be between its NULL check
 * and the publish -- and esp_mqtt_client_stop() blocks the UI for the whole
 * network timeout when the broker is unreachable. */
static volatile bool s_restart;

static void mqtt_apply(void)
{
    if (s_client) {
        /* Retained "offline" before we vanish, or HA keeps showing the device
         * as available with frozen values -- the last will only fires for an
         * unclean disconnect, not for esp_mqtt_client_stop(). */
        if (s_st.connected) {
            esp_mqtt_client_publish(s_client, s_t_avail, "offline", 0, 1, true);
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = NULL;
    }
    /* Requests of the old client are void, and nothing counts as sent to the
     * new broker or base topic: the next connection publishes everything
     * (serve_requests does the same again on MQTT_REQ_CONNECT). */
    portENTER_CRITICAL(&s_mux);
    s_st.connected = false; s_st.enabled = s_cfg.enabled;
    s_req = 0;
    portEXIT_CRITICAL(&s_mux);
    marks_reset();

    if (!s_cfg.enabled || s_cfg.host[0] == '\0') {
        ESP_LOGI(TAG, "disabled / no broker");
        return;
    }

    snprintf(s_t_avail, sizeof(s_t_avail), "%s/availability", s_cfg.base);
    snprintf(s_t_state, sizeof(s_t_state), "%s/state", s_cfg.base);
    snprintf(s_t_mode_cmd, sizeof(s_t_mode_cmd), "%s/deye/mode/set", s_cfg.base);
    snprintf(s_t_pwr_cmd,  sizeof(s_t_pwr_cmd),  "%s/deye/power/set", s_cfg.base);
    snprintf(s_t_em,        sizeof(s_t_em),        "%s/energy", s_cfg.base);
    snprintf(s_t_em_prices, sizeof(s_t_em_prices), "%s/energy/prices", s_cfg.base);
    snprintf(s_t_em_cmd,    sizeof(s_t_em_cmd),    "%s/em", s_cfg.base);
    snprintf(s_t_trace,     sizeof(s_t_trace),     "%s/mbtrace", s_cfg.base);
    snprintf(s_t_trace_cmd, sizeof(s_t_trace_cmd), "%s/mbtrace/set", s_cfg.base);

    esp_mqtt_client_config_t mc = {
        .broker.address.hostname  = s_cfg.host,
        .broker.address.port      = s_cfg.port,
        .broker.address.transport = MQTT_TRANSPORT_OVER_TCP,
    };
    if (s_cfg.user[0]) mc.credentials.username = s_cfg.user;
    if (s_cfg.pass[0]) mc.credentials.authentication.password = s_cfg.pass;
    if (s_cfg.lastwill) {
        mc.session.last_will.topic   = s_t_avail;
        mc.session.last_will.msg     = "offline";
        mc.session.last_will.qos     = 1;
        mc.session.last_will.retain  = true;
    }

    s_client = esp_mqtt_client_init(&mc);
    if (!s_client) { ESP_LOGE(TAG, "init failed"); return; }
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_client);
    ESP_LOGI(TAG, "client started -> %s:%u (base '%s')", s_cfg.host, s_cfg.port, s_cfg.base);
}

/* What the event handler asked for since the last look. A new connection:
 * discovery and every message once in full. */
static void serve_requests(void)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t r = s_req;
    s_req = 0;
    portEXIT_CRITICAL(&s_mux);
    r = mqtt_req_expand(r);
    if (!r || !s_client || !s_st.connected) return;   /* gone again: the next connect asks anew */
    if (r & MQTT_REQ_CONNECT) {
        marks_reset();
        publish_discovery();
        publish_em_discovery();
    }
    if (r & MQTT_REQ_TRACE_CFG) publish_trace_cfg();
    if (r & MQTT_REQ_STATE)     publish_state();
    if (r & MQTT_REQ_EM)        publish_em_state();
    if (r & MQTT_REQ_ENERGY) {
        publish_meter_energy();
        publish_battery_energy();
    }
}

static void mqtt_task(void *arg)
{
    (void)arg;
    s_task = xTaskGetCurrentTaskHandle();
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_devid, sizeof(s_devid), "deyedisp_%02x%02x%02x", mac[3], mac[4], mac[5]);

    load_cfg();
    mqtt_apply();

    int tick = 0, sub = 0, tr_tick = 0;
    for (;;) {
        /* 200 ms for the Modbus trace, everything else on the 1-s tick. The
         * wait ends early when the event handler asks for a message; the
         * request is served and the rest of the 200 ms waited out, so the
         * cadence below does not speed up with every command. */
        const TickType_t period = pdMS_TO_TICKS(200);
        TickType_t t0 = xTaskGetTickCount();
        for (;;) {
            TickType_t gone = xTaskGetTickCount() - t0;      /* wrap-safe */
            if (gone >= period) break;
            ulTaskNotifyTake(pdTRUE, period - gone);
            serve_requests();
        }
        drain_trace();
        sock_census_poll();                 /* a line the pool-dry sites asked for */
        if (++sub < 5) continue;
        sub = 0;
        if (++tr_tick >= 60) { tr_tick = 0; publish_trace_stats(); }
        if (s_restart) {                  /* settings saved -> re-create here */
            s_restart = false;
            mqtt_apply();
            tick = 0;
        }
        if (++tick % 5 == 0) {
            publish_state();
            /* New prices do not wait for the 30-s slot below. (Not accepted
             * by the client: tried again here every 5 s.) */
            if (s_curve.sent && price_feed_rev() != s_curve.rev) publish_em_state();
        }
        if (tick % 10 == 0) {                         /* = MB_ENERGY_POLL_MS */
            publish_meter_energy();
            publish_battery_energy();
        }
        if (tick >= 30) { tick = 0; publish_em_state(); }
    }
}

/* ----------------------------- public -------------------------------- */

esp_err_t mqtt_fwd_start(void)
{
    if (xTaskCreate(mqtt_task, "mqtt", 6144, NULL, 4, NULL) != pdPASS) return ESP_FAIL;
    return ESP_OK;
}

void mqtt_fwd_get_cfg(mqtt_cfg_t *out)
{
    if (!out) return;
    /* Lazy-load: the settings UI reads this at boot, before mqtt_fwd_start()
     * has run -- without this the tab would show empty fields and a Save would
     * wipe the stored broker. */
    if (!s_loaded) load_cfg();
    portENTER_CRITICAL(&s_mux); *out = s_cfg; portEXIT_CRITICAL(&s_mux);
}

esp_err_t mqtt_fwd_set_cfg(const mqtt_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    esp_err_t e = nvs_store_set_mqtt(cfg, sizeof(*cfg));   /* raw: "" stays unset */
    if (e == ESP_OK) {
        mqtt_cfg_t c = *cfg;
        normalize_cfg(&c);
        portENTER_CRITICAL(&s_mux); s_cfg = c; s_loaded = true; portEXIT_CRITICAL(&s_mux);
        s_restart = true;                 /* applied by the mqtt task, see mqtt_apply() */
    }
    return e;
}

void mqtt_fwd_get_status(mqtt_fwd_status_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux); *out = s_st; portEXIT_CRITICAL(&s_mux);
}
