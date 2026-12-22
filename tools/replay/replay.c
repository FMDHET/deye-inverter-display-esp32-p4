/* Replay of a recorded day with other settings -- on the computer, never on
 * the device.
 *
 * "What would a higher reserve have cost me yesterday?" The device records
 * every quarter hour (main/em_hist.h) and exports the record as CSV
 * (GET /api/em/hist.csv, main/deye_web.c). This program reads such a file,
 * takes one local day of it as "what really happened" -- prices, PV, house
 * load, the Deye's state of charge at midnight -- and lets the firmware's own
 * planner run over that day with one or two sets of settings. Every quarter
 * hour it plans anew from where the simulated battery stands, exactly as the
 * device does, carries out the first slot of that plan with the planner's own
 * battery and loss model (slot_step), and adds up grid energy and money.
 *
 * The planner is not copied: main/em_planner.c is #included below, the way
 * the host tests include it, so a change to the planner changes the replay
 * with it. Nothing in main/ had to change for this; the one IDF header
 * em_cfg.h wants is stood in for by shim/esp_err.h.
 *
 * What this cannot know (and says so in its output): the forecasts the device
 * had on that day are not in the export. The replay plans with the MEASURED
 * PV and house load as if they had been known in advance, and with the
 * recorded prices of the following days as if they had been forecast
 * exactly. Both variants get the same advantage, so their DIFFERENCE is the
 * useful number; neither is what the device would have achieved.
 *
 * Next to the variants stands what the device itself measured that day (the
 * line "Gerät"). Newer exports carry the grid energy by direction
 * (netz_bezug_wh, netz_einspeisung_wh): that is what is added up and priced,
 * so 2 kW in and then 2 kW out within a quarter hour is 0.25 kWh each way and
 * costs money. An older export only has the mean grid power, in which the two
 * cancel; mean x 15 min is then all there is, and the line says that it is an
 * approximation. The simulation works on quarter-hour means either way: it
 * stays a comparison of its own, never a recalculation of that line.
 *
 * Texts for the operator are German, like the device's pages. */

#include "em_planner.c"     /* the real planner, statics included (slot_step, ctx_init) */
#include "em_cfg.h"         /* the settings record, its defaults, the wear formula */
#include "em_savings.h"     /* from when the device takes a quarter hour as measured in full */

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#define DAY_MAX_SLOTS 104           /* 100 on the day summer time ends, and some room */
#define GRID_MAX      70000         /* two years of quarter hours: anything beyond is a broken file */
#define KW(w)         ((w) / 1000.0f)

/* ------------------------------ the record ------------------------------ */

/* The quantities the newer export gives a measuring time of their own
 * (messzeit_*_s), in this order. */
enum { Q_NETZ, Q_PV, Q_HAUS, Q_BAT, Q_N };

/* From this many of its 900 seconds on a quarter hour counts as measured in
 * full. The device's own limit for its savings table, so that both call the
 * same quarter hours incomplete. (A slot read through without a break says
 * 885 or 900: the times are kept in steps of 15 s.) */
#define COV_FULL_S    EM_SAV_COV_FULL_S

typedef struct {
    int64_t unix_s;
    int     off_min;                /* local minus UTC, minutes               */
    bool    row;                    /* the file has a line for it             */
    bool    rec;                    /* ... and the device had recorded it     */
    float   price, pv, haus, bat, netz, dsoc, bsoc;   /* ct, W, W, W, W, %, % */
    int8_t  plan;                   /* EM_ACT_*, -1 = none                    */
    int8_t  aktiv;                  /* plan_aktiv 0/1, -1 unknown             */
    int     cov;                    /* abdeckung_s: grid, PV and house measured
                                     * together, seconds; -1 unknown          */
    /* Newer exports only (NAN / -1 where the row has none): */
    float   imp_wh, exp_wh;         /* grid energy by direction, summed while
                                     * the grid was measured -- not the mean   */
    int     mz[Q_N];                /* messzeit_*_s: seconds each was measured */
} slot_t;

/* A quarter hour nothing is known about. */
static slot_t slot_blank(int64_t unix_s)
{
    return (slot_t){ .unix_s = unix_s, .plan = -1, .aktiv = -1, .cov = -1,
                     .price = NAN, .pv = NAN, .haus = NAN, .bat = NAN, .netz = NAN, .dsoc = NAN, .bsoc = NAN,
                     .imp_wh = NAN, .exp_wh = NAN, .mz = { -1, -1, -1, -1 } };
}

static slot_t *G;                   /* one entry per quarter hour, no holes   */
static int     N;
static int     D0, D1;              /* the day: [D0, D1)                      */
/* What the planner gets: price, PV and load per slot, kW. Inside the day
 * short gaps are closed (see close_gaps); outside it a gap stays NAN and ends
 * the horizon there, as it does on the device. */
static float  *P, *PV, *LD;

static void die(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("replay: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(2);
}

/* Days since 1970-01-01 of a civil date, and back (Howard Hinnant's
 * algorithms). Own code instead of mktime/localtime: the local time of every
 * row comes from the file's own UTC offset, never from the time zone of the
 * computer the replay happens to run on. */
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int yoe = (int)(y - era * 400);
    int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static void civil_from_days(int64_t z, int *y, int *m, int *d)
{
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    int doe = (int)(z - era * 146097);
    int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int mp  = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int)(yoe + era * 400) + (*m <= 2);
}

static int64_t floordiv(int64_t a, int64_t b) { return a / b - ((a % b) != 0 && ((a < 0) != (b < 0))); }

static int64_t local_s(const slot_t *s)   { return s->unix_s + (int64_t)s->off_min * 60; }
static int64_t local_day(const slot_t *s) { return floordiv(local_s(s), 86400); }
static int     local_min(const slot_t *s) { return (int)((local_s(s) - local_day(s) * 86400) / 60); }

static void day_str(int64_t day, char out[16])
{
    int y, m, d;
    civil_from_days(day, &y, &m, &d);
    snprintf(out, 16, "%04d-%02d-%02d", y, m, d);
}

/* "2026-12-20" -> day number; false when it is not a date. */
static bool parse_day(const char *s, int64_t *day)
{
    int y, m, d;
    char c;
    if (sscanf(s, "%d-%d-%d%c", &y, &m, &d, &c) != 3 || m < 1 || m > 12 || d < 1 || d > 31) return false;
    *day = days_from_civil(y, m, d);
    return true;
}

/* -------------------------------- the CSV -------------------------------- */

static char *trim(char *s)
{
    while (*s && isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    /* A spreadsheet that saved the file again may have quoted the fields. */
    if (e - s >= 2 && s[0] == '"' && e[-1] == '"') { e[-1] = 0; s++; }
    return s;
}

/* A number, NAN when the field is empty or not one ("empty = not recorded").
 * A decimal comma is taken where the comma is not the separator. */
static float num(const char *s, bool dec_comma)
{
    char b[48];
    size_t n = strlen(s);
    if (n == 0 || n >= sizeof(b)) return NAN;
    memcpy(b, s, n + 1);
    if (dec_comma) for (char *p = b; *p; p++) if (*p == ',') *p = '.';
    char *end;
    errno = 0;
    double v = strtod(b, &end);
    if (end == b || *trim(end) || errno || !isfinite(v)) return NAN;
    return (float)v;
}

/* Seconds of a quarter hour (0..900), -1 when the field is empty or holds no
 * such number. */
static int secs(const char *s, bool dec_comma)
{
    float v = num(s, dec_comma);
    if (!(v >= 0.0f)) return -1;
    return v > (float)EM_SLOT_S ? EM_SLOT_S : (int)lroundf(v);
}

static int split(char *line, char sep, char **f, int max)
{
    int n = 0;
    char *p = line;
    while (n < max) {
        f[n++] = p;
        char *q = strchr(p, sep);
        if (!q) break;
        *q = 0;
        p = q + 1;
    }
    for (int i = 0; i < n; i++) f[i] = trim(f[i]);
    return n;
}

enum { C_ZEIT, C_OFF, C_UNIX, C_REC, C_PREIS, C_PLAN, C_AKTIV, C_DSOC, C_BSOC, C_BAT, C_NETZ, C_PV, C_HAUS, C_COV,
       C_MZ_NETZ, C_MZ_PV, C_MZ_HAUS, C_MZ_BAT, C_IMP_WH, C_EXP_WH, C_N };
/* The export's column names; "ausgefuehrt" is what plan_aktiv was called up
 * to build 433. The last six came with build 439 (the second record per
 * quarter hour, main/em_hist.h): a file from before simply has no such
 * columns, a row from before leaves them empty. C_MZ_* in the order of Q_*. */
static const char *const COLNAME[C_N][2] = {
    { "zeit_lokal", NULL }, { "utc_offset", NULL }, { "unix", NULL }, { "aufgezeichnet", NULL },
    { "preis_ct", NULL }, { "plan", NULL }, { "plan_aktiv", "ausgefuehrt" }, { "deye_soc", NULL },
    { "byd_soc", NULL }, { "deye_akku_w", NULL }, { "netz_w", NULL }, { "pv_w", NULL }, { "haus_w", NULL },
    { "abdeckung_s", NULL },
    { "messzeit_netz_s", NULL }, { "messzeit_pv_s", NULL }, { "messzeit_haus_s", NULL },
    { "messzeit_deye_akku_s", NULL }, { "netz_bezug_wh", NULL }, { "netz_einspeisung_wh", NULL },
};
/* Does the file have the two energy columns at all? Tells "an older export"
 * from "newer export, older rows" in the note on the device's line. */
static bool s_wh_cols;

/* "+01:00" -> 60. */
static bool parse_off(const char *s, int *min)
{
    int h, m;
    char sign;
    if (sscanf(s, "%c%d:%d", &sign, &h, &m) != 3 || (sign != '+' && sign != '-')) return false;
    *min = (sign == '-' ? -1 : 1) * (h * 60 + m);
    return true;
}

/* "2026-12-20 13:15" as if it were UTC. */
static bool parse_local(const char *s, int64_t *t)
{
    int y, mo, d, h, mi;
    if (sscanf(s, "%d-%d-%d%*1[ T]%d:%d", &y, &mo, &d, &h, &mi) != 5) return false;
    *t = days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60;
    return true;
}

static void load_csv(const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp) die("kann %s nicht öffnen: %s", path, strerror(errno));

    /* The export has 27 columns and adds new ones only at the end; room for
     * more than twice that, and for lines far longer than it writes. */
    enum { MAX_FLD = 64 };
    char line[2048], *f[MAX_FLD];
    int  col[C_N];
    char sep = 0;
    bool dec_comma = false;
    slot_t *rows = NULL;
    int nrows = 0, cap = 0, lineno = 0, bad = 0;

    while (fgets(line, sizeof(line), fp)) {
        lineno++;
        char *l = line;
        if (lineno == 1 && !strncmp(l, "\xEF\xBB\xBF", 3)) l += 3;   /* BOM from a spreadsheet */
        l = trim(l);
        if (!*l || *l == '#') continue;                              /* notes in the test files */
        if (!sep) {
            /* The header decides the separator: the export writes commas, a
             * German spreadsheet saves semicolons and decimal commas. */
            sep = strchr(l, ';') ? ';' : strchr(l, '\t') ? '\t' : ',';
            dec_comma = sep != ',';
            int n = split(l, sep, f, MAX_FLD);
            for (int c = 0; c < C_N; c++) {
                col[c] = -1;
                for (int i = 0; i < n; i++) {
                    for (char *p = f[i]; *p; p++) *p = (char)tolower((unsigned char)*p);
                    if (!strcmp(f[i], COLNAME[c][0]) || (COLNAME[c][1] && !strcmp(f[i], COLNAME[c][1]))) col[c] = i;
                }
            }
            if (col[C_UNIX] < 0 && (col[C_ZEIT] < 0 || col[C_OFF] < 0))
                die("%s: weder die Spalte unix noch zeit_lokal + utc_offset gefunden -- ist das der Verlauf-Export (deye-verlauf.csv)?", path);
            static const int need[] = { C_PREIS, C_PV, C_HAUS };
            for (size_t k = 0; k < sizeof(need) / sizeof(need[0]); k++)
                if (col[need[k]] < 0) die("%s: Spalte %s fehlt", path, COLNAME[need[k]][0]);
            s_wh_cols = col[C_IMP_WH] >= 0 && col[C_EXP_WH] >= 0;
            continue;
        }
        int n = split(l, sep, f, MAX_FLD);
#define FLD(c) (col[c] >= 0 && col[c] < n ? f[col[c]] : "")
        slot_t s = slot_blank(0);
        s.row = true;
        int64_t loc = 0;
        bool have_loc = parse_local(FLD(C_ZEIT), &loc);
        bool have_off = parse_off(FLD(C_OFF), &s.off_min);
        float u = num(FLD(C_UNIX), false);
        if (isfinite(u) && *FLD(C_UNIX)) {
            s.unix_s = strtoll(FLD(C_UNIX), NULL, 10);
            if (have_loc) s.off_min = (int)((loc - s.unix_s) / 60);      /* the row's own local time */
            else if (!have_off) s.off_min = 0;
        } else if (have_loc && have_off) {
            s.unix_s = loc - (int64_t)s.off_min * 60;
        } else { bad++; continue; }
        if (s.unix_s % EM_SLOT_S) { bad++; continue; }                   /* not a quarter hour */

        const char *r = FLD(C_REC);
        s.rec   = col[C_REC] < 0 ? true : (*r && atoi(r) != 0);
        s.price = num(FLD(C_PREIS), dec_comma);
        s.pv    = num(FLD(C_PV), dec_comma);
        s.haus  = num(FLD(C_HAUS), dec_comma);
        s.bat   = num(FLD(C_BAT), dec_comma);
        s.netz  = num(FLD(C_NETZ), dec_comma);
        s.dsoc  = num(FLD(C_DSOC), dec_comma);
        s.bsoc  = num(FLD(C_BSOC), dec_comma);
        const char *p = FLD(C_PLAN);
        s.plan  = !strcmp(p, "normal") ? EM_ACT_NORMAL : !strcmp(p, "halten") ? EM_ACT_HOLD
                : !strcmp(p, "laden") ? EM_ACT_CHARGE : -1;
        if (*FLD(C_AKTIV)) s.aktiv = atoi(FLD(C_AKTIV)) != 0;
        s.cov = secs(FLD(C_COV), dec_comma);
        for (int q = 0; q < Q_N; q++) s.mz[q] = secs(FLD(C_MZ_NETZ + q), dec_comma);
        /* Energy is never negative; whatever else stands there is no value. */
        s.imp_wh = num(FLD(C_IMP_WH), dec_comma);
        s.exp_wh = num(FLD(C_EXP_WH), dec_comma);
        if (!(s.imp_wh >= 0.0f)) s.imp_wh = NAN;
        if (!(s.exp_wh >= 0.0f)) s.exp_wh = NAN;
        if (!s.rec) {
            /* "aufgezeichnet = 0": whatever the line still holds is not data. */
            slot_t b = slot_blank(s.unix_s);
            b.off_min = s.off_min;
            b.row = true;
            s = b;
        }
#undef FLD
        if (nrows == cap) {
            cap = cap ? cap * 2 : 1024;
            rows = realloc(rows, (size_t)cap * sizeof(*rows));
            if (!rows) die("kein Speicher");
        }
        rows[nrows++] = s;
    }
    fclose(fp);
    if (!sep)   die("%s ist leer", path);
    if (!nrows) die("%s: keine Datenzeile%s", path, bad ? " (Zeitangaben nicht lesbar)" : "");
    if (bad) fprintf(stderr, "replay: %d Zeile(n) ohne lesbare Viertelstunde übergangen\n", bad);

    /* Onto a grid without holes, whatever order the lines came in. Of a
     * quarter hour that is there twice the later line counts. */
    int64_t lo = rows[0].unix_s, hi = rows[0].unix_s;
    for (int i = 1; i < nrows; i++) {
        if (rows[i].unix_s < lo) lo = rows[i].unix_s;
        if (rows[i].unix_s > hi) hi = rows[i].unix_s;
    }
    int64_t span = (hi - lo) / EM_SLOT_S + 1;
    if (span > GRID_MAX) die("%s: die Zeitangaben überspannen mehr als zwei Jahre -- Datei beschädigt?", path);
    N = (int)span;
    G = calloc((size_t)N, sizeof(*G));
    if (!G) die("kein Speicher");
    for (int i = 0; i < N; i++) G[i] = slot_blank(lo + (int64_t)i * EM_SLOT_S);
    for (int i = 0; i < nrows; i++) G[(rows[i].unix_s - lo) / EM_SLOT_S] = rows[i];
    /* A quarter hour without a line keeps the UTC offset of the one before. */
    int off = rows[0].off_min;
    for (int i = 0; i < N; i++) { if (G[i].row) off = G[i].off_min; else G[i].off_min = off; }
    free(rows);
}

/* ------------------------------- settings ------------------------------- */

typedef struct {
    char     name[8];
    em_cfg_t cfg;               /* the device's record: only the planner's fields are used */
    bool     plan;              /* mode: automatik (plan acted on) / aus (self-consumption only) */
    float    dis_kw_max;        /* the firmware gives the planner a fixed 10 kW */
    float    pv_conf;           /* ... and 0.8 of the PV forecast               */
    float    ld[3], lc[3];      /* measured loss model; all 0 = the planner's defaults */
    float    idle_kw;           /* measured idle draw; 0 = the planner's default */
    bool     have_kwh;
} var_t;

static void var_defaults(var_t *v, const char *name)
{
    memset(v, 0, sizeof(*v));
    snprintf(v->name, sizeof(v->name), "%s", name);
    /* What the device uses for a record that never set them (em_cfg.h). */
    v->cfg.charge_kw     = EM_DEF_CHARGE_KW;
    v->cfg.min_spread_ct = EM_DEF_MIN_SPREAD;
    v->cfg.cycle_cost_ct = EM_DEF_CYCLE_COST;
    v->cfg.soc_min_pct   = EM_DEF_SOC_MIN;
    v->cfg.soc_max_pct   = EM_DEF_SOC_MAX;
    v->cfg.fc_margin_ct  = EM_DEF_FC_MARGIN;
    v->plan       = true;
    v->dis_kw_max = 10.0f;      /* energy_mgr.c, build_deye() */
    v->pv_conf    = 0.8f;
}

/* One "key = value". The keys are the fields of em_cfg_t the planner reads,
 * each with a German alias; false = unknown key or bad value. */
static bool var_set(var_t *v, const char *key, const char *val)
{
    static const struct { const char *k, *alias; int id; float lo, hi; } K[] = {
        { "deye_kwh",      "kapazitaet_kwh",        0, 0.1f, 1000 },
        { "charge_kw",     "ladeleistung_kw",       1, 0.1f, 100 },
        { "min_spread_ct", "spanne_ct",             2, 0, 100 },
        { "cycle_cost_ct", "verschleiss_ct",        3, 0, 100 },
        { "soc_min_pct",   "reserve_pct",           4, 0, 100 },
        { "soc_max_pct",   "max_soc_pct",           5, 0, 100 },
        { "feedin_ct",     "einspeisung_ct",        6, -100, 100 },
        { "feedin_neg0",   "einspeisung_neg0",      7, 0, 1 },
        { "fc_margin_ct",  "prognose_aufschlag_ct", 8, 0, 255 },
        { "max_chg_ct",    "preisdeckel_ct",        9, 0, 1000 },
        { "inv_eur",       "akkupreis_eur",        10, 0, 1e6f },
        { "cycles",        "zyklen",               11, 0, 65535 },
        { "dis_kw_max",    "entladeleistung_kw",   12, 0, 100 },
        { "pv_confidence", "pv_vertrauen",         13, 0.01f, 1 },
        { "loss_dis_a",    "verlust_entladen_a",   14, 0, 10 },
        { "loss_dis_b",    "verlust_entladen_b",   15, 0, 10 },
        { "loss_dis_c",    "verlust_entladen_c",   16, 0, 10 },
        { "loss_chg_a",    "verlust_laden_a",      17, 0, 10 },
        { "loss_chg_b",    "verlust_laden_b",      18, 0, 10 },
        { "loss_chg_c",    "verlust_laden_c",      19, 0, 10 },
        { "idle_kw",       "leerlauf_kw",          20, 0, 10 },
    };
    if (!strcmp(key, "mode") || !strcmp(key, "betriebsart")) {
        if (!strcmp(val, "automatik") || !strcmp(val, "2")) { v->plan = true; return true; }
        /* "nur_planen" shows a plan and acts on nothing: for the meter the same as off. */
        if (!strcmp(val, "aus") || !strcmp(val, "nur_planen") || !strcmp(val, "0") || !strcmp(val, "1")) { v->plan = false; return true; }
        return false;
    }
    for (size_t i = 0; i < sizeof(K) / sizeof(K[0]); i++) {
        if (strcmp(key, K[i].k) && strcmp(key, K[i].alias)) continue;
        float x = num(val, true);
        if (!isfinite(x) || x < K[i].lo || x > K[i].hi) return false;
        em_cfg_t *c = &v->cfg;
        switch (K[i].id) {
        case 0:  c->deye_kwh = x; v->have_kwh = true; break;
        case 1:  c->charge_kw = x; break;
        case 2:  c->min_spread_ct = x; break;
        case 3:  c->cycle_cost_ct = x; break;
        case 4:  c->soc_min_pct = (uint8_t)lroundf(x); break;
        case 5:  c->soc_max_pct = (uint8_t)lroundf(x); break;
        case 6:  c->feedin_ct = x; break;
        case 7:  c->feedin_neg0 = x != 0; break;
        case 8:  c->fc_margin_ct = (uint8_t)lroundf(x); break;
        case 9:  c->max_chg_ct = x; break;
        case 10: c->inv_eur[EM_THR_DEYE] = x; break;
        case 11: c->cycles[EM_THR_DEYE] = (uint16_t)lroundf(x); break;
        case 12: v->dis_kw_max = x; break;
        case 13: v->pv_conf = x; break;
        case 14: case 15: case 16: v->ld[K[i].id - 14] = x; break;
        case 17: case 18: case 19: v->lc[K[i].id - 17] = x; break;
        case 20: v->idle_kw = x; break;
        }
        return true;
    }
    return false;
}

/* "key=value" from the command line, or a file of such lines (# and ; start
 * a comment, [sections] are ignored). */
static void var_apply(var_t *v, const char *arg)
{
    char b[256];
    const char *eq = strchr(arg, '=');
    if (eq) {
        snprintf(b, sizeof(b), "%s", arg);
        b[eq - arg < (long)sizeof(b) ? eq - arg : 0] = 0;
        char *k = trim(b), *val = trim(b + (eq - arg) + 1);
        if (!var_set(v, k, val)) die("Einstellung nicht verstanden: %s (siehe README.md)", arg);
        return;
    }
    FILE *fp = fopen(arg, "r");
    if (!fp) die("kann die Einstellungsdatei %s nicht öffnen: %s", arg, strerror(errno));
    int ln = 0;
    while (fgets(b, sizeof(b), fp)) {
        ln++;
        char *c = strpbrk(b, "#;");
        if (c) *c = 0;
        char *l = trim(b);
        if (!*l || *l == '[') continue;
        char *e = strchr(l, '=');
        if (!e) die("%s Zeile %d: kein '='", arg, ln);
        *e = 0;
        if (!var_set(v, trim(l), trim(e + 1))) die("%s Zeile %d: Einstellung nicht verstanden: %s", arg, ln, trim(l));
    }
    fclose(fp);
}

/* ----------------------------- the simulation ---------------------------- */

typedef struct {
    double  imp_kwh, exp_kwh;       /* grid, AC                               */
    double  cost_ct, rev_ct;        /* paid for the import, earned by the export */
    double  wear_ct;                /* battery wear as the planner counts it  */
    double  gchg_kwh;               /* taken from the grid for the battery, AC */
    int     n_chg, n_hold;
    float   chg_price_max;          /* dearest quarter hour it charged in, NAN = never */
    float   soc_end, soc_min, e_end;
    int     budget_hits, no_plan;
    uint8_t act[DAY_MAX_SLOTS];
    float   soc[DAY_MAX_SLOTS];
} res_t;

static int  opt_horizon = 192;      /* slots the plan may look ahead           */
static bool opt_all_real;           /* every price counts as known, none as forecast */
static float opt_start_soc = NAN;

static em_plan_in_t   s_in, s_real;
static em_plan_t      s_out;
static em_plan_work_t s_work;

/* The planner's input at slot i with the battery at soc -- what
 * energy_mgr.c's build_common()/build_deye() assemble on the device, from the
 * record instead of the feeds. */
static void build_in(const var_t *v, int i, float soc, em_plan_in_t *in)
{
    memset(in, 0, sizeof(*in));
    for (int k = 0; k < EM_MAX_SLOTS; k++) in->price_ct[k] = in->pv_kw[k] = in->load_kw[k] = NAN;
    int n = 0;
    while (n < opt_horizon && n < EM_MAX_SLOTS && i + n < N &&
           isfinite(P[i + n]) && isfinite(PV[i + n]) && isfinite(LD[i + n])) {
        in->price_ct[n] = P[i + n];
        in->pv_kw[n]    = PV[i + n];
        in->load_kw[n]  = LD[i + n];
        n++;
    }
    in->t0 = G[i].unix_s;
    in->n  = (uint16_t)n;
    /* Which prices were real at that moment: the day-ahead auction is
     * published around 13:00, so before it the prices are known to midnight,
     * after it to the end of the next day. Everything later was a forecast
     * then and has to earn fc_margin_ct more -- as on the device. */
    if (!opt_all_real) {
        int64_t last = local_day(&G[i]) + (local_min(&G[i]) >= 13 * 60 ? 1 : 0);
        int k = 0;
        while (k < n && local_day(&G[i + k]) <= last) k++;
        in->fc_from = k >= n ? 0 : (uint16_t)(k < 1 ? 1 : k);
    }
    const em_cfg_t *c = &v->cfg;
    in->soc_pct       = soc;
    in->cap_kwh       = c->deye_kwh;
    in->soc_min_pct   = c->soc_min_pct;
    in->soc_max_pct   = c->soc_max_pct;
    in->charge_kw     = c->charge_kw;
    in->dis_kw_max    = v->dis_kw_max;
    in->min_spread_ct = c->min_spread_ct;
    in->cycle_cost_ct = em_cfg_deye_wear_ct(c);
    in->feedin_ct     = c->feedin_ct;
    in->feedin_neg0   = c->feedin_neg0;
    in->pv_confidence = v->pv_conf;
    in->fc_margin_ct  = c->fc_margin_ct;
    in->max_chg_ct    = c->max_chg_ct;
    in->idle_kw       = v->idle_kw;
    memcpy(in->loss_dis, v->ld, sizeof(v->ld));
    memcpy(in->loss_chg, v->lc, sizeof(v->lc));
}

static float start_soc(void)
{
    if (isfinite(opt_start_soc)) return opt_start_soc;
    /* The record holds the SoC at the END of a quarter hour: the day starts
     * with the one before midnight, else with the first one known. */
    if (D0 > 0 && isfinite(G[D0 - 1].dsoc)) return G[D0 - 1].dsoc;
    for (int i = D0; i < D1; i++) if (isfinite(G[i].dsoc)) return G[i].dsoc;
    return NAN;
}

/* The day for one set of settings. plan = false: the battery in plain
 * self-consumption, whatever the settings' mode says (the comparison line). */
static void simulate(const var_t *v, bool plan, float soc0, res_t *r)
{
    memset(r, 0, sizeof(*r));
    r->chg_price_max = NAN;
    float cap = v->cfg.deye_kwh;
    if (soc0 < 0.0f) soc0 = 0.0f;
    if (soc0 > 100.0f) soc0 = 100.0f;
    float e = cap * soc0 / 100.0f;
    r->soc_min = soc0;

    for (int i = D0; i < D1; i++) {
        float soc = e * 100.0f / cap;
        uint8_t act = EM_ACT_NORMAL;
        float   g   = 0.0f;
        build_in(v, i, soc, &s_in);
        if (plan) {
            /* Fewer than four quarter hours of data ahead: the device plans
             * nothing then either (energy_mgr.c). */
            if (s_in.n >= 4) {
                memset(&s_work, 0, sizeof(s_work));
                em_plan_compute(&s_in, &s_out, &s_work);
                act = s_out.s[0].act;
                g   = s_out.s[0].charge_kw;
                if (s_work.budget_hit) r->budget_hits++;
            } else {
                r->no_plan++;
            }
        }
        /* Carry the slot out against what was measured: the same model, the
         * PV at its full value (the plan discounted it by pv_confidence). */
        s_real = s_in;
        s_real.pv_confidence = 1.0f;
        if (s_real.n == 0) s_real.n = 1;        /* never: the day's slots are complete */
        ctx_t c;
        ctx_init(&c, &s_real, s_real.n, &s_work);
        step_t st;
        float e1 = slot_step(&c, &s_real, 0, e, act, g, &st);

        double kwh = (double)st.grid * DT_H;
        double money = st.grid > 0.0f ? (double)st.grid * P[i] * DT_H
                     : (double)st.grid * ((c.feedin_neg0 && P[i] < 0.0f) ? 0.0f : c.feedin) * DT_H;
        if (st.grid > 0.0f) { r->imp_kwh += kwh;  r->cost_ct += money; }
        else                { r->exp_kwh -= kwh;  r->rev_ct  -= money; }
        r->wear_ct += (double)st.cost - money;  /* slot_step's cost = grid money + wear */
        if (act == EM_ACT_CHARGE) {
            r->n_chg++;
            r->gchg_kwh += (double)st.g_used * DT_H;
            if (!(r->chg_price_max >= P[i])) r->chg_price_max = P[i];
        } else if (act == EM_ACT_HOLD) {
            r->n_hold++;
        }
        e = e1;
        float s1 = e * 100.0f / cap;
        if (s1 < r->soc_min) r->soc_min = s1;
        r->act[i - D0] = act;
        r->soc[i - D0] = s1;
    }
    r->e_end   = e;
    r->soc_end = e * 100.0f / cap;
}

/* -------------------------- what the device did -------------------------- */

typedef struct {
    /* The grid and what it cost. In the sums are the quarter hours that have
     * a price and a grid value -- the rule of the device's own savings table
     * (main/em_savings.c), so the two can be laid side by side. */
    int    n_netz;                  /* quarter hours in the sums              */
    int    n_wh;                    /* ... from the two Wh columns: measured  */
    int    n_approx;                /* ... from the mean power: approximated  */
    int    n_nogrid, n_noprice;     /* recorded but left out: no grid value / no price */
    double imp_kwh, exp_kwh, cost_ct, rev_ct;
    /* Of those in the sums, the ones whose grid was read for less than
     * COV_FULL_S: */
    int    n_short_wh;              /* Wh ones: only the measured time is in  */
    int    miss_s;                  /* ... and the seconds they lack together */
    int    n_short_approx;          /* approximated ones: their mean is taken
                                     * for the whole quarter hour             */
    /* The Wh quarter hours once more, from their mean power: what the
     * approximation says where the truth is known (cost minus revenue). */
    int    n_cmp;
    double cmp_wh_ct, cmp_mean_ct;
    double pv_kwh, haus_kwh, chg_kwh, dis_kwh;   /* from the mean powers      */
    double rest_kwh_pos, rest_kwh_neg;   /* house - PV - Deye - grid: the BYD and whatever else */
    int    n_rest;
    float  dsoc0, dsoc1, dsoc_min, bsoc0, bsoc1;
    int    n_chg, n_hold, n_aktiv, n_plan_known;
} ist_t;

/* The energy a mean power stands for: over the time it was measured where
 * the file says so (messzeit_*_s), over the whole quarter hour otherwise. */
static double mean_kwh(const slot_t *s, int q, float w)
{
    int sec = s->mz[q] >= 0 ? s->mz[q] : EM_SLOT_S;
    return (double)w / 1000.0 * sec / 3600.0;
}

static void actual(const var_t *v, ist_t *a)
{
    memset(a, 0, sizeof(*a));
    a->dsoc0 = D0 > 0 ? G[D0 - 1].dsoc : NAN;
    a->bsoc0 = D0 > 0 ? G[D0 - 1].bsoc : NAN;
    a->dsoc1 = a->bsoc1 = a->dsoc_min = NAN;
    for (int i = D0; i < D1; i++) {
        const slot_t *s = &G[i];
        if (isfinite(s->dsoc)) {
            if (!isfinite(a->dsoc0)) a->dsoc0 = s->dsoc;
            a->dsoc1 = s->dsoc;
            if (!(a->dsoc_min <= s->dsoc)) a->dsoc_min = s->dsoc;
        }
        if (isfinite(s->bsoc)) { if (!isfinite(a->bsoc0)) a->bsoc0 = s->bsoc; a->bsoc1 = s->bsoc; }
        /* The grid. Import and export apart where the file has them: the
         * device summed both tick by tick while the grid was read, so what
         * went in and came back within the quarter hour is all there, and
         * nothing is made up for seconds nobody measured. Otherwise the mean
         * power for a quarter of an hour, in which the two cancel -- 7.5 min
         * of 2 kW each way is a mean of 0 W, and was 0.25 kWh bought and
         * 0.25 kWh sold. */
        bool wh = isfinite(s->imp_wh) && isfinite(s->exp_wh), mean = isfinite(s->netz);
        if (!wh && !mean) {
            a->n_nogrid += s->rec;
        } else if (!isfinite(s->price)) {
            a->n_noprice++;                 /* no price, no cost: left out, as on the device */
        } else {
            double fi = (v->cfg.feedin_neg0 && s->price < 0.0f) ? 0.0 : v->cfg.feedin_ct;
            double m_imp = 0.0, m_exp = 0.0;
            if (mean) {
                double kwh = s->netz / 1000.0 * DT_H;
                if (kwh > 0) m_imp = kwh; else if (kwh < 0) m_exp = -kwh;
            }
            double imp = wh ? s->imp_wh / 1000.0 : m_imp, ex = wh ? s->exp_wh / 1000.0 : m_exp;
            a->n_netz++;
            a->imp_kwh += imp;  a->cost_ct += imp * s->price;
            a->exp_kwh += ex;   a->rev_ct  += ex * fi;
            if (wh) {
                a->n_wh++;
                if (s->mz[Q_NETZ] >= 0 && s->mz[Q_NETZ] < COV_FULL_S) {
                    a->n_short_wh++;
                    a->miss_s += EM_SLOT_S - s->mz[Q_NETZ];
                }
                if (mean) {
                    a->n_cmp++;
                    a->cmp_wh_ct   += imp * s->price - ex * fi;
                    a->cmp_mean_ct += m_imp * s->price - m_exp * fi;
                }
            } else {
                a->n_approx++;
                /* Older rows only know how long grid, PV and house were read
                 * together -- never longer than the grid alone. */
                int sec = s->mz[Q_NETZ] >= 0 ? s->mz[Q_NETZ] : s->cov;
                if (sec >= 0 && sec < COV_FULL_S) a->n_short_approx++;
            }
        }
        if (isfinite(s->pv) && s->pv > 0.0f)     a->pv_kwh   += mean_kwh(s, Q_PV, s->pv);
        if (isfinite(s->haus) && s->haus > 0.0f) a->haus_kwh += mean_kwh(s, Q_HAUS, s->haus);
        if (isfinite(s->bat)) {
            if (s->bat > 0.0f) a->dis_kwh += mean_kwh(s, Q_BAT, s->bat);
            else               a->chg_kwh -= mean_kwh(s, Q_BAT, s->bat);
        }
        if (isfinite(s->haus) && isfinite(s->pv) && isfinite(s->bat) && isfinite(s->netz)) {
            double rest = (s->haus - s->pv - s->bat - s->netz) / 1000.0 * DT_H;
            a->n_rest++;
            if (rest > 0) a->rest_kwh_pos += rest; else a->rest_kwh_neg -= rest;
        }
        if (s->plan >= 0) {
            a->n_plan_known++;
            if (s->aktiv == 1) {
                a->n_aktiv++;
                if (s->plan == EM_ACT_CHARGE) a->n_chg++;
                if (s->plan == EM_ACT_HOLD)   a->n_hold++;
            }
        }
    }
}

/* How well the day's mean powers are founded. A mean says nothing about the
 * seconds nobody measured, and the replay takes every mean for its whole
 * quarter hour. The newer export tells how long each quantity was read
 * (messzeit_*_s), older rows only how long grid, PV and house were read
 * together (abdeckung_s), the oldest nothing at all. */
typedef struct {
    int n_short;            /* quarter hours with a value read for less than COV_FULL_S */
    int q_short[Q_N];       /* ... by quantity, where the row has messzeit_*_s  */
    int n_short_joint;      /* ... of n_short: older rows, judged by abdeckung_s */
    int n_unknown;          /* recorded, but no measuring time kept            */
} qual_t;

static void quality(qual_t *q)
{
    memset(q, 0, sizeof(*q));
    for (int i = D0; i < D1; i++) {
        const slot_t *s = &G[i];
        if (!s->rec) continue;
        const float val[Q_N] = { [Q_NETZ] = s->netz, [Q_PV] = s->pv, [Q_HAUS] = s->haus, [Q_BAT] = s->bat };
        bool own = false, shrt = false;
        for (int k = 0; k < Q_N; k++) {
            if (s->mz[k] < 0) continue;
            own = true;
            /* Not read at all leaves no value: that is a gap (prepare_series),
             * not a short measurement. */
            if (isfinite(val[k]) && s->mz[k] < COV_FULL_S) { q->q_short[k]++; shrt = true; }
        }
        if (own) {
            q->n_short += shrt;
        } else if (s->cov < 0) {
            q->n_unknown++;
        } else if (s->cov < COV_FULL_S && (isfinite(s->netz) || isfinite(s->pv) || isfinite(s->haus))) {
            q->n_short++;
            q->n_short_joint++;
        }
    }
}

/* --------------------------------- gaps ---------------------------------- */

/* Price, PV and load for the planner. Inside the day a missing value takes
 * the last one known (the next one at the day's start); returns how many
 * quarter hours of the day needed that. A day with long gaps is not one to
 * draw conclusions from -- main() refuses it. */
static int prepare_series(bool use_rest, int *rest_slots)
{
    P  = malloc((size_t)N * sizeof(float));
    PV = malloc((size_t)N * sizeof(float));
    LD = malloc((size_t)N * sizeof(float));
    if (!P || !PV || !LD) die("kein Speicher");
    *rest_slots = 0;
    for (int i = 0; i < N; i++) {
        const slot_t *s = &G[i];
        P[i]  = s->price;
        PV[i] = isfinite(s->pv)   ? KW(s->pv < 0.0f ? 0.0f : s->pv) : NAN;
        LD[i] = isfinite(s->haus) ? KW(s->haus < 0.0f ? 0.0f : s->haus) : NAN;
        /* Whatever else fed the house or drew from it -- the BYD at the
         * Fronius above all -- is taken as it was measured: the house minus
         * that rest is what the Deye and the grid had to cover together,
         * PV + Deye battery + grid. Only where all four were measured. */
        if (use_rest && isfinite(s->pv) && isfinite(s->haus) && isfinite(s->bat) && isfinite(s->netz)) {
            float load = KW(s->pv + s->bat + s->netz);       /* = house - rest */
            if (fabsf(load - LD[i]) > 0.0005f && i >= D0 && i < D1) (*rest_slots)++;
            if (load < 0.0f) { PV[i] = PV[i] - load; load = 0.0f; }   /* the rest fed more than the house took */
            LD[i] = load;
        }
    }
    int filled = 0;
    float *ser[3] = { P, PV, LD };
    for (int i = D0; i < D1; i++) {
        bool f = false;
        for (int k = 0; k < 3; k++) {
            if (isfinite(ser[k][i])) continue;
            f = true;
            int j = i - 1;
            if (j < D0) { j = i + 1; while (j < D1 && !isfinite(ser[k][j])) j++; }
            if (j >= D0 && j < D1) ser[k][i] = ser[k][j];
        }
        filled += f;
    }
    return filled;
}

/* -------------------------------- output --------------------------------- */

/* Cents as euros for "%.2f". Rounded here, to whole cents and half a cent
 * away from zero: 7.5 ct is 0.075 EUR, which no double holds exactly, and
 * printf would make 0.07 or 0.08 of it depending on the C library. Never
 * minus zero, so nothing prints as "-0.00". */
static double eur(double ct)
{
    double e = round(ct) / 100.0;
    return e == 0.0 ? 0.0 : e;
}

/* "1 Viertelstunde", "3 Viertelstunden". */
static const char *vs(int n) { return n == 1 ? "Viertelstunde" : "Viertelstunden"; }

static void print_var(const char *title, const res_t *r)
{
    printf("  %-34s %8.2f kWh Bezug  %7.2f kWh Einspeisung  %7.2f EUR Kosten  %6.2f EUR Erlös  = %7.2f EUR\n",
           title, r->imp_kwh, r->exp_kwh, eur(r->cost_ct), eur(r->rev_ct), eur(r->cost_ct - r->rev_ct));
}

static void print_detail(const res_t *r)
{
    printf("      Akku am Tagesende %.1f %%, tiefster Stand %.1f %%; aus dem Netz geladen %.2f kWh in %d %s",
           r->soc_end, r->soc_min, r->gchg_kwh, r->n_chg, vs(r->n_chg));
    if (isfinite(r->chg_price_max)) printf(" (teuerste: %.2f ct)", r->chg_price_max);
    printf("; gehalten %d; Verschleiß (kalkulatorisch) %.2f EUR\n", r->n_hold, eur(r->wear_ct));
    if (r->budget_hits)
        printf("      Hinweis: %d Pläne stießen an das Rechenbudget des Planers (wie auf dem Gerät: gültig, nur weniger fein).\n", r->budget_hits);
    if (r->no_plan)
        printf("      Hinweis: %d %s ohne Plan, weil die Datei danach endet (weniger als 1 h Vorschau).\n", r->no_plan, vs(r->no_plan));
}

static void zahlen_var(const char *p, const res_t *r)
{
    printf("%s.bezug_kwh=%.2f\n%s.einspeisung_kwh=%.2f\n%s.kosten_eur=%.2f\n%s.erloes_eur=%.2f\n",
           p, r->imp_kwh, p, r->exp_kwh, p, eur(r->cost_ct), p, eur(r->rev_ct));
    printf("%s.netzladung_kwh=%.2f\n%s.laden_slots=%d\n%s.halten_slots=%d\n", p, r->gchg_kwh, p, r->n_chg, p, r->n_hold);
    if (isfinite(r->chg_price_max)) printf("%s.laden_preis_max_ct=%.2f\n", p, r->chg_price_max);
    printf("%s.soc_ende=%.1f\n%s.soc_min=%.1f\n", p, r->soc_end, p, r->soc_min);
}

/* A difference that is nothing at the decimals shown must not print as
 * "-0.00" or "-0.0". */
static double z2(double x) { return fabs(x) < 0.005 ? 0.0 : x; }
static double z1(double x) { return fabs(x) < 0.05 ? 0.0 : x; }

/* The device's line as key=value. Money in cents as well: a quarter hour of
 * back and forth is a matter of single cents, which two decimals of a euro
 * cannot show (7.5 ct prints as 0.07 EUR). */
static void zahlen_ist(const ist_t *a)
{
    if (!a->n_netz) return;
    printf("ist.viertelstunden=%d\nist.bezug_kwh=%.2f\nist.einspeisung_kwh=%.2f\nist.kosten_eur=%.2f\nist.erloes_eur=%.2f\n",
           a->n_netz, a->imp_kwh, a->exp_kwh, eur(a->cost_ct), eur(a->rev_ct));
    printf("ist.kosten_ct=%.2f\nist.erloes_ct=%.2f\nist.saldo_ct=%.2f\n",
           a->cost_ct, a->rev_ct, z2(a->cost_ct - a->rev_ct));
    printf("ist.naeherung=%d\nist.messzeit_kurz=%d\n", a->n_approx, a->n_short_wh + a->n_short_approx);
    if (a->n_cmp) printf("ist.mittelwert_abweichung_ct=%.2f\n", z2(a->cmp_mean_ct - a->cmp_wh_ct));
    if (isfinite(a->dsoc1)) printf("ist.soc_ende=%.1f\n", a->dsoc1);
    if (a->n_rest) printf("ist.rest_kwh=%.2f\n", a->rest_kwh_pos - a->rest_kwh_neg);
}

/* The device's line for a reader. It says of itself whether it is measured
 * (import and export counted apart) or an approximation from mean powers,
 * and which quarter hours are not measured in full. */
static void print_ist(const ist_t *a, float feedin_ct, int nday, int norec)
{
    printf("\nWas das Gerät an dem Tag tat (aus der Datei)\n");
    if (!a->n_netz) {
        printf("  Keine Netzwerte aufgezeichnet.\n");
    } else {
        printf("  Netzbezug %.2f kWh, Einspeisung %.2f kWh, Kosten %.2f EUR, Erlös %.2f EUR (%.2f ct/kWh aus A) = %.2f EUR%s\n",
               a->imp_kwh, a->exp_kwh, eur(a->cost_ct), eur(a->rev_ct), feedin_ct, z2(eur(a->cost_ct - a->rev_ct)),
               a->n_approx ? "   << NÄHERUNG" : "");
        if (a->n_netz < nday)
            printf("  Gezählt sind %d von %d Viertelstunden (%d nicht aufgezeichnet, %d ohne Netzwert, %d ohne Preis).\n",
                   a->n_netz, nday, norec, a->n_nogrid, a->n_noprice);
        if (!a->n_approx)
            printf("  Gemessen: Bezug und Einspeisung sind in jeder dieser Viertelstunden getrennt gezählt (Spalten\n"
                   "  netz_bezug_wh und netz_einspeisung_wh) -- was hin- und zurückfloss, steht beides darin.\n");
        else
            printf("  NÄHERUNG: In %d von %d Viertelstunden stehen Bezug und Einspeisung nicht getrennt in der Datei\n"
                   "  (%s).\n"
                   "  Dort gilt die mittlere Netzleistung x 15 min. Was in einer Viertelstunde sowohl bezogen als auch eingespeist\n"
                   "  wurde, hebt sich darin auf und fehlt in beiden Summen; die wahren Kosten waren dann höher als hier\n"
                   "  (solange der Bezugspreis über der Vergütung liegt).\n",
                   a->n_approx, a->n_netz,
                   s_wh_cols ? "netz_bezug_wh und netz_einspeisung_wh sind dort leer, etwa bei Einträgen von vor Build 439"
                             : "älterer Export: die Spalten netz_bezug_wh und netz_einspeisung_wh fehlen");
        if (a->n_short_wh)
            printf("  Unvollständig gemessen: In %d %s wurde das Netz weniger als %d von 900 s gelesen (zusammen\n"
                   "  fehlen %d min). Gezählt ist dort, was gemessen wurde; hochgerechnet ist nichts.\n",
                   a->n_short_wh, vs(a->n_short_wh), COV_FULL_S, (a->miss_s + 30) / 60);
        if (a->n_short_approx)
            printf("  Unvollständig gemessen: %d der genäherten Viertelstunden (unter %d von 900 s). Der Mittelwert ist\n"
                   "  dort trotzdem für die ganze Viertelstunde angesetzt.\n", a->n_short_approx, COV_FULL_S);
        if (a->n_cmp)
            printf("  Zum Vergleich: Aus der mittleren Netzleistung gerechnet (so bei älteren Exporten) ergäben sich für die\n"
                   "  getrennt gezählten Viertelstunden (%d) Kosten abzüglich Erlös von %.1f ct statt %.1f ct.\n",
                   a->n_cmp, z1(a->cmp_mean_ct), z1(a->cmp_wh_ct));
        printf("  Aus den Mittelwerten: PV %.2f kWh, Haus %.2f kWh, Deye geladen %.2f / entladen %.2f kWh\n",
               a->pv_kwh, a->haus_kwh, a->chg_kwh, a->dis_kwh);
    }
    if (isfinite(a->dsoc1)) printf("  Deye-Akku %.1f %% -> %.1f %%, tiefster Stand %.1f %%", a->dsoc0, a->dsoc1, a->dsoc_min);
    if (isfinite(a->bsoc1)) printf("%sBYD %.1f %% -> %.1f %%", isfinite(a->dsoc1) ? "; " : "  ", a->bsoc0, a->bsoc1);
    if (isfinite(a->dsoc1) || isfinite(a->bsoc1)) printf("\n");
    if (a->n_plan_known)
        printf("  Plan aktiv in %d %s, davon Laden %d, Halten %d\n", a->n_aktiv, vs(a->n_aktiv), a->n_chg, a->n_hold);
    if (a->n_rest)
        printf("  Weder PV noch Deye noch Netz (BYD, Messfehler): %.2f kWh ins Haus, %.2f kWh heraus\n",
               a->rest_kwh_pos, a->rest_kwh_neg);
    printf("  Diese Zeile kommt aus den Messwerten, die Varianten oben sind gerechnet -- mit perfekter Prognose, mit dem\n"
           "  Modell des Planers und mit Viertelstunden-Mittelwerten, in denen sich Bezug und Einspeisung aufheben. Ein\n"
           "  Abstand zwischen beiden kommt also nicht nur von den Einstellungen. Belastbar ist B gegen A.\n");
}

/* What the reader has to know about the measurements before any number. */
static void print_quality(const qual_t *q)
{
    if (q->n_short) {
        printf("Hinweis: %d %s %s unvollständig gemessen (unter %d von 900 s) -- die Mittelwerte stehen dort nur für\n"
               "         die gemessene Zeit, die Varianten rechnen damit, als gälten sie für die ganze Viertelstunde.\n        ",
               q->n_short, vs(q->n_short), q->n_short == 1 ? "ist" : "sind", COV_FULL_S);
        if (q->n_short > q->n_short_joint)
            printf(" Nach messzeit_*_s: Netz %d, PV %d, Haus %d, Deye-Akku %d.",
                   q->q_short[Q_NETZ], q->q_short[Q_PV], q->q_short[Q_HAUS], q->q_short[Q_BAT]);
        if (q->n_short_joint)
            printf(" Nach abdeckung_s (ältere Einträge): %d.", q->n_short_joint);
        printf("\n");
    }
    if (q->n_unknown)
        printf("Hinweis: Für %d %s ist keine Messzeit aufgezeichnet (ältere Einträge).\n", q->n_unknown, vs(q->n_unknown));
}

static char act_chr(int a) { return a == EM_ACT_CHARGE ? 'L' : a == EM_ACT_HOLD ? 'H' : a == EM_ACT_NORMAL ? '.' : ' '; }

static void print_hours(const res_t *ra, const res_t *rb)
{
    printf("\nStunde für Stunde (je Viertelstunde: . Normal, H Halten, L Laden aus dem Netz; SoC am Ende der Stunde)\n");
    printf("  Zeit   Preis ct   PV kWh  Haus kWh |  A      SoC %% |%s  Gerät  SoC %%\n", rb ? "  B      SoC % |" : "");
    for (int i = D0; i < D1; ) {
        int h = local_min(&G[i]) / 60, j = i;
        double p = 0, pv = 0, ld = 0;
        char a[8] = "", b[8] = "", d[8] = "";
        int k = 0;
        while (j < D1 && local_min(&G[j]) / 60 == h && k < 7 && (j == i || G[j].off_min == G[i].off_min)) {
            p += P[j]; pv += PV[j] * DT_H; ld += LD[j] * DT_H;
            a[k] = act_chr(ra->act[j - D0]);
            if (rb) b[k] = act_chr(rb->act[j - D0]);
            d[k] = G[j].aktiv == 1 ? act_chr(G[j].plan) : G[j].plan >= 0 ? '-' : ' ';
            k++; j++;
        }
        printf("  %02d:00  %7.2f  %7.2f  %7.2f  |  %-5s %6.1f |", h, p / k, pv, ld, a, ra->soc[j - 1 - D0]);
        if (rb) printf("  %-5s %6.1f |", b, rb->soc[j - 1 - D0]);
        if (isfinite(G[j - 1].dsoc)) printf("  %-5s %6.1f\n", d, G[j - 1].dsoc);
        else                         printf("  %-5s      -\n", d);
        i = j;
    }
    printf("  (Gerät: '-' = geplant, aber Plan nicht aktiv; leer = nicht aufgezeichnet)\n");
}

static void usage(void)
{
    puts(
"Einen aufgezeichneten Tag mit anderen Einstellungen durchspielen -- am Rechner,\n"
"mit dem Planer der Firmware. Das Gerät wird nicht angesprochen.\n\n"
"  replay --csv deye-verlauf.csv --tag JJJJ-MM-TT [--basis haus.ini]\n"
"         [--a datei.ini | --a schluessel=wert]... [--b ...]...\n\n"
"  --csv DATEI        der Verlauf-Export des Geräts (/api/em/hist.csv)\n"
"  --tag JJJJ-MM-TT   der lokale Tag, der durchgespielt wird\n"
"  --basis DATEI      Einstellungen für beide Varianten (schluessel = wert)\n"
"  --a / --b          was Variante A bzw. B anders hat: eine Datei oder\n"
"                     schluessel=wert, beliebig oft (z. B. --b soc_min_pct=40)\n"
"  --horizont STD     wie weit der Plan vorausschaut, Stunden (Vorgabe 48)\n"
"  --start-soc PROZ   Ladestand zu Tagesbeginn statt des aufgezeichneten\n"
"  --preise-bekannt   alle Preise gelten als echt, keiner als Prognose\n"
"  --ohne-rest        BYD & Co. nicht aus den Messwerten herausrechnen\n"
"  --luecken-max N    so viele Viertelstunden ohne Messwert sind erlaubt (8)\n"
"  --stunden          Tabelle Stunde für Stunde\n"
"  --zahlen           nur die Ergebnisse als schluessel=wert (für Skripte)\n\n"
"Schlüssel und alles Weitere: README.md");
}

int main(int argc, char **argv)
{
    const char *csv = NULL, *tag = NULL;
    const char *basis[8], *aa[32], *bb[32];
    int nbasis = 0, na = 0, nb = 0, gap_max = 8;
    bool hours = false, zahlen = false, use_rest = true;

    for (int i = 1; i < argc; i++) {
        const char *o = argv[i];
#define ARG() (i + 1 < argc ? argv[++i] : (die("%s braucht einen Wert", o), ""))
        if      (!strcmp(o, "--csv"))  csv = ARG();
        else if (!strcmp(o, "--tag"))  tag = ARG();
        else if (!strcmp(o, "--basis")) { if (nbasis < 8) basis[nbasis++] = ARG(); else die("zu viele --basis"); }
        else if (!strcmp(o, "--a"))    { if (na < 32) aa[na++] = ARG(); else die("zu viele --a"); }
        else if (!strcmp(o, "--b"))    { if (nb < 32) bb[nb++] = ARG(); else die("zu viele --b"); }
        else if (!strcmp(o, "--horizont")) {
            float h = num(ARG(), true);
            if (!(h >= 1.0f && h <= 144.0f)) die("--horizont: 1 bis 144 Stunden");
            opt_horizon = (int)lroundf(h * 4.0f);
        }
        else if (!strcmp(o, "--start-soc")) {
            opt_start_soc = num(ARG(), true);
            if (!(opt_start_soc >= 0.0f && opt_start_soc <= 100.0f)) die("--start-soc: 0 bis 100");
        }
        else if (!strcmp(o, "--luecken-max"))    gap_max = atoi(ARG());
        else if (!strcmp(o, "--preise-bekannt")) opt_all_real = true;
        else if (!strcmp(o, "--ohne-rest"))      use_rest = false;
        else if (!strcmp(o, "--stunden"))        hours = true;
        else if (!strcmp(o, "--zahlen"))         zahlen = true;
        else if (!strcmp(o, "--hilfe") || !strcmp(o, "--help") || !strcmp(o, "-h")) { usage(); return 0; }
        else die("unbekannte Option %s (--hilfe zeigt alle)", o);
#undef ARG
    }
    if (!csv || !tag) { usage(); return 2; }
    int64_t day;
    if (!parse_day(tag, &day)) die("--tag: Datum als JJJJ-MM-TT, z. B. 2026-12-20");

    var_t va, vb;
    var_defaults(&va, "A");
    var_defaults(&vb, "B");
    for (int i = 0; i < nbasis; i++) { var_apply(&va, basis[i]); var_apply(&vb, basis[i]); }
    for (int i = 0; i < na; i++) var_apply(&va, aa[i]);
    for (int i = 0; i < nb; i++) var_apply(&vb, bb[i]);
    bool two = nb > 0;
    if (!va.have_kwh || (two && !vb.have_kwh))
        die("die Speichergröße fehlt: deye_kwh = ... (nutzbare kWh des Deye-Akkus, wie in den Einstellungen des Geräts)");

    load_csv(csv);
    D0 = D1 = -1;
    for (int i = 0; i < N; i++) {
        if (local_day(&G[i]) != day) continue;
        if (D0 < 0) D0 = i;
        D1 = i + 1;
    }
    if (D0 < 0) {
        char f[16], l[16];
        day_str(local_day(&G[0]), f);
        day_str(local_day(&G[N - 1]), l);
        die("der %s liegt nicht in der Datei (sie reicht vom %s bis zum %s)", tag, f, l);
    }
    int nday = D1 - D0;
    if (nday > DAY_MAX_SLOTS) die("der Tag hat %d Viertelstunden -- Zeitangaben der Datei prüfen", nday);
    /* A whole local day is 96 quarter hours, 92 or 100 when the clocks
     * change. Fewer: the file starts or ends inside the day. */
    bool part_day = nday < 92;

    int rest_slots = 0;
    int filled = prepare_series(use_rest, &rest_slots);
    int norec = 0;
    for (int i = D0; i < D1; i++) norec += !G[i].rec;
    for (int i = D0; i < D1; i++)
        if (!isfinite(P[i]) || !isfinite(PV[i]) || !isfinite(LD[i]))
            die("am %s ist für Preis, PV oder Hausverbrauch gar nichts aufgezeichnet", tag);
    if (filled > gap_max) {
        if (zahlen) printf("tag=%s\nviertelstunden=%d\nluecken=%d\n", tag, nday, filled);
        die("am %s fehlen in %d von %d Viertelstunden Messwerte (erlaubt: %d). Ein solcher Tag taugt nicht "
            "für einen Vergleich; mit --luecken-max %d geht es trotzdem (Lücken = letzter bekannter Wert).",
            tag, filled, nday, gap_max, filled);
    }
    float soc0 = start_soc();
    if (!isfinite(soc0)) die("kein Ladestand des Deye am %s aufgezeichnet: --start-soc angeben", tag);

    static res_t ra, rb, base_a, base_b;
    simulate(&va, va.plan, soc0, &ra);
    simulate(&va, false, soc0, &base_a);
    if (two) { simulate(&vb, vb.plan, soc0, &rb); simulate(&vb, false, soc0, &base_b); }
    ist_t ist;
    actual(&va, &ist);
    qual_t qual;
    quality(&qual);

    /* The two variants end the day with different amounts in the battery.
     * To compare them at all, that difference is given a price: the day's
     * median, as the planner values what is left at the end of its horizon. */
    float sorted[DAY_MAX_SLOTS];
    for (int i = 0; i < nday; i++) {
        float x = P[D0 + i];
        int j = i - 1;
        while (j >= 0 && sorted[j] > x) { sorted[j + 1] = sorted[j]; j--; }
        sorted[j + 1] = x;
    }
    float pmed = (nday & 1) ? sorted[nday / 2] : 0.5f * (sorted[nday / 2 - 1] + sorted[nday / 2]);
    double d_net = 0, d_end_kwh = 0, d_end_ct = 0;
    if (two) {
        d_net     = (rb.cost_ct - rb.rev_ct) - (ra.cost_ct - ra.rev_ct);
        d_end_kwh = (double)rb.e_end - ra.e_end;
        d_end_ct  = d_end_kwh * pmed;
    }

    if (zahlen) {
        printf("tag=%s\nviertelstunden=%d\nluecken=%d\nmesszeit_kurz=%d\nmesszeit_unbekannt=%d\nstart_soc=%.1f\n",
               tag, nday, filled, qual.n_short, qual.n_unknown, soc0);
        zahlen_var("a", &ra);
        printf("a.ohne_plan_eur=%.2f\n", eur(base_a.cost_ct - base_a.rev_ct));
        if (two) {
            zahlen_var("b", &rb);
            printf("b.ohne_plan_eur=%.2f\n", eur(base_b.cost_ct - base_b.rev_ct));
            printf("diff.bezug_kwh=%.2f\ndiff.saldo_eur=%.2f\ndiff.endbestand_kwh=%.2f\n",
                   rb.imp_kwh - ra.imp_kwh, eur(d_net), d_end_kwh);
        }
        zahlen_ist(&ist);
        return 0;
    }

    printf("Tag %s durchgespielt: %d Viertelstunden aus %s\n", tag, nday, csv);
    printf("Deye-Akku zu Tagesbeginn: %.1f %%%s\n", soc0, isfinite(opt_start_soc) ? " (vorgegeben)" : " (aufgezeichnet)");
    if (part_day) printf("ACHTUNG: kein ganzer Tag -- die Datei beginnt oder endet mittendrin.\n");
    if (filled)   printf("ACHTUNG: in %d %s fehlte ein Messwert; dort gilt der letzte bekannte.\n", filled, vs(filled));
    else if (norec) printf("Hinweis: %d %s ohne Aufzeichnung.\n", norec, vs(norec));
    print_quality(&qual);

    printf("\nAnnahmen -- das Ergebnis ist ein Vergleich, keine Nachrechnung des Geräts:\n");
    printf("  * Geplant wird mit der GEMESSENEN PV und dem GEMESSENEN Hausverbrauch, als wären sie vorher bekannt\n"
           "    gewesen (perfekte Prognose). Die Prognosen jenes Tages stehen nicht im Export.\n");
    printf("  * Jede Viertelstunde neu geplant, bis zu %d h voraus, soweit die Datei reicht%s.\n", opt_horizon / 4,
           opt_all_real ? "; alle Preise gelten als bekannt"
                        : ";\n    Preise nach dem Day-Ahead-Horizont (vor 13 Uhr: bis Mitternacht, danach: bis Ende des Folgetags)\n"
                          "    zählen als Prognose -- mit ihren später wirklich eingetretenen Werten");
    printf("  * Akku und Verluste: das Modell des Planers (%s).\n",
           (va.ld[0] || va.ld[1] || va.ld[2] || va.lc[0] || va.lc[1] || va.lc[2] || va.idle_kw)
               ? "mit den angegebenen Verlustwerten" : "Vorgabewerte der Firmware, nicht die am Gerät gemessene Kurve");
    printf("  * Gerechnet wird mit Mittelwerten je Viertelstunde: Was in einer Viertelstunde aus dem Netz kam und wieder\n"
           "    hineinging, hebt sich in den Varianten auf -- in der gemessenen Zeile des Geräts unten nicht.\n");
    if (use_rest && rest_slots)
        printf("  * BYD und alles Übrige wie gemessen: in %d %s ist der Hausverbrauch um das bereinigt, was\n"
               "    weder PV noch Deye noch Netz war (Spalten haus_w - pv_w - deye_akku_w - netz_w).\n", rest_slots, vs(rest_slots));
    else if (!use_rest)
        printf("  * --ohne-rest: der BYD ist nicht berücksichtigt; der Deye deckt den ganzen gemessenen Hausverbrauch.\n");
    printf("  * Nur der Deye wird geplant. Preisschwellen, Handbetrieb, BYD-Sperre und BYD-Netzladung spielen nicht mit.\n");

    char ta[48], tb[48];
    snprintf(ta, sizeof(ta), "A%s", va.plan ? " (Plan aktiv)" : " (ohne Plan)");
    snprintf(tb, sizeof(tb), "B%s", vb.plan ? " (Plan aktiv)" : " (ohne Plan)");
    printf("\nErgebnis\n");
    print_var(ta, &ra);
    print_detail(&ra);
    if (va.plan) print_var("  A zum Vergleich ohne Plan", &base_a);
    if (two) {
        print_var(tb, &rb);
        print_detail(&rb);
        if (vb.plan) print_var("  B zum Vergleich ohne Plan", &base_b);
        printf("\nUnterschied B gegen A\n");
        printf("  Netzbezug %+.2f kWh, Einspeisung %+.2f kWh, Kosten abzüglich Erlös %+.2f EUR\n",
               rb.imp_kwh - ra.imp_kwh, rb.exp_kwh - ra.exp_kwh, eur(d_net));
        printf("  Akku am Tagesende: B hat %+.2f kWh %s als A. Zum mittleren Preis des Tages (%.2f ct) sind das %.2f EUR;\n"
               "  damit verrechnet kostet B %+.2f EUR gegenüber A (grobe Bewertung -- was der Rest wert ist, entscheidet der Folgetag).\n",
               d_end_kwh, d_end_kwh >= 0 ? "mehr" : "weniger", pmed, eur(fabs(d_end_ct)), eur(d_net - d_end_ct));
        printf("  Verschleiß (kalkulatorisch, nicht in den Kosten oben): %+.2f EUR\n", eur(rb.wear_ct - ra.wear_ct));
    }

    print_ist(&ist, va.cfg.feedin_ct, nday, norec);

    if (hours) print_hours(&ra, two ? &rb : NULL);
    return 0;
}
