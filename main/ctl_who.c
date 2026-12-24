#include "ctl_who.h"
#include "esp_attr.h"
#include "nvs_store.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "deye_ctrl.h"
#include "deye_force.h"
#include "modbus_rtu.h"
#include "modbus_tcp.h"
#include "fronius_storage.h"
#include "energy_mgr.h"
#include "em_cfg.h"
#include "em_planner.h"      /* em_soc_known(): only 0..100 % is a state of charge */
#include "bat_lock.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WHO_CLOCK_OK 1700000000LL

/* "bis 18:30 Uhr" when the clock is set, "noch 42 min" otherwise. */
static void until_text(char *b, size_t n, int64_t until, uint32_t left_s)
{
    time_t now = time(NULL);
    if ((int64_t)now >= WHO_CLOCK_OK) {
        time_t t = until > 0 ? (time_t)until : now + (time_t)left_s;
        struct tm tm;
        localtime_r(&t, &tm);
        snprintf(b, n, "bis %02d:%02d Uhr", tm.tm_hour, tm.tm_min);
    } else {
        snprintf(b, n, "noch %u min", (unsigned)((left_s + 59) / 60));
    }
}

/* ---- 4.2: is the battery doing what was confirmed? ---------------------
 * "Laden bestätigt" says the registers hold. Whether the inverter then
 * charges is another matter (BMS limit, a time-of-use window, a second
 * master). Fresh, signed measurements only; a tolerance around 0 W; a settle
 * time after every change. Charging LESS than asked near the target is
 * normal and no alert -- only the wrong DIRECTION is. */
#define FX_SETTLE_MS   60000      /* after an order or a set-point change   */
#define FX_AFTER_MS    45000      /* wrong direction for this long = alert  */
#define FX_TOL_W       150.0f
#define FX_FRESH_MS    15000u
static portMUX_TYPE s_fx_mux = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint32_t seq, rev;
    int64_t  changed_ms;       /* uptime of the last change of seq/rev     */
    int64_t  wrong_since_ms;   /* 0 = not wrong                            */
    float    w;                /* last measured battery power (+ = discharge) */
    uint8_t  state;            /* ctl_fx_t                                 */
} s_fx;

static void byd_effect_tick(int64_t now);

void ctl_who_effect_tick(void)
{
    deye_ctrl_status_t cs;
    deye_ctrl_get_status(&cs);
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    int64_t now = esp_timer_get_time() / 1000;
    bool fresh = l.valid && l.online && l.age_ms <= FX_FRESH_MS && isfinite(l.bat_p);

    portENTER_CRITICAL(&s_fx_mux);
    if (cs.seq != s_fx.seq || cs.rev != s_fx.rev) {
        s_fx.seq = cs.seq; s_fx.rev = cs.rev;
        s_fx.changed_ms = now;
        s_fx.wrong_since_ms = 0;
    }
    uint8_t st = CTL_FX_NONE;
    if (cs.mode != DEYE_MODE_NORMAL && cs.confirmed) {
        if (!fresh) { st = CTL_FX_UNKNOWN; s_fx.wrong_since_ms = 0; }
        else if (now - s_fx.changed_ms < FX_SETTLE_MS) st = CTL_FX_SETTLING;
        else {
            bool wrong = cs.mode == DEYE_MODE_FORCE_CHARGE ? l.bat_p > FX_TOL_W : l.bat_p < -FX_TOL_W;
            if (!wrong) { s_fx.wrong_since_ms = 0; st = CTL_FX_OK; }
            else {
                if (!s_fx.wrong_since_ms) s_fx.wrong_since_ms = now;
                st = now - s_fx.wrong_since_ms >= FX_AFTER_MS ? CTL_FX_WRONG : CTL_FX_OK;
            }
        }
    } else s_fx.wrong_since_ms = 0;
    s_fx.state = st;
    s_fx.w = fresh ? l.bat_p : NAN;
    portEXIT_CRITICAL(&s_fx_mux);
    byd_effect_tick(now);
}

/* ---- the same question for the BYD ---------------------------------------
 * Its order: a forced charge or discharge the Fronius has confirmed
 * (fs.forcing), or our discharge block in force (fs.blocked). Measured: the
 * battery's share of the hybrid's AC power from the regular poll (byd_w,
 * + = discharge) -- NAN there means no fresh value, and then the effect is
 * "unknown", never "fine". Same settle time and wrong-for-this-long rule as
 * for the Deye. The tolerance is wider with sun: byd_w is AC minus solar DC,
 * so the inverter's own losses show as a little "charging" that is none. */
#define FX_BYD_PV_SHARE 0.05f
static struct {
    uint32_t seq;              /* the forced order's number                  */
    uint16_t w;                /* its power                                  */
    uint8_t  what;             /* 0 none, 1 charge, 2 discharge, 3 block     */
    int64_t  changed_ms;
    int64_t  wrong_since_ms;
    float    meas;             /* last measured power (+ = discharge)        */
    uint8_t  state;            /* ctl_fx_t                                   */
    /* The poll's last VALID state of charge and its uptime (ms, 0 = none):
     * the poll's own value turns NAN when it goes stale, the facts still
     * show the last one with its age. */
    float    soc;
    int64_t  soc_ms;
} s_bfx;

static void byd_effect_tick(int64_t now)
{
    /* ~400 bytes and this runs on the energy manager's task: static. */
    static EXT_RAM_BSS_ATTR fronius_storage_status_t fs;
    fronius_storage_get(&fs);
    modbus_tcp_status_t ts;
    modbus_tcp_get_status(&ts);
    bool  fresh = ts.dev_count && ts.connected && mb_val_ok(ts.byd_w);
    float tol   = FX_TOL_W;
    if (mb_val_ok(ts.pv_w) && ts.pv_w * FX_BYD_PV_SHARE > tol) tol = ts.pv_w * FX_BYD_PV_SHARE;
    /* A forced mode wins over the block while it runs (fronius_storage.h). */
    uint8_t what = fs.force == FRONIUS_FORCE_CHARGE && fs.forcing ? 1
                 : fs.force != FRONIUS_FORCE_OFF && fs.forcing     ? 2
                 : fs.force == FRONIUS_FORCE_OFF && fs.blocked     ? 3 : 0;
    uint32_t seq = what == 1 || what == 2 ? fs.force_seq : 0;
    uint16_t w   = what == 1 || what == 2 ? fs.force_w : 0;

    portENTER_CRITICAL(&s_fx_mux);
    if (what != s_bfx.what || seq != s_bfx.seq || w != s_bfx.w) {
        s_bfx.what = what; s_bfx.seq = seq; s_bfx.w = w;
        s_bfx.changed_ms = now;
        s_bfx.wrong_since_ms = 0;
    }
    uint8_t st = CTL_FX_NONE;
    if (what) {
        if (!fresh) { st = CTL_FX_UNKNOWN; s_bfx.wrong_since_ms = 0; }
        else if (now - s_bfx.changed_ms < FX_SETTLE_MS) st = CTL_FX_SETTLING;
        else {
            /* charging ordered: discharging is wrong; discharging ordered:
             * charging is wrong; blocked: discharging is wrong */
            bool wrong = what == 2 ? ts.byd_w < -tol : ts.byd_w > tol;
            if (!wrong) { s_bfx.wrong_since_ms = 0; st = CTL_FX_OK; }
            else {
                if (!s_bfx.wrong_since_ms) s_bfx.wrong_since_ms = now;
                st = now - s_bfx.wrong_since_ms >= FX_AFTER_MS ? CTL_FX_WRONG : CTL_FX_OK;
            }
        }
    } else s_bfx.wrong_since_ms = 0;
    s_bfx.state = st;
    s_bfx.meas  = fresh ? ts.byd_w : NAN;
    if (ts.dev_count && ts.connected && em_soc_known(ts.byd_soc)) { s_bfx.soc = ts.byd_soc; s_bfx.soc_ms = now; }
    portEXIT_CRITICAL(&s_fx_mux);
}

uint8_t ctl_who_effect_byd(uint32_t *since_s, float *w)
{
    portENTER_CRITICAL(&s_fx_mux);
    uint8_t st = s_bfx.state;
    int64_t since = s_bfx.wrong_since_ms;
    float   p = s_bfx.meas;
    portEXIT_CRITICAL(&s_fx_mux);
    if (since_s) *since_s = since ? (uint32_t)((esp_timer_get_time() / 1000 - since) / 1000) : 0;
    if (w) *w = p;
    return st;
}

/* "ACHTUNG: ..." behind the BYD's detail while it runs against its order. */
static void byd_effect_note(ctl_who_t *o, bool block)
{
    uint32_t since = 0; float fw = NAN;
    if (ctl_who_effect_byd(&since, &fw) != CTL_FX_WRONG) return;
    size_t n = strlen(o->detail);
    if (n < sizeof(o->detail))
        snprintf(o->detail + n, sizeof(o->detail) - n, " ACHTUNG: seit %u s %s der BYD mit %.1f kW%s.",
                 (unsigned)since, fw > 0 ? "entl\xc3\xa4" "dt" : "l\xc3\xa4" "dt", fabsf(fw) / 1000.0f,
                 block ? " trotz Sperre" : "");
    if (o->level < CTL_WHO_WARN) o->level = CTL_WHO_WARN;
}

uint8_t ctl_who_effect(uint32_t *since_s, float *w)
{
    portENTER_CRITICAL(&s_fx_mux);
    uint8_t st = s_fx.state;
    int64_t since = s_fx.wrong_since_ms;
    float   p = s_fx.w;
    portEXIT_CRITICAL(&s_fx_mux);
    if (since_s) *since_s = since ? (uint32_t)((esp_timer_get_time() / 1000 - since) / 1000) : 0;
    if (w) *w = p;
    return st;
}

void ctl_who_deye(ctl_who_t *o)
{
    if (!o) return;
    memset(o, 0, sizeof(*o));
    deye_ctrl_status_t cs;
    deye_ctrl_get_status(&cs);
    mb_deye_live_t l;
    modbus_rtu_get_deye_live(&l);
    bool live = l.valid && l.online && isfinite(l.bat_p);

    if (cs.owed && cs.target_moved) {
        o->show  = true;
        o->level = CTL_WHO_ERR;
        snprintf(o->line, sizeof(o->line), "Deye \xc2\xb7 R\xc3\xbc" "cknahme am fr\xc3\xbcheren Ger\xc3\xa4t offen");
        snprintf(o->detail, sizeof(o->detail),
                 "%s wurde an Bus %u, Adresse %u geschrieben. Das Steuerziel ist jetzt ein anderes, dorthin wird "
                 "nichts von selbst gesendet. RS485-Einstellung zur\xc3\xbc" "ckstellen (dann l\xc3\xa4uft die "
                 "R\xc3\xbc" "cknahme an) oder \"Normal\" von Hand geben.",
                 cs.owed_mode == DEYE_MODE_FORCE_CHARGE ? "Zwangsladen" : "Zwangsentladen",
                 (unsigned)cs.tgt_bus, (unsigned)cs.tgt_slave);
        return;
    }
    if (cs.owed) {
        o->show  = true;
        o->level = CTL_WHO_ERR;
        snprintf(o->line, sizeof(o->line), "Deye \xc2\xb7 R\xc3\xbc" "cknahme ausstehend");
        snprintf(o->detail, sizeof(o->detail),
                 "%s kann im Wechselrichter noch aktiv sein. Normal ist seit %u s nicht best\xc3\xa4tigt "
                 "(Register %u), %u Versuche, n\xc3\xa4" "chster in %u s. RS485-Verbindung zum Deye pr\xc3\xbc" "fen.",
                 cs.owed_mode == DEYE_MODE_FORCE_CHARGE ? "Zwangsladen" : "Zwangsentladen",
                 (unsigned)cs.owed_s, (unsigned)cs.fail_reg, (unsigned)cs.owed_tries, (unsigned)cs.retry_in_s);
        return;
    }
    /* Settings store unreadable at boot: "Normal" is a default, not a fact --
     * a forced mode may still be in the inverter and nothing takes it back. */
    if (cs.mode == DEYE_MODE_NORMAL && nvs_store_degraded()) {
        o->level = CTL_WHO_WARN;
        o->show  = true;
        snprintf(o->line, sizeof(o->line), "Deye \xc2\xb7 R\xc3\xbc" "cknahme unbekannt");
        snprintf(o->detail, sizeof(o->detail),
                 "Einstellungsspeicher nicht lesbar: ob im Wechselrichter noch ein Zwangsbetrieb steht, ist unbekannt. "
                 "Es wird nichts von selbst gesendet \xe2\x80\x93 \"Normal\" von Hand geben.");
        return;
    }
    if (cs.mode == DEYE_MODE_NORMAL) {
        snprintf(o->line, sizeof(o->line), "Deye \xc2\xb7 Normal");
        snprintf(o->detail, sizeof(o->detail), "Der Wechselrichter regelt selbst%s.",
                 cs.state == DEYE_ST_WRITING ? " (wird gerade geschrieben)"
                 : cs.state == DEYE_ST_WAITING ? " (Normal wartet auf den Schreiber)"
                 : cs.confirmed ? " (best\xc3\xa4tigt)" : "");
        return;
    }

    o->show = true;
    char until[32];
    until_text(until, sizeof(until), 0, cs.left_s);
    const char *what = cs.mode == DEYE_MODE_FORCE_CHARGE ? "Laden" : "Entladen";
    snprintf(o->line, sizeof(o->line), "Deye \xc2\xb7 %s \xc2\xb7 %s %s",
             deye_ctrl_src_name((deye_src_t)cs.src), what, until);

    int n = snprintf(o->detail, sizeof(o->detail), "Von %s angefordert %.1f kW",
                     deye_ctrl_src_name((deye_src_t)cs.src), cs.user_power_w / 1000.0);
    if (cs.power_w != cs.user_power_w && n < (int)sizeof(o->detail))
        n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n,
                      cs.mode == DEYE_MODE_FORCE_CHARGE ? ", wegen SLS-Schutz (Netzbezug) auf %.1f kW begrenzt"
                                                                    : ", wegen Exportgrenze auf %.1f kW begrenzt",
                      cs.power_w / 1000.0);
    if (n < (int)sizeof(o->detail)) {
        /* The state belongs to the set-points asked for NOW (deye_ctrl's
         * rev): a new target is never shown next to the old success. */
        if (cs.state == DEYE_ST_WAITING)
            n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, ", wartet auf den Schreiber");
        else if (cs.state == DEYE_ST_WRITING)
            n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, ", wird geschrieben");
        else if (cs.confirmed)
            n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, ", %.1f kW zur\xc3\xbc" "ckgelesen",
                          cs.confirmed_w / 1000.0);
        else {
            n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n,
                          ", vom Wechselrichter NICHT best\xc3\xa4tigt (Register %u), wird wiederholt",
                          (unsigned)cs.fail_reg);
            o->level = CTL_WHO_ERR;
        }
    }
    if (n < (int)sizeof(o->detail)) {
        /* with its direction: 2 kW of charge and 2 kW of discharge used to
         * read the same */
        if (live) n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, ", gemessen %.1f kW %s",
                                fabsf(l.bat_p) / 1000.0f,
                                l.bat_p > 50.0f ? "Entladen" : l.bat_p < -50.0f ? "Laden" : "(ruht)");
        else      n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, ", Wirkung unbekannt (kein Messwert vom Deye)");
    }
    {
        uint32_t since = 0; float fw = NAN;
        if (ctl_who_effect(&since, &fw) == CTL_FX_WRONG && n < (int)sizeof(o->detail)) {
            n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n,
                          ". ACHTUNG: seit %u s %s der Deye mit %.1f kW", (unsigned)since,
                          fw > 0 ? "entl\xc3\xa4" "dt" : "l\xc3\xa4" "dt", fabsf(fw) / 1000.0f);
            if (o->level < CTL_WHO_WARN) o->level = CTL_WHO_WARN;
        }
    }
    if (cs.mode == DEYE_MODE_FORCE_DISCHARGE && modbus_tcp_sls_blind() && n < (int)sizeof(o->detail)) {
        n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, ". Exportbegrenzung OHNE Netzmesswert");
        if (o->level < CTL_WHO_WARN) o->level = CTL_WHO_WARN;
    }
    if (cs.mode == DEYE_MODE_FORCE_CHARGE && n < (int)sizeof(o->detail))
        snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, ". Ziel %u %%%s.", (unsigned)cs.charge_soc,
                 cs.confirmed && cs.confirmed_soc == cs.charge_soc ? " (im Wechselrichter)" : "");
    else if (n < (int)sizeof(o->detail))
        snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, ".");
}

static void ctl_who_byd_fill(ctl_who_t *o, const fronius_storage_status_t *fsp, const em_status_t *esp);

void ctl_who_byd(ctl_who_t *o)
{
    if (!o) return;
    memset(o, 0, sizeof(*o));
    /* Both structs have grown (restore bookkeeping, the reserve) and this
     * runs on the LVGL and the httpd task: not on their stacks. */
    struct who_tmp { fronius_storage_status_t fs; em_status_t es; } *tmp = calloc(1, sizeof(*tmp));
    if (!tmp) return;
    fronius_storage_get(&tmp->fs);
    em_mgr_get_status(&tmp->es);
    ctl_who_byd_fill(o, &tmp->fs, &tmp->es);
    free(tmp);
}

static void ctl_who_byd_fill(ctl_who_t *o, const fronius_storage_status_t *fsp, const em_status_t *esp)
{
#define fs (*fsp)
#define es (*esp)
    time_t now = time(NULL);
    long age = fs.read_at ? (long)((int64_t)now - fs.read_at) : -1;

    if (fs.dev_swapped) {
        /* F07: a proven exchange -- not "the old device is gone": another
         * inverter answers at the very address. Nothing is written to it,
         * and nothing is tried either; the operator decides. */
        o->show  = true;
        o->level = CTL_WHO_ERR;
        snprintf(o->line, sizeof(o->line), "BYD \xc2\xb7 anderer Fronius an der Adresse \xe2\x80\x93 R\xc3\xbc" "cknahme offen");
        snprintf(o->detail, sizeof(o->detail),
                 "An %s antwortet ein anderer Wechselrichter (Seriennummer %s, gespeichert ist %s). Es wird nichts "
                 "geschrieben. Entscheidung n\xc3\xb6tig: R\xc3\xbc" "cknahme aufgeben oder die gespeicherten Werte "
                 "\xc3\xbc" "bernehmen.",
                 fs.ip, fs.dev_sn[0] ? fs.dev_sn : "?", fs.restore_sn[0] ? fs.restore_sn : "?");
        return;
    }
    if (fs.dev_pending) {
        o->show  = true;
        o->level = CTL_WHO_ERR;
        snprintf(o->line, sizeof(o->line), "BYD \xc2\xb7 Fronius ersetzt \xe2\x80\x93 R\xc3\xbc" "cknahme am alten Ger\xc3\xa4t offen");
        snprintf(o->detail, sizeof(o->detail),
                 "Unsere Einstellung steht noch im fr\xc3\xbcheren Fronius (%s). Dorthin geht nur die R\xc3\xbc" "cknahme; "
                 "neue Auftr\xc3\xa4ge werden erst danach angenommen. %u Versuche%s%s",
                 fs.ip, (unsigned)fs.restore_tries, fs.restore_err[0] ? ": " : ".", fs.restore_err);
        return;
    }
    if (fs.restore_failed) {
        /* 2.3: readable or not -- the restore itself was refused */
        o->show  = true;
        o->level = CTL_WHO_ERR;
        snprintf(o->line, sizeof(o->line), "BYD \xc2\xb7 R\xc3\xbc" "cknahme fehlgeschlagen (%u Versuche)",
                 (unsigned)fs.restore_tries);
        snprintf(o->detail, sizeof(o->detail),
                 "Eine Einstellung von uns steht noch im Fronius (%s)%s. Letzter Fehler: %s. Wird wiederholt.",
                 fs.ip, fs.ok ? ", obwohl er antwortet" : "", fs.restore_err[0] ? fs.restore_err : "unbekannt");
        return;
    }
    if (fs.restore_needed && !fs.ok && !fs.force && !fs.lock_req && !fs.blocked) {
        o->show  = true;
        o->level = CTL_WHO_ERR;
        snprintf(o->line, sizeof(o->line), "BYD \xc2\xb7 R\xc3\xbc" "cknahme ausstehend");
        if (age >= 0)
            snprintf(o->detail, sizeof(o->detail),
                     "Eine Einstellung von uns steht noch im Fronius (%s). Seit %ld s nicht erreichbar: %s",
                     fs.ip, age, fs.err[0] ? fs.err : "keine Antwort");
        else
            snprintf(o->detail, sizeof(o->detail),
                     "Eine Einstellung von uns steht noch im Fronius (%s) und wurde noch nicht zur\xc3\xbc" "ckgenommen: %s",
                     fs.ip, fs.err[0] ? fs.err : "noch kein Versuch");
        return;
    }
    if (fs.force) {
        o->show = true;
        char until[32];
        until_text(until, sizeof(until), fs.force_until, 0);
        const char *who = fronius_storage_src_name(fs.force_src);
        if (!who || !who[0]) who = es.thr_active[1] ? "Preisschwelle" : es.byd_chg_ours ? "Ladeplan" : "Handbetrieb";
        snprintf(o->line, sizeof(o->line), "BYD \xc2\xb7 %s \xc2\xb7 %s %s", who,
                 fs.force == FRONIUS_FORCE_CHARGE ? "Laden" : "Entladen", until);
        /* The registers read back as written are no proof: the Fronius'
         * own charge state (SunSpec ChaSt 3 DISCHARGING, 4 CHARGING) must
         * agree too (2026-12-24: confirmed, ChaSt 3, 5 kW out). */
        bool st_wrong = fs.forcing &&
            ((fs.force == FRONIUS_FORCE_CHARGE && fs.cha_st == 3) ||
             (fs.force == FRONIUS_FORCE_DISCHARGE && fs.cha_st == 4));
        snprintf(o->detail, sizeof(o->detail), "Angefordert %.1f kW bis %.0f %%, vom Fronius %s%s%s",
                 fs.force_w / 1000.0, (double)fs.force_soc,
                 st_wrong ? (fs.cha_st == 3 ? "\xc3\xbc" "bernommen, er meldet aber ENTLADEN."
                                            : "\xc3\xbc" "bernommen, er meldet aber LADEN.")
                 : fs.forcing ? "best\xc3\xa4tigt." : "noch NICHT best\xc3\xa4tigt.",
                 fs.err[0] ? " " : "", fs.err);
        if (!fs.forcing || st_wrong) o->level = CTL_WHO_WARN;
        byd_effect_note(o, false);
        return;
    }
    if (fs.lock_req || fs.blocked) {
        o->show = true;
        snprintf(o->line, sizeof(o->line), "BYD \xc2\xb7 Entladen gesperrt (%s)",
                 fs.lock_req ? "von Hand" : es.thr_active[0] ? "Preisschwelle l\xc3\xa4" "dt den Deye" : "Ladeplan");
        snprintf(o->detail, sizeof(o->detail), "Sperre %s%s%s",
                 fs.blocked ? "vom Fronius best\xc3\xa4tigt." : "angefordert, noch NICHT best\xc3\xa4tigt.",
                 fs.err[0] ? " " : "", fs.err);
        if (!fs.blocked) o->level = CTL_WHO_WARN;
        byd_effect_note(o, true);
        return;
    }
    if (nvs_store_degraded()) {
        o->level = CTL_WHO_WARN;
        o->show  = true;
        snprintf(o->line, sizeof(o->line), "BYD \xc2\xb7 R\xc3\xbc" "cknahme unbekannt");
        snprintf(o->detail, sizeof(o->detail),
                 "Einstellungsspeicher nicht lesbar: ob am Fronius noch eigene Einstellungen stehen, ist unbekannt. "
                 "Grenzen am Fronius selbst pr\xc3\xbc" "fen.");
    } else {
    snprintf(o->line, sizeof(o->line), "BYD \xc2\xb7 Normal");
    snprintf(o->detail, sizeof(o->detail), "Der Fronius regelt selbst.");
    }
#undef fs
#undef es
}

/* The internet fetches are suspended (energy_mgr: no task for them): said
 * on the automation's line whatever else stands there. */
static void feeds_note(ctl_who_t *o)
{
    char tr[96];
    if (em_mgr_feeds_trouble(tr, sizeof(tr))) {
        /* the task runs but gets nowhere (energy_mgr: feed watchdog) */
        o->show = true;
        if (o->level < CTL_WHO_WARN) o->level = CTL_WHO_WARN;
        size_t n = strlen(o->line);
        if (n < sizeof(o->line)) snprintf(o->line + n, sizeof(o->line) - n, " \xc2\xb7 Abrufe gest\xc3\xb6rt");
        n = strlen(o->detail);
        if (n < sizeof(o->detail))
            snprintf(o->detail + n, sizeof(o->detail) - n,
                     "%s%s: Preise und Prognosen werden nicht erneuert, die Preisregel l\xc3\xa4" "dt nur zu echten "
                     "Preisen. Nach einer Stunde startet das Ger\xc3\xa4t neu, sobald kein Zwangsbetrieb l\xc3\xa4uft.",
                     n ? " " : "", tr);
        return;
    }
    if (!em_mgr_feeds_suspended()) return;
    o->show = true;
    if (o->level < CTL_WHO_WARN) o->level = CTL_WHO_WARN;
    size_t n = strlen(o->line);
    if (n < sizeof(o->line)) snprintf(o->line + n, sizeof(o->line) - n, " \xc2\xb7 Abrufe ausgesetzt");
    n = strlen(o->detail);
    if (n < sizeof(o->detail))
        snprintf(o->detail + n, sizeof(o->detail) - n,
                 "%sEingeschr\xc3\xa4nkter Betrieb: Preise, PV-Prognose und Wetter werden nicht abgerufen "
                 "(keine Aufgabe daf\xc3\xbcr, zu wenig Speicher). Die lokale \xc3\x9c" "berwachung l\xc3\xa4uft weiter.",
                 n ? " " : "");
}

static void ctl_who_auto_fill(ctl_who_t *o);

void ctl_who_auto(ctl_who_t *o)
{
    if (!o) return;
    memset(o, 0, sizeof(*o));
    ctl_who_auto_fill(o);
    feeds_note(o);
}

static void ctl_who_auto_fill(ctl_who_t *o)
{
    /* Only the few fields needed are copied out: em_cfg_t is too large for
     * the stack of the LVGL task, and a static would be shared with httpd. */
    em_cfg_t *cp = malloc(sizeof(*cp));
    if (!cp) return;
    em_cfg_get(cp);
    struct { uint8_t mode, byd_ctrl, thr_on[2], thr_soc[2]; float thr_ct[2]; } c = {
        .mode = cp->mode, .byd_ctrl = cp->byd_ctrl,
        .thr_on = { cp->thr_on[0], cp->thr_on[1] }, .thr_soc = { cp->thr_soc[0], cp->thr_soc[1] },
        .thr_ct = { cp->thr_ct[0], cp->thr_ct[1] },
    };
    free(cp);
    int64_t pause = em_mgr_pause_until();
    bool thr = c.thr_on[0] || (c.thr_on[1] && c.byd_ctrl);

    if (pause) {
        o->show = true;
        char until[32];
        until_text(until, sizeof(until), pause, 0);
        snprintf(o->line, sizeof(o->line), "Automatisches Laden pausiert %s", until);
        snprintf(o->detail, sizeof(o->detail),
                 "Plan und Preisschwellen beider Akkus ruhen. Sperren und Grenzen von Hand gelten weiter.");
        return;
    }
    if (c.mode != EM_MODE_AUTO && thr) {
        o->show = true;
        snprintf(o->line, sizeof(o->line), "Planer aus \xc2\xb7 Preisregel aktiv");
        int n = snprintf(o->detail, sizeof(o->detail), "Auch ohne Planer wird geladen:");
        if (c.thr_on[0] && n < (int)sizeof(o->detail))
            n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, " Deye unter %.1f ct bis %u %%.",
                          (double)c.thr_ct[0], (unsigned)c.thr_soc[0]);
        if (c.thr_on[1] && c.byd_ctrl && n < (int)sizeof(o->detail))
            n += snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, " BYD unter %.1f ct bis %u %%.",
                          (double)c.thr_ct[1], (unsigned)c.thr_soc[1]);
        if (n < (int)sizeof(o->detail))
            snprintf(o->detail + n, sizeof(o->detail) - (size_t)n, " Pausieren: \"Automatisches Laden pausieren\".");
        return;
    }
    snprintf(o->line, sizeof(o->line), "%s", c.mode == EM_MODE_AUTO ? "Planer: Automatik" : "Planer aus");
}

/* ---- the facts behind the lines (ctl_who.h: ctl_who_facts_t) ------------ */

static void facts_init(ctl_who_facts_t *f)
{
    memset(f, 0, sizeof(*f));
    f->soc_pct    = NAN;
    f->soc_age_s  = UINT32_MAX;
    f->conf_w     = -1;
    f->conf_age_s = UINT32_MAX;
}

static uint32_t ms_to_s(uint32_t ms) { return ms == UINT32_MAX ? UINT32_MAX : ms / 1000u; }

void ctl_who_facts_deye(ctl_who_facts_t *f)
{
    if (!f) return;
    facts_init(f);
    deye_ctrl_status_t cs;
    deye_ctrl_get_status(&cs);

    /* The device: the control target now, and -- when it differs -- the one
     * our intervention (or the Normal still owed) belongs to. */
    int bus = -1;
    uint8_t slave = 0;
    modbus_rtu_deye_target(&bus, &slave);
    int n = bus < 0 ? snprintf(f->dev, sizeof(f->dev), "kein Steuerbus (kein RTU-Master eingerichtet)")
                    : snprintf(f->dev, sizeof(f->dev), "Bus %d, Adresse %u", bus, (unsigned)slave);
    bool ours = cs.tgt_bus != 0xFF && (cs.mode != DEYE_MODE_NORMAL || cs.owed);
    if (ours && (bus < 0 || (int)cs.tgt_bus != bus || cs.tgt_slave != slave) && n > 0 && n < (int)sizeof(f->dev))
        snprintf(f->dev + n, sizeof(f->dev) - (size_t)n, "; unser Eingriff steht an Bus %u, Adresse %u",
                 (unsigned)cs.tgt_bus, (unsigned)cs.tgt_slave);

    /* The last VALID state of charge and its age. Only 0..100 % counts
     * (F04): a register reading 65535 is no "last value". */
    float soc = NAN;
    uint32_t age_ms = UINT32_MAX;
    if (modbus_rtu_deye_soc(&soc, &age_ms) && em_soc_known(soc)) {
        f->soc_pct   = soc;
        f->soc_age_s = ms_to_s(age_ms);
    }

    /* Requested against confirmed, for the forced mode in force. */
    if (cs.mode != DEYE_MODE_NORMAL) {
        f->req   = cs.mode == DEYE_MODE_FORCE_CHARGE ? CTL_REQ_CHARGE : CTL_REQ_DISCHARGE;
        f->req_w = cs.power_w;
        int w = -1;
        uint32_t cage = UINT32_MAX;
        bool pc = deye_ctrl_get_power_confirmed(&w, &cage);
        f->confirmed = pc && cs.confirmed;
        if (w >= 0) {
            f->conf       = f->req;            /* read back for THIS order */
            f->conf_w     = w;
            f->conf_age_s = ms_to_s(cage);
        }
    }

    /* Why an undo is open -- the worst first, as on the line. */
    if (cs.owed && cs.target_moved) {
        f->undo = CTL_UNDO_DEYE_MOVED;
        snprintf(f->undo_txt, sizeof(f->undo_txt),
                 "Normal geh\xc3\xb6rt zu Bus %u, Adresse %u \xe2\x80\x93 das Steuerziel ist jetzt ein anderes. "
                 "Nichts wird von selbst gesendet.", (unsigned)cs.tgt_bus, (unsigned)cs.tgt_slave);
    } else if (cs.owed) {
        f->undo = CTL_UNDO_DEYE_OWED;
        snprintf(f->undo_txt, sizeof(f->undo_txt),
                 "Normal seit %u s nicht best\xc3\xa4tigt (Register %u), %u Versuche, n\xc3\xa4" "chster in %u s.",
                 (unsigned)cs.owed_s, (unsigned)cs.fail_reg, (unsigned)cs.owed_tries, (unsigned)cs.retry_in_s);
    } else if (cs.unchecked) {
        f->undo = CTL_UNDO_DEYE_UNCHECKED;
        snprintf(f->undo_txt, sizeof(f->undo_txt), "%s.", deye_ctrl_unchecked_de(cs.unchecked));
    } else if (cs.mode == DEYE_MODE_NORMAL && nvs_store_degraded()) {
        f->undo = CTL_UNDO_STORE;
        snprintf(f->undo_txt, sizeof(f->undo_txt),
                 "Einstellungsspeicher nicht lesbar: ob noch ein Zwangsbetrieb im Wechselrichter steht, ist unbekannt.");
    }
}

/* A cut text is fine here (display only); using snprintf's result keeps
 * -Wformat-truncation quiet without hiding real overflows elsewhere. */
static inline int ctl_cut(int n) { return n; }

/* ", Port 502, Unit 1" for the Fronius the storage module talks to. Its
 * status carries the IP only; the unit comes from the device list -- and is
 * left out when that IP holds more than one candidate (a datalogger with
 * several inverters), rather than guessed. */
static int fronius_unit_txt(char *b, size_t cap, const char *ip, const mb_dev_cfg_t *d, int nd)
{
    int hit = -1, cnt = 0;
    for (int i = 0; i < nd; i++)
        if (d[i].enabled && d[i].mfr == MB_MFR_FRONIUS && d[i].role == MB_ROLE_INVERTER && !strcmp(d[i].ip, ip)) {
            hit = i;
            cnt++;
        }
    if (cnt == 1)
        return snprintf(b, cap, ", Port %u, Unit %u", (unsigned)(d[hit].port ? d[hit].port : 502),
                        (unsigned)d[hit].slave);
    if (cnt > 1) return snprintf(b, cap, ", Unit nicht eindeutig (%d Ger\xc3\xa4te an dieser IP)", cnt);
    return 0;
}

static uint8_t byd_dir(uint8_t force)
{
    return force == FRONIUS_FORCE_CHARGE ? CTL_REQ_CHARGE : force == FRONIUS_FORCE_DISCHARGE ? CTL_REQ_DISCHARGE
                                                                                                : CTL_REQ_NONE;
}

void ctl_who_facts_byd(ctl_who_facts_t *f)
{
    if (!f) return;
    facts_init(f);
    /* ~1 kB together and this runs on the httpd task: heap. */
    struct facts_tmp { fronius_storage_status_t fs; mb_dev_cfg_t devs[MB_MAX_DEVICES]; } *t = calloc(1, sizeof(*t));
    if (!t) {
        snprintf(f->dev, sizeof(f->dev), "unbekannt (kein Speicher frei)");
        return;
    }
    const fronius_storage_status_t *fs = &t->fs;
    fronius_storage_get(&t->fs);
    int nd = modbus_tcp_get_devices(t->devs, MB_MAX_DEVICES);
    time_t now = time(NULL);
    bool clock = (int64_t)now >= WHO_CLOCK_OK;

    /* The device: IP, unit, and whose serial number. */
    if (!fs->ip[0]) {
        snprintf(f->dev, sizeof(f->dev), "kein Fronius-Speicher gefunden");
    } else {
        int n = snprintf(f->dev, sizeof(f->dev), "Fronius %s", fs->ip);
        /* The module names the port and unit it addresses; the device list is
         * only the fallback for a status without them. */
        if (n > 0 && n < (int)sizeof(f->dev)) {
            if (fs->port && fs->unit)
                n += snprintf(f->dev + n, sizeof(f->dev) - (size_t)n, ", Port %u, Unit %u",
                              (unsigned)fs->port, (unsigned)fs->unit);
            else
                n += fronius_unit_txt(f->dev + n, sizeof(f->dev) - (size_t)n, fs->ip, t->devs, nd);
        }
        if (n > 0 && n < (int)sizeof(f->dev)) {
            if (fs->dev_swapped)
                snprintf(f->dev + n, sizeof(f->dev) - (size_t)n, ", Seriennummer %s \xe2\x80\x93 ANDERES Ger\xc3\xa4t "
                         "(unsere Werte geh\xc3\xb6ren zu %s)", fs->dev_sn, fs->restore_sn);
            else if (fs->dev_sn[0])
                snprintf(f->dev + n, sizeof(f->dev) - (size_t)n, ", Seriennummer %s", fs->dev_sn);
            else if (fs->restore_sn[0])
                snprintf(f->dev + n, sizeof(f->dev) - (size_t)n, ", Seriennummer %s (gespeichert, noch nicht gelesen)",
                         fs->restore_sn);
            else
                snprintf(f->dev + n, sizeof(f->dev) - (size_t)n, ", Seriennummer nicht gelesen");
        }
    }

    /* The last VALID state of charge: the poll's now (age 0), else the
     * newer of the poll's last one and the storage module's last one. */
    modbus_tcp_status_t ts;
    modbus_tcp_get_status(&ts);
    if (ts.dev_count && ts.connected && em_soc_known(ts.byd_soc)) {
        f->soc_pct   = ts.byd_soc;
        f->soc_age_s = 0;
    } else {
        portENTER_CRITICAL(&s_fx_mux);
        float   ps  = s_bfx.soc;
        int64_t pms = s_bfx.soc_ms;
        portEXIT_CRITICAL(&s_fx_mux);
        if (pms) {
            int64_t a = (esp_timer_get_time() / 1000 - pms) / 1000;
            f->soc_pct   = ps;
            f->soc_age_s = a < 0 ? 0 : (uint32_t)a;
        }
        if (fs->soc_last_at && clock && em_soc_known(fs->soc_last_pct)) {
            int64_t a = (int64_t)now - fs->soc_last_at;
            if (a < 0) a = 0;
            if (f->soc_age_s == UINT32_MAX || (uint32_t)a < f->soc_age_s) {
                f->soc_pct   = fs->soc_last_pct;
                f->soc_age_s = (uint32_t)a;
            }
        }
    }

    /* Requested against confirmed. A forced mode wins over the block. */
    if (fs->force != FRONIUS_FORCE_OFF) {
        f->req       = byd_dir(fs->force);
        f->req_w     = fs->force_w;
        f->confirmed = fs->forcing;
    } else if (fs->lock_req || fs->blocked) {
        f->req       = CTL_REQ_BLOCK;
        f->confirmed = fs->blocked;
    }
    uint32_t read_age = fs->read_at && clock && (int64_t)now >= fs->read_at ? (uint32_t)((int64_t)now - fs->read_at)
                                                                           : UINT32_MAX;
    if (fs->force_conf_seq && byd_dir(fs->force_conf) != CTL_REQ_NONE) {
        f->conf       = byd_dir(fs->force_conf);
        f->conf_w     = fs->force_conf_w;
        f->conf_age_s = read_age;
    } else if (fs->blocked) {
        f->conf       = CTL_REQ_BLOCK;
        f->conf_w     = 0;
        f->conf_age_s = read_age;
    }

    /* Why an undo is open -- the worst first, as on the line. */
    if (fs->dev_swapped) {
        f->undo = CTL_UNDO_BYD_SWAPPED;
        (void)ctl_cut(snprintf(f->undo_txt, sizeof(f->undo_txt),
                 "Unsere Werte geh\xc3\xb6ren zu Seriennummer %s, an %s antwortet %s. Nichts wird geschrieben "
                 "\xe2\x80\x93 aufgeben oder \xc3\xbc" "bernehmen entscheidet der Betreiber.",
                 fs->restore_sn, fs->ip, fs->dev_sn));
    } else if (fs->dev_pending) {
        f->undo = CTL_UNDO_BYD_DEV;
        (void)ctl_cut(snprintf(f->undo_txt, sizeof(f->undo_txt),
                 "Unsere Einstellung steht noch im fr\xc3\xbcheren Fronius (%s), nur die R\xc3\xbc" "cknahme geht dorthin. "
                 "%u Versuche%s%s", fs->ip, (unsigned)fs->restore_tries, fs->restore_err[0] ? ": " : ".",
                 fs->restore_err));
    } else if (fs->restore_failed) {
        f->undo = CTL_UNDO_BYD_FAILED;
        (void)ctl_cut(snprintf(f->undo_txt, sizeof(f->undo_txt), "R\xc3\xbc" "cknahme fehlgeschlagen (%u Versuche): %s. Wird wiederholt.%s",
                 (unsigned)fs->restore_tries, fs->restore_err[0] ? fs->restore_err : "unbekannt",
                 fs->can_discard ? " Aufgeben ist m\xc3\xb6glich." : ""));
    } else if (fs->restore_needed) {
        f->undo = CTL_UNDO_BYD_DUE;
        (void)ctl_cut(snprintf(f->undo_txt, sizeof(f->undo_txt), "R\xc3\xbc" "cknahme f\xc3\xa4llig, noch nicht best\xc3\xa4tigt%s",
                 fs->ok ? "." : " \xe2\x80\x93 Fronius antwortet nicht."));
    } else if (nvs_store_degraded()) {
        f->undo = CTL_UNDO_STORE;
        (void)ctl_cut(snprintf(f->undo_txt, sizeof(f->undo_txt),
                 "Einstellungsspeicher nicht lesbar: ob am Fronius noch eigene Einstellungen stehen, ist unbekannt."));
    }
    free(t);
}
