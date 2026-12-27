#include "config_doc.h"
#include "nvs_store.h"
#include "webauth.h"        /* WEB_AUTH_PW_MAX only */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "nvs.h"
#include "mbedtls/base64.h"

static const char *TAG = "config_doc";

/* The operator's own Deye Normal profile travels as a top-level object with
 * its binding; deye_ctrl decides whether this device takes it. What became of
 * it -- which profile is stored once the import is done and whether it fits
 * the control target the device then has -- goes into the answer of the
 * import as "deye_nprof_note" ("" = no profile here and none in the file).
 * Kept here between config_doc_import() and config_doc_result_json(): both
 * run on the one httpd task, one after the other. */
#include "deye_ctrl.h"
#include "esp_attr.h"
#define NPROF_KEY "deye_nprof"
static EXT_RAM_BSS_ATTR char s_nprof_note[768];    /* the longest one is ~530 bytes */

/* Nothing in this file may log a VALUE: the document carries the WiFi keys,
 * both passwords and the private WireGuard key. Area names and lengths only. */

/* Saturating append, same as the jcat() helpers elsewhere: a bare
 * `o += snprintf()` lets o run past the buffer, and `doc + o` is then a pointer
 * past the end even if nothing is written. */
static int dcat(char *buf, size_t cap, int o, const char *fmt, ...)
{
    if (o < 0 || (size_t)o >= cap) return (int)cap - 1;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + o, cap - (size_t)o, fmt, ap);
    va_end(ap);
    if (n < 0) return o;
    o += n;
    return ((size_t)o >= cap) ? (int)cap - 1 : o;
}

int config_doc_escape(char *out, size_t cap, const char *in)
{
    static const char HEX[] = "0123456789abcdef";
    if (!out || cap == 0) return -1;
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p; p++) {
        char   esc[6];
        size_t n;
        if (*p == '"' || *p == '\\') {
            esc[0] = '\\'; esc[1] = (char)*p; n = 2;
        } else if (*p < 0x20 || *p == 0x7f) {
            esc[0] = '\\'; esc[1] = 'u'; esc[2] = '0'; esc[3] = '0';
            esc[4] = HEX[*p >> 4]; esc[5] = HEX[*p & 15]; n = 6;
        } else {
            esc[0] = (char)*p; n = 1;
        }
        if (o + n >= cap) { out[0] = '\0'; return -1; }
        memcpy(out + o, esc, n);
        o += n;
    }
    out[o] = '\0';
    return (int)o;
}

/* Appends `"key": "<escaped value>"`. A value that does not fit saturates the
 * offset like dcat() does, which the caller's size check then catches. */
static int dcat_str(char *doc, size_t cap, int o, const char *key, const char *val)
{
    o = dcat(doc, cap, o, "\"%s\": \"", key);
    if ((size_t)o >= cap - 1) return (int)cap - 1;
    int n = config_doc_escape(doc + o, cap - (size_t)o, val);
    if (n < 0) return (int)cap - 1;
    return dcat(doc, cap, o + n, "\"");
}

/* The per-tab card orders. Key in the document and area name in the answer
 * are the same constant text; the tab is what nvs_store knows it by. */
static const struct { const char *key, *tab; } ORDERS[CFG_DOC_N_ORDER_TABS] = {
    { "sec_order_em",      "em"      },
    { "sec_order_cfg",     "cfg"     },
    { "sec_order_inv",     "inv"     },
    { "sec_order_regs",    "regs"    },
    { "sec_order_frm",     "frm"     },
    { "sec_order_sys",     "sys"     },
    { "sec_order_emtiles", "emtiles" },
};
#define N_ORDERS (sizeof(ORDERS) / sizeof(ORDERS[0]))

/* --------------------------------- export ------------------------------ */

int config_doc_export(char *doc, size_t cap,
                      const cfg_blob_t *blobs, size_t n_blobs,
                      uint8_t *raw, char *b64, const char **err)
{
    const char *dummy;
    if (!err) err = &dummy;
    *err = "";
    if (!doc || cap < 64 || !raw || !b64) { *err = "bad arguments"; return -1; }
    /* In the store's recovery state every getter answers its default. A file
     * made of those would look like a backup and restore as a factory reset. */
    if (nvs_store_degraded()) {
        *err = "NVS im Wiederherstellungszustand: Einstellungen nicht lesbar, keine Sicherung";
        return -1;
    }

    char ap[NVS_AP_PSK_MAX] = "", pw[WEB_AUTH_PW_MAX] = "", order[NVS_SEC_ORDER_MAX] = "";
    /* Both getters answer ESP_OK for "nothing stored" (default / no password)
     * and an error for "stored, but not readable". The second must not go out
     * as the first: the restore would write the default over the real one. */
    if (nvs_store_get_ap_psk(ap, sizeof(ap)) != ESP_OK) {
        *err = "ap_psk not readable"; return -1;
    }
    if (nvs_store_get_web_pw(pw, sizeof(pw)) != ESP_OK) {
        *err = "web_pw not readable"; return -1;
    }
    nvs_store_get_sec_order(order, sizeof(order));   /* "" on any failure: only a layout */

    int o = dcat(doc, cap, 0,
        "{\n  \"format\": %d,\n  \"device\": \"" CFG_DOC_DEVICE "\",\n"
        "  \"note\": \"Sicherung der Einstellungen. Enthaelt Passwoerter und den "
        "privaten WireGuard-Schluessel -- entsprechend aufbewahren. "
        "Zurueckspielen: POST /config mit dieser Datei.\",\n"
        "  \"scalars\": {\n"
        "    \"brightness\": %u, \"contrast\": %u, \"sleep_secs\": %u, \"orientation\": %u,\n"
        "    \"grid_sp\": %d, \"sls_a\": %u,\n    ",
        CFG_DOC_FORMAT,
        (unsigned)nvs_store_get_brightness(), (unsigned)nvs_store_get_contrast(),
        (unsigned)nvs_store_get_sleep_secs(), (unsigned)nvs_store_get_orientation(),
        nvs_store_get_grid_sp(), (unsigned)nvs_store_get_sls_a());
    o = dcat_str(doc, cap, o, "ap_psk", ap);
    o = dcat(doc, cap, o, ", ");
    o = dcat_str(doc, cap, o, "web_pw", pw);
    o = dcat(doc, cap, o, ", ");
    o = dcat_str(doc, cap, o, "sec_order", order);
    /* The other tabs' orders (own keys, e.g. the energy tiles): they were
     * missing here, so a restore brought back only the meter tab's layout.
     * "" = built-in order, which the import writes back as "erase". */
    for (size_t i = 0; i < N_ORDERS; i++) {
        nvs_store_get_sec_order_tab(ORDERS[i].tab, order, sizeof(order));
        o = dcat(doc, cap, o, ",%s", i % 3 == 0 ? "\n    " : " ");
        o = dcat_str(doc, cap, o, ORDERS[i].key, order);
    }
    o = dcat(doc, cap, o, "\n  },\n  \"blobs\": {\n");

    for (size_t i = 0; i < n_blobs; i++) {
        const cfg_blob_t *b = &blobs[i];
        size_t len = b->cap;
        memset(raw, 0, b->cap);
        esp_err_t e;
        if (b->get_var) e = b->get_var(raw, &len);
        else            { len = b->size; e = b->get_fixed(raw, len); }

        size_t olen = 0;
        if (e == ESP_ERR_NVS_NOT_FOUND || (e == ESP_OK && len == 0)) {
            /* Never configured: null, which the import reads as "not in the file". */
            o = dcat(doc, cap, o, "    \"%s\": null%s\n",
                     b->key, i + 1 < n_blobs ? "," : "");
        } else if (e == ESP_OK &&
                   mbedtls_base64_encode((unsigned char *)b64, CFG_DOC_B64_CAP, &olen,
                                         raw, len) == 0) {
            o = dcat(doc, cap, o, "    \"%s\": \"%.*s\"%s\n",
                     b->key, (int)olen, b64, i + 1 < n_blobs ? "," : "");
        } else {
            /* Stored but unreadable. A backup that quietly lacks the MQTT
             * account is worse than none. */
            ESP_LOGE(TAG, "export: %s not readable (0x%x)", b->key, (unsigned)e);
            *err = "a settings block is not readable";
            return -1;
        }
        if ((size_t)o >= cap - 8) { *err = "config too large"; return -1; }
    }
    o = dcat(doc, cap, o, "  }");
    /* The operator's own Deye Normal profile -- only ever together with the
     * device it was taken from (bus, slave id, serial). A key of its own at
     * the top level: an older firmware's import does not look at it. */
    deye_nprof_t np;
    if (deye_ctrl_nprof_export(&np)) {
        o = dcat(doc, cap, o, ",\n  \"" NPROF_KEY "\": {\"v\": 1, \"bus\": %u, \"slave\": %u, \"sn\": \"%s\", \"regs\": [",
                 (unsigned)np.bus, (unsigned)np.slave, np.sn);   /* sn: 0-9A-Za-z only (deye_ctrl) */
        for (int i = 0; i < DEYE_NORMAL_ROWS; i++)
            o = dcat(doc, cap, o, "%s%u", i ? ", " : "", (unsigned)np.val[i]);
        o = dcat(doc, cap, o, "]}");
    }
    o = dcat(doc, cap, o, "\n}\n");
    if ((size_t)o >= cap - 1) { *err = "config too large"; return -1; }
    return o;
}

/* --------------------------------- import ------------------------------ */

typedef enum { SC_BRIGHT, SC_CONTRAST, SC_SLEEP, SC_ORIENT, SC_GRID_SP, SC_SLS } sc_id_t;

static const struct {
    const char *key;
    sc_id_t     id;
    double      lo, hi;
} NUMS[] = {
    { "brightness",  SC_BRIGHT,   0,       100    },
    { "contrast",    SC_CONTRAST, 0,       100    },
    { "sleep_secs",  SC_SLEEP,    0,       65535  },
    { "orientation", SC_ORIENT,   0,       255    },   /* a byte in NVS */
    { "grid_sp",     SC_GRID_SP,  -100000, 100000 },
    { "sls_a",       SC_SLS,      0,       255    },
};
#define N_NUMS (sizeof(NUMS) / sizeof(NUMS[0]))

static esp_err_t num_set(sc_id_t id, int v)
{
    switch (id) {
    case SC_BRIGHT:   return nvs_store_set_brightness((uint8_t)v);
    case SC_CONTRAST: return nvs_store_set_contrast((uint8_t)v);
    case SC_SLEEP:    return nvs_store_set_sleep_secs((uint16_t)v);
    case SC_ORIENT:   return nvs_store_set_orientation((uint8_t)v);
    case SC_GRID_SP:  return nvs_store_set_grid_sp(v);
    case SC_SLS:      return nvs_store_set_sls_a((uint8_t)v);
    }
    return ESP_ERR_INVALID_ARG;
}

static void area(cfg_import_t *res, const char *name, cfg_area_state_t st)
{
    if (res->n < CFG_DOC_MAX_AREAS) {
        res->name[res->n]  = name;
        res->state[res->n] = (uint8_t)st;
        res->n++;
    }
    if      (st == CFG_AREA_APPLIED) res->applied++;
    else if (st == CFG_AREA_FAILED)  res->failed++;
    else                             res->absent++;
}

static bool refuse(cfg_import_t *res, const char *where, const char *why)
{
    snprintf(res->err, sizeof(res->err), "%s: %s", where, why);
    return false;
}

static void wrote(cfg_import_t *res, const char *name, esp_err_t e)
{
    if (e != ESP_OK) ESP_LOGE(TAG, "import: %s: write failed (0x%x)", name, (unsigned)e);
    area(res, name, e == ESP_OK ? CFG_AREA_APPLIED : CFG_AREA_FAILED);
}

/* ------------- the own Deye Normal profile in an import (F17) -----------
 * Nobody sees this profile until a forced mode ends, so the answer of the
 * import has to say exactly what became of it: which profile is stored now
 * -- the backup's, or the one that was here before -- and whether it fits the
 * control target the device has once the import is in force. */

/* "Bus 0 / Adresse 7, Seriennummer 2301234567". sn=false for a profile
 * deye_ctrl has refused as out of range: its serial may be the very value
 * that is wrong, so it is not quoted back (the note is escaped all the same). */
static int nprof_who(char *b, size_t cap, int o, const deye_nprof_t *p, bool sn)
{
    o = dcat(b, cap, o, "Bus %u / Adresse %u", (unsigned)p->bus, (unsigned)p->slave);
    if (sn && p->sn[0]) o = dcat(b, cap, o, ", Seriennummer %.*s", DEYE_NPROF_SN_LEN, p->sn);
    return o;
}

static int nprof_target(char *b, size_t cap, int o, int bus, uint8_t slave)
{
    if (bus < 0) return dcat(b, cap, o, "keines (kein RS485-Master eingerichtet)");
    return dcat(b, cap, o, "Bus %d / Adresse %u", bus, (unsigned)slave);
}

static bool nprof_fits(const deye_nprof_t *p, int bus, uint8_t slave)
{
    return bus == (int)p->bus && slave == p->slave;
}

/* np: the profile of the file (NULL = none) and what deye_ctrl said to it.
 * st: the device BEFORE the import touched the profile -- the one stored then
 * (st->stored, st->prof), or a record this firmware does not use (why ==
 * DEYE_NP_UNKNOWN), and the control target still running (cur_bus/cur_slave).
 * tb/ts/pending: the control target of the RTU configuration NVS holds now,
 * and whether only the restart brings it. */
static void nprof_note(const deye_nprof_t *np, int why, const deye_nprof_status_t *st,
                       int tb, uint8_t ts, bool pending)
{
    char *b = s_nprof_note;
    const size_t cap = sizeof(s_nprof_note);
    const deye_nprof_t *old = st->stored ? &st->prof : NULL;
    bool unusable = !st->stored && st->why == DEYE_NP_UNKNOWN;
    b[0] = '\0';
    if (!np && !old && !unusable) return;   /* no profile here, none in the file */

    bool taken = np && why == DEYE_NPE_OK;
    int o = 0;
    if (!np) {
        o = dcat(b, cap, o, "Eigenes Deye-Normalprofil: keines in der Sicherung.");
    } else if (taken) {
        o = dcat(b, cap, o, "Eigenes Deye-Normalprofil aus der Sicherung gespeichert fuer ");
        o = nprof_who(b, cap, o, np, true);
        o = dcat(b, cap, o, ".");
        if (old) {
            o = dcat(b, cap, o, " Es ersetzt das bisher gespeicherte (");
            o = nprof_who(b, cap, o, old, true);
            o = dcat(b, cap, o, ").");
        } else if (unusable) {
            o = dcat(b, cap, o, " Es ersetzt einen Datensatz, den diese Firmware nicht verwendet hat.");
        }
    } else {
        o = dcat(b, cap, o, "Eigenes Deye-Normalprofil der Sicherung (fuer ");
        o = nprof_who(b, cap, o, np, why != DEYE_NPE_RANGE);
        o = dcat(b, cap, o, ") %s.",
                 why == DEYE_NPE_BINDING ? "uebersprungen: es gehoert nicht zum Steuerziel" :
                 why == DEYE_NPE_RANGE   ? "uebersprungen: ein Wert liegt ausserhalb des zulaessigen Bereichs"
                                         : "NICHT gespeichert: Schreiben fehlgeschlagen");
    }

    /* Skipped or absent: what was stored before is neither deleted nor
     * changed -- say so instead of implying the fixed profile. */
    if (!taken) {
        if (old) {
            o = dcat(b, cap, o, " Gespeichert bleibt das bisherige eigene Profil fuer ");
            o = nprof_who(b, cap, o, old, true);
            o = dcat(b, cap, o, ".");
        } else if (unusable) {
            o = dcat(b, cap, o, " Gespeichert bleibt ein Datensatz, den diese Firmware nicht verwendet "
                                "(unbekannte Version oder unzulaessiger Wert).");
        } else {
            o = dcat(b, cap, o, " Es ist kein eigenes Profil gespeichert.");
        }
    }

    /* The target the stored profile has to fit, and whether it does. Stored
     * is not applied: every Normal checks the device again (deye_ctrl). */
    const deye_nprof_t *now = taken ? np : old;
    o = dcat(b, cap, o, " Steuerziel%s: ", pending ? " nach dem Neustart" : "");
    o = nprof_target(b, cap, o, tb, ts);
    if (tb < 0)
        o = dcat(b, cap, o, ". Ohne Steuerziel wird kein Normal geschrieben.");
    else if (!now)
        o = dcat(b, cap, o, ". Normal schreibt das feste Profil.");
    else if (nprof_fits(now, tb, ts))
        o = dcat(b, cap, o, ". Das gespeicherte Profil gilt dafuer nach Geraetepruefung bei jedem Normal "
                            "(Bus, Adresse und, falls gespeichert, Seriennummer).");
    else
        o = dcat(b, cap, o, ". Das gespeicherte Profil gilt dafuer nicht: Normal schreibt das feste Profil.");

    /* An imported RTU record waits for the restart; a Normal before that
     * still goes to the running target and is judged against it. */
    if (pending) {
        o = dcat(b, cap, o, " Bis zum Neustart gilt noch das laufende Steuerziel: ");
        o = nprof_target(b, cap, o, st->cur_bus, st->cur_slave);
        dcat(b, cap, o, "%s",
             st->cur_bus < 0 ? "." :
             now && nprof_fits(now, st->cur_bus, st->cur_slave)
                 ? "; dafuer gilt das gespeicherte Profil nach Geraetepruefung."
                 : "; dafuer schreibt Normal das feste Profil.");
    }
}

/* The writing pass's turn for the profile -- after every blob, the RTU record
 * among them, has been written. The control target the profile must be bound
 * to is the one THAT configuration names (in force after the restart), not
 * the one still running: a backup that carries inverter B's RTU record and
 * B's profile used to lose the profile when restored on the display of A.
 * Asked from NVS and not from the file, so it is also right when the file has
 * no RTU record, or its write was refused: then the target stays what it was.
 *
 * A profile that is skipped changes nothing: one that was stored before stays
 * stored, bound to its own target as ever. There is one profile, so one that
 * is taken replaces it. */
static void nprof_restore(cfg_import_t *res, const deye_nprof_t *np)
{
    deye_nprof_status_t st;
    deye_ctrl_nprof_status(&st);            /* before the profile is touched */
    int tb = -1; uint8_t ts = 0; bool pending = false;
    deye_ctrl_nprof_import_target(&tb, &ts, &pending);

    int why = DEYE_NPE_OK;
    if (!np) {
        area(res, NPROF_KEY, CFG_AREA_ABSENT);
    } else {
        why = deye_ctrl_nprof_import(np, tb, ts, false);
        if (why == DEYE_NPE_BINDING || why == DEYE_NPE_RANGE)
            area(res, NPROF_KEY, CFG_AREA_ABSENT);          /* skipped: the note says why */
        else
            wrote(res, NPROF_KEY, why == DEYE_NPE_OK ? ESP_OK : ESP_FAIL);
    }
    nprof_note(np, why, &st, tb, ts, pending);
}

/* One walk over the document for BOTH passes, so the check and the write can
 * never disagree about what is valid. write=false: only validate, false =
 * refused (res->err says where). write=true: the same steps, now storing, one
 * state per area. A null or missing entry is "absent" in both. */
static bool walk(const cJSON *root, const cfg_blob_t *blobs, size_t n_blobs,
                 uint8_t *raw, esp_err_t (*set_web_pw)(const char *),
                 cfg_import_t *res, bool write)
{
    const cJSON *sc = cJSON_GetObjectItem(root, "scalars");
    const cJSON *bl = cJSON_GetObjectItem(root, "blobs");
    if (cJSON_IsNull(sc)) sc = NULL;
    if (cJSON_IsNull(bl)) bl = NULL;
    if (sc && !cJSON_IsObject(sc)) return refuse(res, "scalars", "kein Objekt");
    if (bl && !cJSON_IsObject(bl)) return refuse(res, "blobs", "kein Objekt");
    if (!sc && !bl) return refuse(res, "Datei", "enthaelt weder scalars noch blobs");

    const cJSON *v;
    for (size_t i = 0; i < N_NUMS; i++) {
        v = sc ? cJSON_GetObjectItem(sc, NUMS[i].key) : NULL;
        if (!v || cJSON_IsNull(v)) { if (write) area(res, NUMS[i].key, CFG_AREA_ABSENT); continue; }
        if (!cJSON_IsNumber(v) || !(v->valuedouble >= NUMS[i].lo && v->valuedouble <= NUMS[i].hi))
            return refuse(res, NUMS[i].key, "keine Zahl im erlaubten Bereich");
        if (write) wrote(res, NUMS[i].key, num_set(NUMS[i].id, (int)v->valuedouble));
    }

    /* An empty ap_psk is "absent", as it always was: there is no such thing as
     * an empty AP password to restore. */
    v = sc ? cJSON_GetObjectItem(sc, "ap_psk") : NULL;
    if (!v || cJSON_IsNull(v) || (cJSON_IsString(v) && !v->valuestring[0])) {
        if (write) area(res, "ap_psk", CFG_AREA_ABSENT);
    } else {
        size_t n = cJSON_IsString(v) ? strlen(v->valuestring) : 0;
        if (n < 8 || n >= NVS_AP_PSK_MAX)
            return refuse(res, "ap_psk", "kein Text von 8 bis 63 Byte");
        if (write) wrote(res, "ap_psk", nvs_store_set_ap_psk(v->valuestring));
    }

    v = sc ? cJSON_GetObjectItem(sc, "web_pw") : NULL;
    if (!v || cJSON_IsNull(v)) {
        if (write) area(res, "web_pw", CFG_AREA_ABSENT);
    } else {
        if (!cJSON_IsString(v) || strlen(v->valuestring) >= WEB_AUTH_PW_MAX)
            return refuse(res, "web_pw", "kein Text oder zu lang");
        if (write) wrote(res, "web_pw", set_web_pw(v->valuestring));
    }

    v = sc ? cJSON_GetObjectItem(sc, "sec_order") : NULL;
    if (!v || cJSON_IsNull(v)) {
        if (write) area(res, "sec_order", CFG_AREA_ABSENT);
    } else {
        if (!cJSON_IsString(v) || !nvs_store_sec_order_ok(v->valuestring))
            return refuse(res, "sec_order", "unzulaessige Zeichen oder zu lang");
        if (write) wrote(res, "sec_order", nvs_store_set_sec_order(v->valuestring));
    }

    /* Absent in a backup of an older firmware: left as they are. */
    for (size_t i = 0; i < N_ORDERS; i++) {
        v = sc ? cJSON_GetObjectItem(sc, ORDERS[i].key) : NULL;
        if (!v || cJSON_IsNull(v)) { if (write) area(res, ORDERS[i].key, CFG_AREA_ABSENT); continue; }
        if (!cJSON_IsString(v) || !nvs_store_sec_order_ok(v->valuestring))
            return refuse(res, ORDERS[i].key, "unzulaessige Zeichen oder zu lang");
        if (write) wrote(res, ORDERS[i].key,
                         nvs_store_set_sec_order_tab(ORDERS[i].tab, v->valuestring));
    }

    for (size_t i = 0; i < n_blobs; i++) {
        const cfg_blob_t *b = &blobs[i];
        v = bl ? cJSON_GetObjectItem(bl, b->key) : NULL;
        if (!v || cJSON_IsNull(v)) { if (write) area(res, b->key, CFG_AREA_ABSENT); continue; }
        if (!cJSON_IsString(v)) return refuse(res, b->key, "kein Text");

        size_t len = 0;
        if (mbedtls_base64_decode(raw, b->cap, &len,
                                  (const unsigned char *)v->valuestring,
                                  strlen(v->valuestring)) != 0 || len == 0)
            return refuse(res, b->key, "base64 ungueltig oder zu gross");

        /* Records of an older firmware are brought to the current layout by
         * the owner of the table (device list, energy manager). */
        if (b->fixup) {
            len = b->fixup(raw, len, b->cap);
            if (len == 0 || len > b->cap)
                return refuse(res, b->key, "passt zu keinem bekannten Aufbau");
        }
        /* A fixed-size blob must match exactly. A shorter one would be a
         * config from a firmware with fewer fields; the owning module handles
         * that on load, but writing it straight through would strip the newer
         * fields silently -- so refuse instead of half-restoring. */
        if (b->size && len != b->size)
            return refuse(res, b->key, "falsche Laenge");

        /* Known beforehand that the device will not take this record? Then
         * the file is refused HERE, in the pass that writes nothing -- not
         * discovered at its turn in the writing pass, with the device list
         * and the WiFi list before it already replaced. */
        if (!write && b->precheck) {
            const char *why = b->precheck(raw, len);
            if (why) return refuse(res, b->key, why);
        }

        if (write) wrote(res, b->key, b->set_var ? b->set_var(raw, len)
                                                 : b->set_fixed(raw, len));
    }

    /* The own Deye Normal profile. Malformed = the file is refused like any
     * other bad value. Well-formed but for ANOTHER control target (or with a
     * value deye_ctrl does not accept): skipped with a message, the rest of
     * the file is restored -- a backup moved to another display must not
     * carry one inverter's settings to the next.
     * The checking pass looks at its form only. Whether it is taken is
     * decided in the writing pass, BEHIND the blob loop above and nowhere
     * else: the control target it has to fit is the one of the RTU record
     * that loop has just stored (nprof_restore). */
    v = cJSON_GetObjectItem(root, NPROF_KEY);
    deye_nprof_t np;
    memset(&np, 0, sizeof(np));
    bool have_np = v && !cJSON_IsNull(v);
    if (have_np) {
        const cJSON *ver = cJSON_GetObjectItem(v, "v"),   *bus = cJSON_GetObjectItem(v, "bus");
        const cJSON *sl  = cJSON_GetObjectItem(v, "slave"), *sn = cJSON_GetObjectItem(v, "sn");
        const cJSON *rg  = cJSON_GetObjectItem(v, "regs");
        if (!cJSON_IsObject(v) || !cJSON_IsNumber(ver) || ver->valuedouble != 1 ||
            !cJSON_IsNumber(bus) || !(bus->valuedouble >= 0 && bus->valuedouble <= 254) ||
            !cJSON_IsNumber(sl)  || !(sl->valuedouble >= 0 && sl->valuedouble <= 255) ||
            (sn && !cJSON_IsNull(sn) && (!cJSON_IsString(sn) || strlen(sn->valuestring) > DEYE_NPROF_SN_LEN)) ||
            !cJSON_IsArray(rg) || cJSON_GetArraySize(rg) != DEYE_NORMAL_ROWS)
            return refuse(res, NPROF_KEY, "kein Normalprofil dieses Formats");
        for (int i = 0; i < DEYE_NORMAL_ROWS; i++) {
            const cJSON *e = cJSON_GetArrayItem(rg, i);
            if (!cJSON_IsNumber(e) || !(e->valuedouble >= 0 && e->valuedouble <= 65535))
                return refuse(res, NPROF_KEY, "kein Normalprofil dieses Formats");
            np.val[i] = (uint16_t)e->valuedouble;
        }
        np.bus = (uint8_t)bus->valuedouble;
        np.slave = (uint8_t)sl->valuedouble;
        if (cJSON_IsString(sn)) strncpy(np.sn, sn->valuestring, DEYE_NPROF_SN_LEN);
    }
    if (write) nprof_restore(res, have_np ? &np : NULL);
    return true;
}

esp_err_t config_doc_import(const char *body,
                            const cfg_blob_t *blobs, size_t n_blobs,
                            uint8_t *raw,
                            esp_err_t (*set_web_pw)(const char *pw),
                            cfg_import_t *res)
{
    if (!res) return ESP_ERR_INVALID_ARG;
    memset(res, 0, sizeof(*res));
    s_nprof_note[0] = '\0';
    if (!body || !raw || !set_web_pw || (n_blobs && !blobs) ||
        n_blobs + N_NUMS + 3 + N_ORDERS + 1 > CFG_DOC_MAX_AREAS) {
        refuse(res, "intern", "falscher Aufruf");
        return ESP_ERR_INVALID_ARG;
    }

    /* Recovery state: every write would fail, one area after the other. Say
     * the one true reason instead. */
    if (nvs_store_degraded()) {
        refuse(res, "NVS", "im Wiederherstellungszustand, nichts kann gespeichert werden");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *root = cJSON_Parse(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        refuse(res, "Datei", "kein JSON");
        return ESP_ERR_INVALID_ARG;
    }

    /* Refuse a document that is not ours: restoring a stranger's file would
     * overwrite the WiFi credentials of the device you are talking to. And a
     * format this firmware does not know: its blobs may mean something else. */
    const cJSON *dev = cJSON_GetObjectItem(root, "device");
    const cJSON *fmt = cJSON_GetObjectItem(root, "format");
    bool ok = true;
    if (!cJSON_IsString(dev) || strcmp(dev->valuestring, CFG_DOC_DEVICE) != 0)
        ok = refuse(res, "device", "keine Sicherung eines deye-display");
    else if (!cJSON_IsNumber(fmt) || fmt->valuedouble != (double)CFG_DOC_FORMAT)
        ok = refuse(res, "format", "unbekannte Formatversion");

    /* First the whole file, then the first write. */
    if (ok) ok = walk(root, blobs, n_blobs, raw, set_web_pw, res, false);
    if (ok) {
        res->n = res->applied = res->absent = res->failed = 0;
        walk(root, blobs, n_blobs, raw, set_web_pw, res, true);
    }
    cJSON_Delete(root);
    return ok ? ESP_OK : ESP_ERR_INVALID_ARG;
}

int config_doc_result_json(const cfg_import_t *res, char *out, size_t cap)
{
    static const char *const ST[] = { "absent", "applied", "failed" };
    if (!res || !out || cap < 2) return -1;
    /* "skipped" is what older scripts read: everything that was not written. */
    int o = dcat(out, cap, 0,
                 "{\"ok\":%s,\"applied\":%d,\"absent\":%d,\"failed\":%d,\"skipped\":%d,\"areas\":{",
                 res->failed ? "false" : "true", res->applied, res->absent, res->failed,
                 res->absent + res->failed);
    for (int i = 0; i < res->n; i++)
        o = dcat(out, cap, o, "%s\"%s\":\"%s\"", i ? "," : "", res->name[i],
                 ST[res->state[i] <= CFG_AREA_FAILED ? res->state[i] : CFG_AREA_FAILED]);
    o = dcat(out, cap, o, "},");
    /* Escaped: it may quote the serial number of a profile from the file. */
    if (s_nprof_note[0]) {
        o = dcat_str(out, cap, o, "deye_nprof_note", s_nprof_note);
        o = dcat(out, cap, o, ",");
    }
    o = dcat(out, cap, o, "\"note\":\"%s\"}",
             res->failed ? "Nicht alles uebernommen -- siehe areas (failed). "
                           "Neustart noetig (POST /ota/reboot)"
                         : "Neustart noetig (POST /ota/reboot)");
    return ((size_t)o >= cap - 1) ? -1 : o;
}
