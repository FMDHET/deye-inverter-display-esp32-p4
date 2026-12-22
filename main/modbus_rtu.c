#include "modbus_rtu.h"
#include "modbus_tcp.h"      /* grid_w source + RTU-Deye sink */
#include "nvs_store.h"
#include "fronius_meter.h"    /* FRM_DEFAULT_UNIT for clamp_cfg */
#include "energy_ctr.h"
#include "board_jc4880p443c.h"

#include <string.h>
#include <math.h>
#include <time.h>
#include <stddef.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/uart.h"

static const char *TAG = "mb_rtu";

/* Compile-time guard for the NVS blob layout (see the note in modbus_rtu.h):
 * bus[] stride and the offset of the appended bridge block are the whole
 * migration contract, so pin them rather than trusting a comment. */
_Static_assert(sizeof(mb_rtu_bus_cfg_t) == 8, "mb_rtu_bus_cfg_t stride");
_Static_assert(offsetof(mb_rtu_cfg_t, gw_enabled) == 16, "gw block must follow bus[]");
_Static_assert(offsetof(mb_rtu_cfg_t, frm_enabled) == 24, "producer-meter block follows the bridge");
_Static_assert(offsetof(mb_rtu_cfg_t, frm_serial) == 28, "serial follows the producer-meter block");
_Static_assert(sizeof(mb_rtu_cfg_t) == 40, "mb_rtu_cfg_t layout");
/* eff_curve_load() walks dis[], chg[] and idle as one array. */
_Static_assert(offsetof(mb_eff_curve_t, idle) ==
               offsetof(mb_eff_curve_t, dis) + 2 * MB_EFF_BINS * sizeof(mb_eff_bin_t),
               "curve bins must be contiguous");
_Static_assert(sizeof(mb_eff_curve_t) == 8 + (2 * MB_EFF_BINS + 1) * 12, "mb_eff_curve_t layout");

#define RX_BUF          512
#define TX_BUF          256

/* Deye SG04LP3 holding registers (same map as the TCP path). */
#define DEYE_SOC_REG    588
#define DEYE_PWR_REG    590     /* S16, +discharge / -charge */

/* Interval of the regular Deye battery poll on a MASTER bus. */
#define DEYE_POLL_MS    2000
/* A poll overdue by this much goes ahead of queued requests (do_master). */
#define DEYE_POLL_STARVE_MS 4000

/* MB_GRID_MAX_AGE_MS (the age at which the grid reading stops counting as real)
 * lives in modbus_tcp.h -- the same bound guards the SLS export protection. */

/* Nominal values the emulation synthesises around: the Deye only uses P, but a
 * plausible U/I keeps meter-detection happy. */
#define SDM_NOMINAL_V   230.0f
/* Hard clamp on anything we hand the inverter. A manipulated phase is allowed to
 * be extreme (that is the point), but never inf/NaN or a value that would make
 * the Deye's own limit logic wrap. */
#define MB_SERVED_CLAMP_W  100000.0f

/* Fixed per-bus UART + pins (bus 0 = A, bus 1 = B). */
static const struct { int uart, tx, rx; } BUS_HW[MB_RTU_BUSES] = {
    { BOARD_RS485_A_UART, BOARD_RS485_A_TX, BOARD_RS485_A_RX },
    { BOARD_RS485_B_UART, BOARD_RS485_B_TX, BOARD_RS485_B_RX },
};

static mb_rtu_cfg_t          s_cfg;
static mb_rtu_status_t       s_st;
static portMUX_TYPE          s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile int          s_grid_sp;      /* grid setpoint (W) for zero-export trick */
static volatile uint32_t     s_hold_until_ms;/* energy manager HOLD in force until (0 = off) */
static volatile uint32_t     s_lock_until_ms;/* the operator's lock (deye_lock), same meaning */

/* Per-phase manipulation of the values served to the Deye (under s_mux), plus
 * how often the Deye has actually asked -- the /meter page shows both. */
static mb_manip_cfg_t        s_manip;         /* master switch defaults to OFF */
static uint32_t              s_req_seen;      /* valid SDM630 requests received  */
static uint32_t              s_req_seen_ms;   /* ms of the last one (0 = never)  */
static uint32_t              s_answers;       /* ...answered                     */
static uint32_t              s_answer_ms;     /* ms of the last answer (0 = never) */
static uint32_t              s_skipped;       /* ...left unanswered on purpose   */
static float                 s_sent_p[3], s_sent_total;   /* the last answer's values */
static bool                  s_sent_fresh;    /* ...and whether they were real   */
static uint32_t              s_sent_pw_ms;    /* ms of the last answer that carried
                                               * power registers (0 = never)    */
/* The hold/lock as it really happens (mb_hold_state_t), under s_mux. */
static uint32_t              s_hold_sent_ms;  /* last answer WITH the hold correction (0 = none) */
static uint32_t              s_hold_dis_ms;   /* battery discharging under a hold since (0 = not) */
static bool                  s_hold_warned;
static uint32_t              s_manip_ms;      /* when manipulation was switched on */
static bool                  s_slave_quiet;   /* bridge over -> not answering   */
static uint32_t              s_stale_ms;      /* how long the value is stale    */
static volatile bool         s_selftest_req  = false;
static mb_rtu_selftest_result_t s_selftest_result = { .state = MB_RTU_SELFTEST_IDLE, .latency_ms = -1 };
/* What the queued self-test was checked for (under s_mux): the bus that asks,
 * the id it asks for, the bus configuration they come from, and a running
 * number -- like every queued request, see deye_req_t. */
static int8_t                s_selftest_bus;
static uint8_t               s_selftest_slave;
static uint32_t              s_selftest_gen;
static uint32_t              s_selftest_seq;

/* The inverter's own live measurements (see mb_deye_live_t). Written only by
 * the master bus task, read by the web handler -- copied under s_mux so the
 * page never sees half of one round next to half of the previous one. */
static mb_deye_live_t        s_live;
static uint32_t              s_live_ms;      /* ms of the last successful round */
/* The state of charge and WHEN it was measured (under s_mux). 64-bit
 * microseconds since boot: monotonic, and no wrap to make an old value young
 * again. Only a successful read of register 588 moves it -- see
 * modbus_rtu_deye_soc_age_ms(). */
static int64_t               s_soc_us;       /* 0 = never measured              */
static float                 s_soc_val;
/* The control target may not be moved by a configuration change (deye_ctrl:
 * a forced mode is in force or Normal is owed). RAM only. */
static volatile bool         s_target_lock;
/* Serialises "which device is the control target" against "the configuration
 * changes": held by modbus_rtu_set_cfg() from its target check until the new
 * configuration is in force (the NVS write lies in between, so a spinlock
 * cannot do it), by modbus_rtu_deye_target_acquire(), and by the poll while
 * it hands a reading to modbus_tcp. Created in modbus_rtu_start(); before
 * that there is no second task to race with. */
static SemaphoreHandle_t     s_cfg_mtx;
/* Counts every change of the bus configuration (under s_mux). A poll round
 * notes it together with the configuration it asks by; a result whose number
 * is no longer current belongs to another device and is dropped. */
static uint32_t              s_cfg_gen;
static bool                  s_started;      /* modbus_rtu_start() got everything */
static energy_ctr_t          s_ectr_chg, s_ectr_dis;  /* 516/518, 0.1 kWh  */
static int64_t               s_ectr_try_us;  /* last counter read attempt       */
static int64_t               s_eff_us;       /* last round integrated into e_*  */
static int64_t               s_eff_t0_us;    /* start of the charge sums (0 = boot) */
static int64_t               s_eff_dis_t0_us;/* start of the discharge sums        */
static bool                  s_eff_dis_full; /* ...and it was a full battery       */
static bool                  s_eff_reset;    /* reset arrived during a poll round */
static int64_t               s_full_since_us;/* SoC at 100 % since (0 = it is not) */
static bool                  s_full_done;    /* this full period already reset   */
static int64_t               s_lt_saved_us;  /* last NVS write of the lt sums     */
static mb_deye_eff_lt_t      s_lt_saved;     /* what that write contained         */
static float                 s_eff_prev_bat, s_eff_prev_ac;  /* previous round */
#define EFF_GAP_MAX_US       (10 * 1000000LL)
#define EFF_STEADY_W         150.0f
#define EFF_FULL_HOLD_US     (60LL * 60 * 1000000)   /* 100 % this long -> restart */
#define EFF_LT_SAVE_US       (15LL * 60 * 1000000)   /* NVS write at most this often */

/* Efficiency by power (mb_eff_curve_t), under s_mux like s_live. Saved on the
 * same cadence as the lt sums, but only when something was added. */
const uint16_t MB_EFF_BIN_LO[MB_EFF_BINS] = {
    50, 150, 300, 500, 750,
    1000, 1250, 1500, 1750, 2000, 2250, 2500, 2750, 3000, 3250, 3500, 3750,
    4000, 4250, 4500, 4750,
    5000, 6000, 7000, 8000, 10000, 12000, 15000, 20000,
};
static mb_eff_curve_t        s_curve = { .ver = MB_EFF_CURVE_VER, .nbins = MB_EFF_BINS };
static bool                  s_curve_dirty;
static int64_t               s_curve_saved_us;

/* On-demand Deye register access for the /deye web page. The HTTP handler fills
 * a request and the Deye-master bus task serves it between its regular polls
 * (so the single RS485 UART is never touched by two tasks at once). A mutex
 * serialises concurrent HTTP callers.
 *
 * A request says WHOM it is for. It used to be a bare "read these registers":
 * the bus task sent it to the slave id of the configuration copy it happened
 * to hold, and handed the answer to whatever request was waiting by then. So
 * a read queued for device 2 right after the id was switched went to device
 * 1 while the task was still in a poll of the old configuration -- and the
 * read-back of a register came from the wrong inverter. Now the target (bus
 * and slave id), the bus configuration it was taken from (gen) and a running
 * number (seq) are fixed when the request is queued, in the critical section
 * that reads the configuration; the bus task checks them before it sends and
 * again when it hands the answer over (serve_deye_req). All under s_mux. */
#define DEYE_REQ_MAX 64
typedef struct {
    volatile bool pending;
    volatile bool done;
    bool          is_write;     /* false = FC03 read, true = FC06 write */
    uint16_t      addr;
    uint16_t      count;        /* read count (<= DEYE_REQ_MAX); 1 for write */
    uint16_t      wval;         /* value to write */
    int8_t        bus;          /* the control bus when it was queued ...   */
    uint8_t       slave;        /* ... and the device on it: the target     */
    uint32_t      gen;          /* s_cfg_gen at that moment                 */
    uint32_t      seq;          /* running number, never 0                  */
    uint16_t      result[DEYE_REQ_MAX];
    int           rc;           /* 0 = ok, <0 = error */
} deye_req_t;
static deye_req_t        s_deye_req;
static uint32_t          s_deye_req_seq;     /* the last number handed out  */
static SemaphoreHandle_t s_deye_req_mtx;

/* Bridge slot, one per bus: modbus_gw.c parks a raw RTU frame here and the bus
 * task runs it between its own polls (same "never touch the UART from two
 * tasks" rule as s_deye_req, but per-bus so two masters can serve in
 * parallel). `lock` serialises the TCP clients, `done` wakes the waiter.
 * The frame names its device itself (first byte); what has to hold when it is
 * sent is that the bus still is a bridge bus under the configuration the
 * frame was parked under (gen), and the answer goes to the request it belongs
 * to (seq) -- serve_txn. */
typedef struct {
    volatile bool     pending;
    SemaphoreHandle_t lock;
    SemaphoreHandle_t done;
    uint8_t           req[MB_RTU_ADU_MAX];   /* +2 bytes room for the CRC   */
    int               req_len;               /* without CRC                 */
    uint8_t           resp[MB_RTU_ADU_MAX];
    int               rc;                    /* rtu_raw(): len > 0, or < 0  */
    uint32_t          timeout_ms;
    uint32_t          gen;                   /* s_cfg_gen when it was parked */
    uint32_t          seq;                   /* running number per slot      */
} rtu_txn_t;
static rtu_txn_t s_txn[MB_RTU_BUSES];

/* When the regular Deye poll is next due, per bus (0 = immediately). */
static int64_t s_next_poll_us[MB_RTU_BUSES];

/* ----------------------------- helpers ------------------------------- */

static uint16_t crc16(const uint8_t *p, int n)
{
    uint16_t c = 0xFFFF;
    for (int i = 0; i < n; i++) {
        c ^= p[i];
        for (int b = 0; b < 8; b++)
            c = (c & 1) ? (uint16_t)((c >> 1) ^ 0xA001) : (uint16_t)(c >> 1);
    }
    return c;
}

/* Fill in defaults for unset/out-of-range fields. Also the migration path: an
 * NVS record written before the bridge existed is 16 bytes, so every gw_* field
 * reads 0 here and lands on its default (bridge off). */
static void clamp_cfg(mb_rtu_cfg_t *c)
{
    for (int i = 0; i < MB_RTU_BUSES; i++) {
        if (c->bus[i].baud == 0)     c->bus[i].baud = 9600;
        if (c->bus[i].slave_id == 0) c->bus[i].slave_id = 1;
        if (c->bus[i].role > MB_RTU_SLAVE) c->bus[i].role = MB_RTU_MASTER;
    }
    if (c->gw_port == 0)       c->gw_port = MB_GW_DEFAULT_PORT;
    if (c->gw_timeout_ms == 0) c->gw_timeout_ms = MB_GW_DEFAULT_TIMEOUT_MS;
    if (c->gw_timeout_ms < 100)   c->gw_timeout_ms = 100;
    if (c->gw_timeout_ms > 5000)  c->gw_timeout_ms = 5000;
    /* gw_max_clients has NO control in the "Mod RTU" tab, and rtu_save_cb writes
     * the whole struct back -- so the stored byte is never a user choice, only a
     * snapshot of whatever the compiled default was when the bridge was last
     * switched on. Clamping it would pin an old default in NVS forever (raising
     * MB_GW_DEFAULT_CLIENTS would silently do nothing on every device that has
     * ever saved). Derive it instead. If this ever becomes user-editable, delete
     * this line and restore the 0 -> default / > MAX -> MAX clamp. */
    c->gw_max_clients = MB_GW_DEFAULT_CLIENTS;
    /* No bus picked but the bridge is on -> serve every master bus, so simply
     * switching it on does something useful instead of answering 0x0A. */
    if (c->gw_enabled && c->gw_bus_mask == 0)
        c->gw_bus_mask = (1u << MB_RTU_BUSES) - 1u;
    c->frm_enabled = c->frm_enabled ? 1 : 0;
    if (c->frm_unit == 0 || c->frm_unit > 247) c->frm_unit = FRM_DEFAULT_UNIT;
    if (c->frm_serial == 0) c->frm_serial = FRM_DEFAULT_SERIAL;
    if (!frm_serial_txt_ok(c->frm_serial_txt)) {
        memset(c->frm_serial_txt, 0, sizeof(c->frm_serial_txt));
        memcpy(c->frm_serial_txt, FRM_DEFAULT_SERIAL_TXT, FRM_SERIAL_TXT_LEN);
    }
}

static void load_cfg(void)
{
    mb_rtu_cfg_t c;
    memset(&c, 0, sizeof(c));
    if (nvs_store_get_mb_rtu(&c, sizeof(c)) != ESP_OK) {
        /* Defaults: bus A = Eastron slave, bus B = Deye master, both off. */
        c.bus[0].role = MB_RTU_SLAVE;
        c.bus[1].role = MB_RTU_MASTER;
    }
    clamp_cfg(&c);
    portENTER_CRITICAL(&s_mux);
    s_cfg = c;
    portEXIT_CRITICAL(&s_mux);
}

/* Reject anything that could turn into inf/NaN inside compute_served(). An
 * unknown mode degrades to pass-through rather than to undefined behaviour. */
static void clamp_manip(mb_manip_cfg_t *m)
{
    m->enabled = m->enabled ? 1 : 0;
    for (int k = 0; k < 3; k++) {
        if (m->ph[k].mode >= MB_PH_MODE_COUNT) m->ph[k].mode = MB_PH_OFF;
        if (!isfinite(m->ph[k].value))         m->ph[k].value = 0.0f;
        if (m->ph[k].value >  MB_SERVED_CLAMP_W) m->ph[k].value =  MB_SERVED_CLAMP_W;
        if (m->ph[k].value < -MB_SERVED_CLAMP_W) m->ph[k].value = -MB_SERVED_CLAMP_W;
    }
}

static void load_manip(void)
{
    mb_manip_cfg_t m;
    memset(&m, 0, sizeof(m));
    /* Absent blob -> all zeroes = master switch off, every phase pass-through. */
    nvs_store_get_mb_manip(&m, sizeof(m));
    clamp_manip(&m);
    /* Switched OFF on every start. Manipulation exists to try something out
     * while somebody watches; it lives only in this device, so resuming it
     * after an unattended restart (power cut, OTA, crash) would mean quietly
     * feeding the inverter wrong numbers with nobody around. The values are
     * kept, only the master switch drops -- turning it back on is one tap. */
    if (m.enabled) {
        ESP_LOGW(TAG, "phase manipulation was ON before the restart "
                      "(L1=%s/%.0f L2=%s/%.0f L3=%s/%.0f) -- switching it OFF",
                 modbus_rtu_phase_mode_name(m.ph[0].mode), m.ph[0].value,
                 modbus_rtu_phase_mode_name(m.ph[1].mode), m.ph[1].value,
                 modbus_rtu_phase_mode_name(m.ph[2].mode), m.ph[2].value);
        m.enabled = 0;
        nvs_store_set_mb_manip(&m, sizeof(m));
    }
    portENTER_CRITICAL(&s_mux);
    s_manip = m;
    s_manip_ms = (uint32_t)(esp_timer_get_time() / 1000);
    portEXIT_CRITICAL(&s_mux);
}

static void uart_setup(int port, int tx, int rx, uint32_t baud)
{
    uart_config_t cfg = {
        .baud_rate  = (int)baud,
        .data_bits  = UART_DATA_8_BITS,
        .parity     = UART_PARITY_DISABLE,   /* 8N1 (Eastron / Deye default) */
        .stop_bits  = UART_STOP_BITS_1,
        .flow_ctrl  = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    if (!uart_is_driver_installed(port))
        uart_driver_install(port, RX_BUF, TX_BUF, 0, NULL, 0);
    uart_param_config(port, &cfg);
    uart_set_pin(port, tx, rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
}

/* --------------------- Eastron SDM630 emulation ---------------------- */

/* IEEE-754 value for an SDM630 input-register pair starting at `base` (even
 * address). SDM630 sign: + = import (from grid), - = export -- same as
 * modbus_tcp grid_w. `p` carries the three phase powers already served (real,
 * setpoint-shifted and manipulated); `total` is their sum. */
static float sdm630_value(uint16_t base, const float p[3], float total)
{
    switch (base) {
    case 0x0000: case 0x0002: case 0x0004: return SDM_NOMINAL_V;      /* V L1..L3 */
    case 0x0006: return fabsf(p[0]) / SDM_NOMINAL_V;                  /* I L1     */
    case 0x0008: return fabsf(p[1]) / SDM_NOMINAL_V;                  /* I L2     */
    case 0x000A: return fabsf(p[2]) / SDM_NOMINAL_V;                  /* I L3     */
    case 0x000C: return p[0];                                         /* P L1     */
    case 0x000E: return p[1];                                         /* P L2     */
    case 0x0010: return p[2];                                         /* P L3     */
    case 0x0034: return total;                                        /* total P  */
    case 0x0046: return 50.0f;                                        /* frequency*/
    default:     return 0.0f;
    }
}

/* Build an FC03/FC04 read response into `out`, return its length (0 = drop). */
static int sdm630_response(const uint8_t *req, uint8_t *out, const float p[3], float total)
{
    uint8_t  slave = req[0], fc = req[1];
    uint16_t addr  = (uint16_t)((req[2] << 8) | req[3]);
    uint16_t cnt   = (uint16_t)((req[4] << 8) | req[5]);
    if (cnt == 0 || cnt > 125) return 0;

    out[0] = slave; out[1] = fc; out[2] = (uint8_t)(cnt * 2);
    for (uint16_t i = 0; i < cnt; i++) {
        uint16_t reg  = addr + i;
        uint16_t base = reg & ~1u;
        float    f    = sdm630_value(base, p, total);
        uint32_t u;   memcpy(&u, &f, sizeof(u));
        uint16_t word = (reg & 1u) ? (uint16_t)(u & 0xFFFF) : (uint16_t)(u >> 16);
        out[3 + i * 2]     = (uint8_t)(word >> 8);
        out[3 + i * 2 + 1] = (uint8_t)(word & 0xFF);
    }
    int n = 3 + cnt * 2;
    uint16_t c = crc16(out, n);
    out[n]     = (uint8_t)(c & 0xFF);
    out[n + 1] = (uint8_t)(c >> 8);
    return n + 2;
}

/* Turn the (fresh) real grid reading into the three phase values the Deye is
 * told about.
 *
 * real phase  ->  minus setpoint/3  ->  per-phase manipulation  ->  served
 *
 * When the meter delivers no per-phase data (or is not an Eltako) the total is
 * split evenly, which is exactly what this emulation did before -- so an
 * unmanipulated three-phase-blind setup behaves bit-for-bit as it used to.
 * When the reading is STALE every phase is served as 0 (see do_slave): the
 * meter stays alive for the Deye but gives it nothing to chase -- and only for
 * slave_hold_s seconds, after which do_slave() stops answering entirely.
 *
 * Deliberately SIDE-EFFECT FREE, so the /meter page can call it to show the
 * chain even while no Deye is polling us -- otherwise the page would read all
 * zeroes on a setup that has no RTU slave bus running. Optional outputs may be
 * NULL. */
typedef struct {
    bool est;            /* phases estimated from an older split (MB_SPLIT_EST) */
    bool held;           /* a hold or lock is requested                         */
    bool hold_applied;   /* ...and its correction is in these values            */
} served_info_t;

static void compute_served(bool fresh, float grid_w, bool *per_phase_out,
                           float real_out[3], float p_out[3], float *total_out,
                           served_info_t *info)
{
    /* Phases as new as the total are served as measured. Phases that are
     * OLDER than the total never replace it any more: they are shifted so
     * that they add up to it (estimated split, flagged), see mb_phase_split.
     * `per_phase` here means "real[] carries the sum"; only a measured split
     * is reported as per-phase to the outside. */
    float real[3] = { 0.0f, 0.0f, 0.0f };
    mb_split_t split = fresh ? modbus_tcp_grid_split(real, MB_CTRL_MAX_AGE_MS) : MB_SPLIT_EVEN;
    bool per_phase = split != MB_SPLIT_EVEN;
    if (!per_phase) real[0] = real[1] = real[2] = grid_w / 3.0f;

    mb_manip_cfg_t m;
    portENTER_CRITICAL(&s_mux);
    m = s_manip;
    portEXIT_CRITICAL(&s_mux);

    float sp_phase = (float)s_grid_sp / 3.0f;

    /* HOLD (energy manager): the battery must not discharge, but may still
     * take a surplus. The Deye drives what it is told towards 0, so tell it
     * min(grid - setpoint, -its own AC output): while it delivers, the
     * second term is negative and it ramps down to 0 W and stays there; once
     * it charges from a surplus, the second term is positive and the normal
     * regulation wins. Only on a FRESH reading (stale still means 0 below)
     * and only with a fresh output reading -- otherwise plain normal. */
    float hold_shift = 0.0f;
    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    uint32_t hold_until = s_hold_until_ms, lock_until = s_lock_until_ms;
    bool held = (hold_until && (int32_t)(hold_until - now_ms) > 0) ||
                (lock_until && (int32_t)(lock_until - now_ms) > 0);
    bool hold_applied = false;
    if (fresh && held) {
        float out_w; uint32_t out_ms; bool out_ok;
        portENTER_CRITICAL(&s_mux);
        out_w  = -s_live.inv_total;               /* + = delivers on AC */
        out_ok = s_live.valid && (s_live.blocks & MB_DEYE_BLK_OUT);
        out_ms = s_live_ms;
        portEXIT_CRITICAL(&s_mux);
        if (out_ok && (uint32_t)(now_ms - out_ms) < 6000) {
            float normal = (per_phase ? real[0] + real[1] + real[2] : grid_w) - (float)s_grid_sp;
            float target = fminf(normal, -out_w);
            hold_shift = (target - normal) / 3.0f;   /* <= 0, spread over the phases */
            hold_applied = true;                     /* in force, even where it is 0 */
        }
    }

    /* A meter that reports late gets only part of the deviation passed on
     * (modbus_tcp_grid_ctrl_gain); 1.0 for a prompt one. Before the
     * manipulation, which stays what the operator typed. */
    const float gain = modbus_tcp_grid_ctrl_gain();

    float total = 0.0f;
    for (int k = 0; k < 3; k++) {
        float v = fresh ? (real[k] - sp_phase + hold_shift) * gain : 0.0f;
        if (fresh && m.enabled) {
            switch (m.ph[k].mode) {
            case MB_PH_OFFSET: v += m.ph[k].value;            break;
            case MB_PH_ABS:    v  = m.ph[k].value;            break;
            case MB_PH_SCALE:  v *= m.ph[k].value / 100.0f;   break;
            default:                                          break;
            }
        }
        if (!isfinite(v)) v = 0.0f;
        if (v >  MB_SERVED_CLAMP_W) v =  MB_SERVED_CLAMP_W;
        if (v < -MB_SERVED_CLAMP_W) v = -MB_SERVED_CLAMP_W;
        if (p_out)    p_out[k]    = v;
        if (real_out) real_out[k] = fresh ? real[k] : 0.0f;
        total += v;
    }
    if (per_phase_out) *per_phase_out = (split == MB_SPLIT_REAL);
    if (total_out)     *total_out     = total;
    if (info) {
        info->est          = (split == MB_SPLIT_EST);
        info->held         = held;
        info->hold_applied = hold_applied;
    }
}

/* Does a read of `cnt` registers from `addr` touch a POWER register -- the
 * phase powers 0x000C..0x0011 or the total 0x0034/35? Only such an answer
 * tells the Deye anything about the grid, and so only such an answer can
 * carry the hold correction. A voltage or frequency request does not. */
static bool sdm630_has_power(uint16_t addr, uint16_t cnt)
{
    uint32_t lo = addr, hi = (uint32_t)addr + cnt;        /* [lo, hi) */
    return (lo < 0x0012u && hi > 0x000Cu) || (lo < 0x0036u && hi > 0x0034u);
}

static void do_slave(int idx, int port, const mb_rtu_bus_cfg_t *c)
{
    uint8_t req[16];
    int n = uart_read_bytes(port, req, 8, pdMS_TO_TICKS(150));
    if (n != 8) { if (n > 0) uart_flush_input(port); return; }

    uint16_t rc = crc16(req, 6);
    if (req[0] != c->slave_id || (req[1] != 3 && req[1] != 4) ||
        ((req[6] | (req[7] << 8)) != rc)) {
        uart_flush_input(port);
        return;
    }

    /* A valid request, counted HERE: the Deye is asking, whatever we decide
     * to do about it below. Counting only the answers made our own deliberate
     * silence indistinguishable from a deaf bus. */
    portENTER_CRITICAL(&s_mux);
    s_req_seen++;
    s_req_seen_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (!s_req_seen_ms) s_req_seen_ms = 1;      /* 0 means "never" */
    portEXIT_CRITICAL(&s_mux);

    /* Zero-export trick: report (real grid - setpoint) so the Deye drives the
     * real grid point to the setpoint instead of to 0. CRITICAL: only do this
     * with a FRESH grid reading -- a frozen value here is a dead sensor in the
     * inverter's control loop, it once drove a 15 kW export runaway. What
     * happens instead when it is stale is the bridge below. */
    /* When fresh, report the real grid power. When stale, report a BALANCED 0 --
     * never the frozen real value, which would be a dead sensor in the
     * inverter's control loop (that caused a 15 kW export runaway).
     *
     * But 0 W is a BRIDGE, not a resting state: it keeps the meter alive for the
     * Deye, and the Deye then holds whatever it was doing -- fine for a hiccup,
     * wrong for a ten-minute router reboot at 5 kW discharge, because it holds
     * that 5 kW however the house load moves. So after slave_hold_s seconds we
     * stop answering: the Deye reports a meter failure and falls back to its own
     * CT, i.e. to a real measurement instead of our silence.
     * slave_hold_s = MB_SLAVE_HOLD_FOREVER keeps the old unbounded behaviour. */
    static bool     s_grid_was_fresh = true;
    static uint32_t s_stale_since;              /* ms when freshness was lost */
    static bool     s_quiet_logged;
    float grid_w = 0.0f;
    bool fresh = modbus_tcp_grid_w_fresh(&grid_w, MB_CTRL_MAX_AGE_MS);
    uint32_t nowm = (uint32_t)(esp_timer_get_time() / 1000);

    uint8_t hold_cfg;
    portENTER_CRITICAL(&s_mux);
    hold_cfg = s_cfg.slave_hold_s;
    portEXIT_CRITICAL(&s_mux);
    uint16_t hold_s = hold_cfg ? hold_cfg : MB_SLAVE_HOLD_DEFAULT_S;

    if (fresh != s_grid_was_fresh) {
        if (!fresh) { s_stale_since = nowm; s_quiet_logged = false; }
        ESP_LOGW(TAG, "grid reading %s -> meter reports %s",
                 fresh ? "fresh again" : "STALE",
                 fresh ? "real grid power" : "0 W (bridge; Deye holds)");
        s_grid_was_fresh = fresh;
    }

    if (!fresh && hold_cfg != MB_SLAVE_HOLD_FOREVER &&
        (uint32_t)(nowm - s_stale_since) > (uint32_t)hold_s * 1000u) {
        if (!s_quiet_logged) {
            ESP_LOGW(TAG, "grid reading stale for >%u s -- meter emulation going "
                          "SILENT so the Deye falls back to its own CT", (unsigned)hold_s);
            s_quiet_logged = true;
        }
        portENTER_CRITICAL(&s_mux);
        s_slave_quiet = true;
        s_stale_ms    = (uint32_t)(nowm - s_stale_since);
        s_skipped++;                            /* asked, deliberately not answered */
        s_hold_sent_ms = 0;
        portEXIT_CRITICAL(&s_mux);
        return;                                 /* no response at all */
    }
    portENTER_CRITICAL(&s_mux);
    s_slave_quiet = false;
    s_stale_ms    = fresh ? 0 : (uint32_t)(nowm - s_stale_since);
    portEXIT_CRITICAL(&s_mux);

    /* Manipulation expires on its own -- checked here, at the moment it would
     * take effect. Cleared in RAM only: an NVS write on this task would delay
     * an answer the Deye is waiting for, and the next start disables it in
     * flash anyway (load_manip). */
    bool manip_expired = false;
    portENTER_CRITICAL(&s_mux);
    if (s_manip.enabled &&
        (uint32_t)(nowm - s_manip_ms) > (uint32_t)MB_MANIP_MAX_S * 1000u) {
        s_manip.enabled = 0;
        manip_expired = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (manip_expired)
        ESP_LOGW(TAG, "phase manipulation ran for %d min -- switched OFF",
                 MB_MANIP_MAX_S / 60);

    float served_p[3], served_total;
    served_info_t info;
    compute_served(fresh, grid_w, NULL, NULL, served_p, &served_total, &info);

    uint8_t resp[260];
    int rn = sdm630_response(req, resp, served_p, served_total);
    if (rn > 0) {
        /* Only what the UART took has been said. A refused write used to be
         * booked like an answer -- including "hold correction sent". */
        if (uart_write_bytes(port, resp, rn) != rn) {
            portENTER_CRITICAL(&s_mux);
            s_st.bus[idx].errs++;
            portEXIT_CRITICAL(&s_mux);
            return;
        }
        const bool has_power = sdm630_has_power((uint16_t)((req[2] << 8) | req[3]),
                                                (uint16_t)((req[4] << 8) | req[5]));
        uint32_t sent_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if (!sent_ms) sent_ms = 1;                  /* 0 means "never" */
        portENTER_CRITICAL(&s_mux);
        s_st.bus[idx].polls++; s_st.bus[idx].a = served_total;
        s_answers++;
        s_answer_ms = sent_ms;
        /* What really went out, next to the preview modbus_rtu_get_served()
         * recomputes -- and whether the hold was part of it. Both only for
         * an answer that carried power registers: an answer to a frequency
         * request used to renew "hold correction sent" although nothing of
         * the correction was in it. Such an answer leaves the mark as it is;
         * it expires by itself (MB_HOLD_SENT_MAX_MS). */
        if (has_power) {
            s_sent_p[0] = served_p[0]; s_sent_p[1] = served_p[1]; s_sent_p[2] = served_p[2];
            s_sent_total = served_total;
            s_sent_fresh = fresh;
            s_sent_pw_ms = sent_ms;
            s_hold_sent_ms = (info.held && info.hold_applied) ? sent_ms : 0;
        }
        portEXIT_CRITICAL(&s_mux);
    }
}

/* ----------------------- Deye RTU master ----------------------------- */

/* After a timeout the answer may still be on its way. uart_flush_input()
 * before the NEXT request only drops what has already arrived; a frame that
 * lands a moment later was accepted as the reply to that next request (valid
 * CRC, same id and fc). Wait for the line to be quiet -- 50 ms is ~50 byte
 * times at 9600 baud -- before letting anyone transmit again. */
static void rtu_drain(int port)
{
    uint8_t junk[64];
    for (int i = 0; i < 10; i++) {                       /* at most ~500 ms */
        int n = uart_read_bytes(port, junk, sizeof(junk), pdMS_TO_TICKS(50));
        if (n <= 0) return;
    }
}

static int rtu_read(int port, uint8_t slave, uint16_t addr, uint16_t cnt, uint16_t *out)
{
    uint8_t req[8] = { slave, 0x03,
                       (uint8_t)(addr >> 8), (uint8_t)addr,
                       (uint8_t)(cnt >> 8),  (uint8_t)cnt };
    uint16_t c = crc16(req, 6);
    req[6] = (uint8_t)(c & 0xFF); req[7] = (uint8_t)(c >> 8);

    uart_flush_input(port);
    uart_write_bytes(port, req, 8);

    int explen = 3 + cnt * 2 + 2;
    uint8_t resp[260];
    if (explen > (int)sizeof(resp)) return -1;
    int got = uart_read_bytes(port, resp, explen, pdMS_TO_TICKS(400));
    if (got != explen) { rtu_drain(port); return -1; }
    if (resp[0] != slave || resp[1] != 0x03) return -2;
    if ((resp[explen - 2] | (resp[explen - 1] << 8)) != crc16(resp, explen - 2)) return -3;
    for (int i = 0; i < cnt; i++)
        out[i] = (uint16_t)((resp[3 + i * 2] << 8) | resp[3 + i * 2 + 1]);
    return 0;
}

/* FC16: write a single holding register (quantity = 1). The Deye accepts FC16
 * for setting registers (FC06 is not honoured). Returns 0 on OK (response
 * header verified). */
static int rtu_write(int port, uint8_t slave, uint16_t addr, uint16_t val)
{
    uint8_t req[11] = { slave, 0x10,
                        (uint8_t)(addr >> 8), (uint8_t)addr,
                        0x00, 0x01,            /* quantity = 1 register   */
                        0x02,                  /* byte count = 2          */
                        (uint8_t)(val >> 8), (uint8_t)val };
    uint16_t c = crc16(req, 9);
    req[9]  = (uint8_t)(c & 0xFF); req[10] = (uint8_t)(c >> 8);

    uart_flush_input(port);
    uart_write_bytes(port, req, 11);

    /* FC16 response: [id][0x10][addr_hi][addr_lo][qty_hi][qty_lo][crc_lo][crc_hi] */
    uint8_t resp[8];
    int got = uart_read_bytes(port, resp, 8, pdMS_TO_TICKS(400));
    if (got != 8) { rtu_drain(port); return -1; }
    if (resp[0] != slave || resp[1] != 0x10) return -2;
    if ((resp[6] | (resp[7] << 8)) != crc16(resp, 6)) return -3;
    /* The echo must name OUR register. A late echo of the previous write has
     * a valid CRC and the same id/fc -- without this check it counted as
     * success for a register that was never written. */
    if (memcmp(&resp[2], &req[2], 4) != 0) return -4;
    return 0;
}

/* Is `gen` still the bus configuration in force? Call under s_mux. */
static inline bool cfg_gen_current(uint32_t gen) { return gen == s_cfg_gen; }

/* Is the queued request still meant for the device that is configured NOW?
 * Its configuration number has to be the current one -- bus and slave id are
 * then the current control target by construction. They are compared all the
 * same: a request never goes to a device it does not name. Call under s_mux. */
static bool deye_req_target_ok(void)
{
    if (!cfg_gen_current(s_deye_req.gen)) return false;
    int b = mb_rtu_deye_bus_of(&s_cfg);
    return b >= 0 && s_deye_req.bus == b && s_deye_req.slave == s_cfg.bus[b].slave_id;
}

/* Answer the queued request with an error; nothing was sent for it. Call
 * under s_mux. */
static void deye_req_fail(int rc)
{
    s_deye_req.rc      = rc;
    s_deye_req.pending = false;
    s_deye_req.done    = true;
}

/* Serve a pending on-demand /deye request on this master bus, if any.
 *
 * `gen` is the configuration this pass of the bus task works by (bus_task):
 * the UART is set up for it. Before anything is sent, under the lock the
 * configuration changes under:
 *   - the request was queued under another configuration than the one in
 *     force: refused (MB_DEYE_REQ_ERR_TARGET). It does not go to "whatever
 *     is configured now" either -- its caller asked the device of then;
 *   - request and configuration agree, but this pass still works by an older
 *     copy (the change came during its poll): left queued. bus_task takes
 *     the current configuration next and comes back, one pass later;
 *   - all three agree: sent, to the slave id the REQUEST carries.
 * And at the hand-over: the answer goes to the request number that was sent
 * and to no other, and only while the configuration is still the one it was
 * sent under. */
static void serve_deye_req(int idx, int port, uint32_t gen)
{
    bool     is_write = false, send = false, refused = false;
    uint16_t addr = 0, cnt = 0, wval = 0;
    uint8_t  slave = 0;
    uint32_t seq = 0, rgen = 0;

    portENTER_CRITICAL(&s_mux);
    if (s_deye_req.pending) {
        if (!deye_req_target_ok()) {
            deye_req_fail(MB_DEYE_REQ_ERR_TARGET);
            refused = true;
        } else if (s_deye_req.bus == idx && cfg_gen_current(gen)) {
            is_write = s_deye_req.is_write;
            addr  = s_deye_req.addr;  cnt = s_deye_req.count; wval = s_deye_req.wval;
            slave = s_deye_req.slave; seq = s_deye_req.seq;   rgen = s_deye_req.gen;
            send  = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (refused)
        ESP_LOGW(TAG, "bus%d: Deye register request refused -- the bus configuration "
                      "changed since it was queued, nothing sent", idx);
    if (!send) return;

    uint16_t result[DEYE_REQ_MAX];
    int rc;
    if (is_write) {
        rc = rtu_write(port, slave, addr, wval);
    } else if (cnt == 0 || cnt > DEYE_REQ_MAX) {
        rc = -10;
    } else {
        rc = rtu_read(port, slave, addr, cnt, result);
    }

    bool late = false;
    portENTER_CRITICAL(&s_mux);
    /* The caller may have given up, and the NEXT one may already have queued
     * its request: this answer belongs to number `seq` and to nobody else.
     * ("Is anything waiting?" used to be the whole test.) */
    if (s_deye_req.pending && s_deye_req.seq == seq) {
        if (!cfg_gen_current(rgen)) {
            /* Reconfigured while the answer was on its way: it is the old
             * device's, like a poll round of the old configuration
             * (poll_deye). No data and no "written" for the caller. */
            rc   = MB_DEYE_REQ_ERR_TARGET;
            late = true;
        } else if (!is_write && rc == 0) {
            memcpy(s_deye_req.result, result, cnt * sizeof(uint16_t));
        }
        s_deye_req.rc      = rc;
        s_deye_req.pending = false;
        s_deye_req.done    = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (late)
        ESP_LOGW(TAG, "bus%d: answer to a Deye register request belongs to the "
                      "previous bus configuration -- dropped", idx);
}

/* Somebody outside this task is waiting for the bus (a browser on /deye, a
 * Modbus-TCP client, the self-test). Checked between the live blocks so their
 * round-trip never queues behind the rest of our own poll round. */
static inline bool bus_has_waiter(int idx)
{
    return s_deye_req.pending || s_txn[idx].pending || s_selftest_req;
}

/* Backoff for the three optional live blocks (grid / output / PV). They exist on
 * an SG04LP3, but a model with a different register map would answer nothing and
 * each miss costs a full 400 ms read timeout -- three of those per 2 s round is
 * dead air on a bus that also carries the /deye probe and the TCP bridge. After
 * five misses in a row, ask that block only every 30 s.
 * One set of counters for all buses, like s_live itself: the design assumes one
 * Deye. */
/* (Since the control bus became explicit -- modbus_rtu_deye_bus() -- only that
 * one bus polls the Deye at all, so "one set" is now exactly right.) */
#define LIVE_BLK_FAILS    5
#define LIVE_BLK_RETRY_MS 30000
static uint8_t s_blk_fail[3];
static int64_t s_blk_retry_us[3];

static bool live_blk_due(int b)
{
    return s_blk_fail[b] < LIVE_BLK_FAILS || esp_timer_get_time() >= s_blk_retry_us[b];
}

static void live_blk_done(int b, bool ok)
{
    if (ok) { s_blk_fail[b] = 0; return; }
    if (s_blk_fail[b] < 255) s_blk_fail[b]++;
    s_blk_retry_us[b] = esp_timer_get_time() + (int64_t)LIVE_BLK_RETRY_MS * 1000;
}

/* Read one optional live block into `r`, honouring the backoff and yielding to
 * anyone waiting for the bus. True when `r` holds fresh data. Skipping for a
 * waiter does NOT count as a miss -- nothing was asked. */
static bool live_read(int b, int idx, int port, uint8_t slave,
                      uint16_t addr, uint16_t cnt, uint16_t *r)
{
    if (bus_has_waiter(idx) || !live_blk_due(b)) return false;
    bool ok = (rtu_read(port, slave, addr, cnt, r) == 0);
    live_blk_done(b, ok);
    return ok;
}

/* Register scaling. Powers and currents can legitimately be negative, so they
 * are S16; voltages, frequency, SoC and the temperature never are -- reading
 * those as signed would only turn a garbled value into a plausible one. */
static inline float rs16(uint16_t v, float scale) { return (float)(int16_t)v * scale; }
static inline float ru16(uint16_t v, float scale) { return (float)v * scale; }

/* One poll round on a MASTER bus: the battery read that feeds the energy-flow
 * model, followed by the inverter's own live measurements for /api/deye/live.
 *
 * ~76 registers at 9600 baud are roughly 230 ms of the 2 s cadence. A block
 * that fails keeps its previous values (`blocks` says which ones are current),
 * and a failed battery read skips the rest of the round: three more 400 ms
 * timeouts would stall this task for over a second for nothing. */
/* Persist the long-term sums. At most every EFF_LT_SAVE_US from the poll loop
 * (a power cut loses at most that much), and forced from the shutdown handler
 * so a reboot or OTA loses nothing. Unchanged sums are not rewritten. */
static void eff_lt_save(bool force)
{
    mb_deye_eff_lt_t lt;
    portENTER_CRITICAL(&s_mux);
    lt = s_live.lt;
    portEXIT_CRITICAL(&s_mux);

    int64_t now = esp_timer_get_time();
    if (memcmp(&lt, &s_lt_saved, sizeof(lt)) == 0) return;
    if (!force && now - s_lt_saved_us < EFF_LT_SAVE_US) return;
    if (nvs_store_set_deye_eff(&lt, sizeof(lt)) == ESP_OK) {
        s_lt_saved    = lt;
        s_lt_saved_us = now;
    }
}

static void eff_curve_save(bool force);
static void eff_lt_shutdown(void) { eff_lt_save(true); eff_curve_save(true); }

/* A stored record that is not a set of finite, non-negative energies is
 * damage, not history -- start over rather than show nonsense forever. */
static void eff_lt_load(void)
{
    mb_deye_eff_lt_t lt = { 0 };
    if (nvs_store_get_deye_eff(&lt, sizeof(lt)) != ESP_OK) return;
    const double v[4] = { lt.dis_dc, lt.dis_ac, lt.chg_ac, lt.chg_dc };
    for (int i = 0; i < 4; i++)
        if (!isfinite(v[i]) || v[i] < 0.0) {
            ESP_LOGW(TAG, "long-term efficiency record damaged, starting over");
            return;
        }
    s_live.lt  = lt;
    s_lt_saved = lt;
    ESP_LOGI(TAG, "long-term efficiency: %.1f -> %.1f kWh out, %.1f -> %.1f kWh in",
             lt.dis_dc / 1000, lt.dis_ac / 1000, lt.chg_ac / 1000, lt.chg_dc / 1000);
}

int mb_eff_bin_of(float ac_w)
{
    int b = 0;
    while (b + 1 < MB_EFF_BINS && ac_w >= (float)MB_EFF_BIN_LO[b + 1]) b++;
    return b;
}

/* Add one counted round. Called under s_mux. */
static void eff_bin_add(mb_eff_bin_t *b, float in_w, float out_w, int64_t gap_us)
{
    double h = (double)gap_us / 3.6e9;
    b->in_wh  += (float)(in_w * h);
    b->out_wh += (float)((out_w > 0.0f ? out_w : 0.0f) * h);
    b->s      += (uint32_t)((gap_us + 500000) / 1000000);
    if (!s_curve.start) {
        time_t t = time(NULL);
        if (t > 1700000000) s_curve.start = (uint32_t)t;
    }
    s_curve_dirty = true;
}

/* Same contract as eff_lt_save(). The record is half a kilobyte in a small
 * partition, so it is written only when it changed -- and nvs_store refuses
 * the write when the partition is nearly full rather than starve the
 * settings (see nvs_store_set_deye_effc). */
static void eff_curve_save(bool force)
{
    mb_eff_curve_t c;                 /* ~0.5 kB; every caller has the stack */
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    bool due = s_curve_dirty && (force || now - s_curve_saved_us >= EFF_LT_SAVE_US);
    if (due) { c = s_curve; s_curve_dirty = false; }
    portEXIT_CRITICAL(&s_mux);
    if (!due) return;
    esp_err_t e = nvs_store_set_deye_effc(&c, sizeof(c));
    s_curve_saved_us = now;
    if (e != ESP_OK) {
        /* Retried on the next cadence, not on the next round. */
        ESP_LOGW(TAG, "efficiency curve not saved: %s", esp_err_to_name(e));
        portENTER_CRITICAL(&s_mux);
        s_curve_dirty = true;
        portEXIT_CRITICAL(&s_mux);
    }
}

/* A record of another layout, or with sums that are not finite and
 * non-negative, is discarded: the curve starts over instead of showing
 * nonsense forever. */
static void eff_curve_load(void)
{
    static mb_eff_curve_t c;
    memset(&c, 0, sizeof(c));
    if (nvs_store_get_deye_effc(&c, sizeof(c)) != ESP_OK) return;
    if (c.ver != MB_EFF_CURVE_VER || c.nbins != MB_EFF_BINS) {
        ESP_LOGW(TAG, "efficiency curve of another layout (v%u, %u bins), starting over",
                 c.ver, c.nbins);
        return;
    }
    const mb_eff_bin_t *all = c.dis;   /* dis, chg, idle are contiguous */
    for (int i = 0; i < 2 * MB_EFF_BINS + 1; i++)
        if (!isfinite(all[i].in_wh) || !isfinite(all[i].out_wh) ||
            all[i].in_wh < 0.0f || all[i].out_wh < 0.0f) {
            ESP_LOGW(TAG, "efficiency curve damaged, starting over");
            return;
        }
    s_curve = c;
    uint32_t sd = 0, sc = 0;
    for (int i = 0; i < MB_EFF_BINS; i++) { sd += c.dis[i].s; sc += c.chg[i].s; }
    ESP_LOGI(TAG, "efficiency curve: %u h discharge, %u h charge, %u h idle",
             (unsigned)(sd / 3600), (unsigned)(sc / 3600), (unsigned)(c.idle.s / 3600));
}

void modbus_rtu_get_eff_curve(mb_eff_curve_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    *out = s_curve;
    portEXIT_CRITICAL(&s_mux);
}

void modbus_rtu_reset_eff_curve(void)
{
    portENTER_CRITICAL(&s_mux);
    memset(&s_curve, 0, sizeof(s_curve));
    s_curve.ver   = MB_EFF_CURVE_VER;
    s_curve.nbins = MB_EFF_BINS;
    s_curve_dirty = true;
    portEXIT_CRITICAL(&s_mux);
    eff_curve_save(true);
}

/* Does a hold/lock show at the battery? Called once per poll round of the
 * control bus with the battery power just read (bat_ok = false: no reading).
 * Starts a clock while the battery discharges although a hold is requested;
 * past MB_HOLD_TOL_S that is reported (mb_hold_state_t.violated) and logged
 * once. Never changes what is served -- it only says what is observed. */
static void hold_watch(bool bat_ok, float bat_p)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    bool held = modbus_rtu_hold_active() || modbus_rtu_lock_active();
    bool warn = false;
    uint32_t for_s = 0;
    portENTER_CRITICAL(&s_mux);
    if (!held || !bat_ok || bat_p <= MB_HOLD_TOL_W) {
        s_hold_dis_ms = 0;
        s_hold_warned = false;
    } else {
        if (!s_hold_dis_ms) s_hold_dis_ms = now ? now : 1;
        for_s = (uint32_t)(now - s_hold_dis_ms) / 1000u;
        if (for_s > MB_HOLD_TOL_S && !s_hold_warned) { s_hold_warned = true; warn = true; }
    }
    portEXIT_CRITICAL(&s_mux);
    if (warn)
        ESP_LOGW(TAG, "battery hold/lock requested, but the Deye still discharges "
                      "%.0f W after %u s", bat_p, (unsigned)for_s);
}

static void cfg_lock(void);
static void cfg_unlock(void);

/* One poll round, asked by the configuration of generation `gen` (taken by
 * bus_task together with the slave id). The answers arrive up to 400 ms per
 * block later; the slave id may have been changed meanwhile (address A -> B).
 * What comes back then is a reading of A: it must not reappear as the fresh
 * state of the device that is configured NOW -- 80 % of A let a discharge
 * "down to 20 %" start on a B that stood at 15 %. So every place that hands
 * a result on compares the generation first, under the lock that
 * modbus_rtu_set_cfg() changes it under, and drops the round otherwise --
 * the same rule modbus_tcp follows (s_gc.gen). */
static void poll_deye(int idx, int port, uint8_t slave, uint32_t gen)
{
    mb_deye_live_t l;
    portENTER_CRITICAL(&s_mux);
    l = s_live;                    /* carry over the blocks that fail below */
    portEXIT_CRITICAL(&s_mux);
    l.blocks = 0;

    uint16_t r[32];

    /* ---- battery, 586..592 (the model's input; also shown on the page) ---- */
    int rc = rtu_read(port, slave, 586, 7, r);
    l.online = (rc == 0);

    /* Hand-over to modbus_tcp (energy flow, SoC source). That module has its
     * own lock, so the comparison and the call are tied together by the
     * configuration mutex: set_cfg holds it while it bumps the generation
     * and clears modbus_tcp's copy. */
    cfg_lock();
    portENTER_CRITICAL(&s_mux);
    bool current = cfg_gen_current(gen);
    portEXIT_CRITICAL(&s_mux);
    if (current) {
        /* The state of charge goes on as a percentage or as NAN, never as
         * the raw register (mb_deye_soc_pct); the power is valid either way. */
        if (rc == 0) modbus_tcp_set_rtu_deye((float)(int16_t)r[DEYE_PWR_REG - 586],
                                             mb_deye_soc_pct(r[DEYE_SOC_REG - 586]), true);
        /* FAILED, not "no such source": the Deye's share of the house
         * balance is unknown now, not 0 W (modbus_tcp_rtu_deye_failed). */
        else         modbus_tcp_rtu_deye_failed();
    }
    cfg_unlock();
    if (!current) {
        ESP_LOGW(TAG, "bus%d: answer belongs to the previous bus configuration -- dropped", idx);
        return;
    }

    if (rc == 0) {
#define RG(a) r[(a) - 586]
        /* Value and validity of the state of charge are separated HERE, at
         * the input: the read succeeded, but 0xFFFF or 101 in register 588 is
         * no percentage. The raw number used to go into the live record as
         * "65535 %" -- above every lower limit, so it released a discharge
         * step. NAN and bat_soc_ok = false instead; power, voltage, current
         * and temperature of the same answer are measurements all the same. */
        float soc    = mb_deye_soc_pct(RG(DEYE_SOC_REG));
        bool  soc_ok = mb_val_ok(soc);
        float w   = (float)(int16_t)RG(DEYE_PWR_REG);         /* +discharge */
        int64_t soc_us = esp_timer_get_time();
        portENTER_CRITICAL(&s_mux);
        if (!cfg_gen_current(gen)) {       /* changed since the check above */
            portEXIT_CRITICAL(&s_mux);
            return;
        }
        s_st.bus[idx].online = true; s_st.bus[idx].polls++;
        s_st.bus[idx].a = w; s_st.bus[idx].b = soc;           /* NAN: unknown */
        /* The measurement and its moment. A register that does not hold a
         * percentage is no measurement of the state of charge. */
        if (soc_ok) {
            s_soc_val = soc;
            s_soc_us  = soc_us ? soc_us : 1;       /* 0 means "never" */
        }
        portEXIT_CRITICAL(&s_mux);
        hold_watch(true, w);

        l.bat_temp = ru16(RG(586), 0.1f) - 100.0f;     /* raw*0.1-100 */
        l.bat_v    = ru16(RG(587), 0.01f);
        l.bat_soc    = soc;
        l.bat_soc_ok = soc_ok;
        l.bat_p    = w;
        l.bat_i    = rs16(RG(591), 0.02f);
        l.blocks  |= MB_DEYE_BLK_BAT;
#undef RG
    } else {
        portENTER_CRITICAL(&s_mux);
        s_st.bus[idx].online = false; s_st.bus[idx].errs++;
        if (cfg_gen_current(gen)) {
            s_live.online = false; s_live.blocks = 0;
            s_live.bat_soc_ok = false;     /* the number that is left is an old one */
        }
        portEXIT_CRITICAL(&s_mux);
        hold_watch(false, 0.0f);
        ESP_LOGW(TAG, "bus%d Deye RTU read failed (%d)", idx, rc);
        return;
    }

    /* ---- grid side, 598..625 ---- */
    if (live_read(0, idx, port, slave, 598, 28, r)) {
#define RG(a) r[(a) - 598]
        for (int k = 0; k < 3; k++) {
            l.grid_v[k]       = ru16(RG(598 + k), 0.1f);
            l.grid_inner_p[k] = rs16(RG(604 + k), 1.0f);
            l.grid_ct_p[k]    = rs16(RG(616 + k), 1.0f);
            l.grid_p[k]       = rs16(RG(622 + k), 1.0f);
        }
        l.grid_inner_total = rs16(RG(607), 1.0f);
        l.grid_ct_total    = rs16(RG(619), 1.0f);
        l.grid_total       = rs16(RG(625), 1.0f);
        l.grid_freq        = ru16(RG(609), 0.01f);
        l.blocks |= MB_DEYE_BLK_GRID;
#undef RG
    }

    /* ---- inverter output + load, 627..655 ---- */
    if (live_read(1, idx, port, slave, 627, 29, r)) {
#define RG(a) r[(a) - 627]
        /* NOTE the negation on the AC output. The Deye reports its inverter
         * power the other way round from its own battery register: while the
         * battery charges it delivers -2803 W on the AC side (i.e. it DRAWS
         * 2803 W) and -2220 W at the battery. One rule has to win, and the
         * useful one is "+ = power flowing INTO the inverter at this port",
         * which the battery register already follows (+ = discharge = out of
         * the battery, into the inverter). So flip the AC side once, here, and
         * every consumer sees the same convention:
         *     +  the inverter DRAWS on the AC side  (charging the battery)
         *     -  the inverter DELIVERS on the AC side (feeding house/grid)
         * The load and UPS registers are left as the Deye reports them -- see
         * the note in modbus_rtu.h. */
        for (int k = 0; k < 3; k++) {
            l.inv_v[k]  = ru16(RG(627 + k), 0.1f);
            l.inv_i[k]  = rs16(RG(630 + k), 0.01f);
            l.inv_p[k]  = -rs16(RG(633 + k), 1.0f);
            l.ups_p[k]  = rs16(RG(640 + k), 1.0f);
            l.load_v[k] = ru16(RG(644 + k), 0.1f);
            l.load_i[k] = rs16(RG(647 + k), 0.01f);
            l.load_p[k] = rs16(RG(650 + k), 1.0f);
        }
        l.inv_total  = -rs16(RG(636), 1.0f);
        l.inv_freq   = ru16(RG(638), 0.01f);
        l.ups_total  = rs16(RG(643), 1.0f);
        l.load_total = rs16(RG(653), 1.0f);
        l.load_freq  = ru16(RG(655), 0.01f);
        l.blocks |= MB_DEYE_BLK_OUT;
#undef RG
    }

    /* ---- PV strings, 672..683 ---- */
    if (live_read(2, idx, port, slave, 672, 12, r)) {
#define RG(a) r[(a) - 672]
        l.pv_total = 0.0f;
        for (int k = 0; k < 4; k++) {
            l.pv_p[k]   = ru16(RG(672 + k),     1.0f);
            l.pv_v[k]   = ru16(RG(676 + 2 * k), 0.1f);
            l.pv_i[k]   = ru16(RG(677 + 2 * k), 0.1f);
            l.pv_total += l.pv_p[k];
        }
        l.blocks |= MB_DEYE_BLK_PV;
#undef RG
    }

    /* ---- battery energy counters, 516..519 (see mb_deye_live_t) ----
     * They move by 0.1 kWh at most every few minutes; every 30 s is plenty
     * and keeps the round short. Skipped, not delayed, while someone waits
     * for the bus. */
    int64_t ectr_now = esp_timer_get_time();
    if (!bus_has_waiter(idx) &&
        (!s_ectr_try_us || ectr_now - s_ectr_try_us >= (int64_t)MB_DEYE_ECTR_POLL_MS * 1000)) {
        s_ectr_try_us = ectr_now;
        if (rtu_read(port, slave, 516, 4, r) == 0) {
            uint32_t ms  = (uint32_t)(ectr_now / 1000);
            uint32_t chg = ((uint32_t)r[1] << 16) | r[0];
            uint32_t dis = ((uint32_t)r[3] << 16) | r[2];
            portENTER_CRITICAL(&s_mux);
            if (!cfg_gen_current(gen)) {   /* another inverter's counters */
                portEXIT_CRITICAL(&s_mux);
                return;
            }
            uint32_t pc = s_ectr_chg.val, pd = s_ectr_dis.val;
            bool okc = energy_ctr_feed(&s_ectr_chg, chg, ms, 10.0);
            bool okd = energy_ctr_feed(&s_ectr_dis, dis, ms, 10.0);
            portEXIT_CRITICAL(&s_mux);
            if (!okc || !okd)
                ESP_LOGW(TAG, "Deye battery counters jumped %lu/%lu -> %lu/%lu -- discarded",
                         (unsigned long)pc, (unsigned long)pd,
                         (unsigned long)chg, (unsigned long)dis);
        }
    }

    /* ---- conversion energy (see mb_deye_live_t) ----
     * Only rounds with all three blocks fresh count, and a gap of more than
     * EFF_GAP_MAX_US (bus outage, backoff) is skipped instead of being filled
     * with whatever the last round said. Which bucket a round goes into is
     * decided by the BATTERY, because that is the question: what comes out of
     * the battery, and what of it arrives on the AC side.
     *   discharging: in = bat + PV, out = AC delivered (0 if it draws instead;
     *                then the battery only feeds standby, which is loss too)
     *   charging from AC: in = AC drawn, out = what reaches the battery
     *                beyond PV. PV-only charging is a DC-DC path, not the
     *                inverter's conversion, and is left out.
     *
     * The battery register lags the AC one by several seconds whenever the
     * power changes (seen: -8229 W at the battery next to 841 W on the AC side,
     * held for three rounds), so a single round can claim 98 % or 900 %. A
     * round only counts when it is STEADY -- both sides within EFF_STEADY_W
     * (or 5 %) of the previous round -- and PLAUSIBLE: no more out than in,
     * plus 2 % measurement slack. The steadiness test alone would let a frozen
     * inconsistent pair through, the plausibility test alone would clip only
     * the high readings and pull the average down. Skipped rounds just drop
     * out of both sums, which leaves the ratio intact. */
    const uint8_t need = MB_DEYE_BLK_BAT | MB_DEYE_BLK_OUT | MB_DEYE_BLK_PV;
    int64_t now_us = esp_timer_get_time();
    l.eff_ok = false;

    /* A battery held at 100 % for EFF_FULL_HOLD_US restarts the discharge
     * pair, once per full period: the next discharge is then measured from a
     * defined start. A dip below 100 % re-arms it. */
    bool full_reset = false;
    portENTER_CRITICAL(&s_mux);
    if (!l.bat_soc_ok) {
        /* No state of charge this round: neither "full" nor a dip below it,
         * the count stands as it is. (The raw 65535 counted as full here.) */
    } else if (l.bat_soc >= 100.0f) {
        if (!s_full_since_us) s_full_since_us = now_us;
        if (!s_full_done && now_us - s_full_since_us >= EFF_FULL_HOLD_US) {
            l.e_dis_dc = l.e_dis_ac = 0.0;
            s_eff_dis_t0_us = now_us;
            s_eff_dis_full  = true;
            s_full_done     = true;
            full_reset      = true;
        }
    } else {
        s_full_since_us = 0;
        s_full_done     = false;
    }
    portEXIT_CRITICAL(&s_mux);
    if (full_reset) ESP_LOGI(TAG, "battery full for 60 min -> discharge efficiency restarted");
    if ((l.blocks & need) == need) {
        float dc = l.bat_p + l.pv_total;   /* + = DC side feeds the inverter */
        float ac = -l.inv_total;           /* + = inverter delivers on AC   */
        int64_t gap = now_us - s_eff_us;
        bool steady = s_eff_us
            && fabsf(l.bat_p - s_eff_prev_bat) <= fmaxf(EFF_STEADY_W, 0.05f * fabsf(l.bat_p))
            && fabsf(ac - s_eff_prev_ac)       <= fmaxf(EFF_STEADY_W, 0.05f * fabsf(ac));
        if (steady && gap > 0 && gap < EFF_GAP_MAX_US) {
            double h = (double)gap / 3.6e9;
            if (l.bat_p > 0.0f && ac <= dc * 1.02f + 20.0f) {
                l.e_dis_dc  += dc * h;
                l.e_dis_ac  += (ac > 0.0f ? ac : 0.0f) * h;
                l.lt.dis_dc += dc * h;
                l.lt.dis_ac += (ac > 0.0f ? ac : 0.0f) * h;
                l.eff_ok = true;
                portENTER_CRITICAL(&s_mux);
                if (cfg_gen_current(gen))
                    eff_bin_add(ac < MB_EFF_IDLE_W ? &s_curve.idle : &s_curve.dis[mb_eff_bin_of(ac)],
                                dc, ac, gap);
                portEXIT_CRITICAL(&s_mux);
            } else if (l.bat_p < 0.0f && ac < 0.0f && dc < 0.0f
                       && -dc <= -ac * 1.02f + 20.0f) {
                l.e_chg_ac  += -ac * h;
                l.e_chg_dc  += -dc * h;
                l.lt.chg_ac += -ac * h;
                l.lt.chg_dc += -dc * h;
                l.eff_ok = true;
                /* A trickle from the AC side is no point of the curve. */
                if (-ac >= MB_EFF_IDLE_W) {
                    portENTER_CRITICAL(&s_mux);
                    if (cfg_gen_current(gen))
                        eff_bin_add(&s_curve.chg[mb_eff_bin_of(-ac)], -ac, -dc, gap);
                    portEXIT_CRITICAL(&s_mux);
                }
            }
            /* Date the long-term sums once the clock is known (NTP). */
            if (l.eff_ok && !l.lt.start) {
                time_t t = time(NULL);
                if (t > 1700000000) l.lt.start = (int64_t)t;
            }
        }
        s_eff_us       = now_us;
        s_eff_prev_bat = l.bat_p;
        s_eff_prev_ac  = ac;
    } else {
        s_eff_us = 0;
    }

    l.valid = true;
    l.rounds++;
    portENTER_CRITICAL(&s_mux);
    /* The whole round was asked of a device that is no longer the configured
     * one: none of it becomes the live state (set_cfg has just blanked it). */
    if (!cfg_gen_current(gen)) {
        portEXIT_CRITICAL(&s_mux);
        s_eff_us = 0;              /* and no energy is integrated across the change */
        return;
    }
    /* `l` was copied from s_live at the top of this round; a reset that came
     * in since then must not be undone by writing the old sums back. */
    if (s_eff_reset) {
        l.e_dis_dc = l.e_dis_ac = l.e_chg_ac = l.e_chg_dc = 0.0;
        s_eff_reset = false;
    }
    s_live    = l;
    s_live_ms = (uint32_t)(esp_timer_get_time() / 1000);
    portEXIT_CRITICAL(&s_mux);
}

/* ------------------- TCP <-> RTU bridge back-end ---------------------- */

/* Read exactly n bytes, bounded by an absolute deadline (esp_timer us). */
static int rtu_read_exact(int port, uint8_t *dst, int n, int64_t deadline)
{
    int got = 0;
    while (got < n) {
        int64_t left = deadline - esp_timer_get_time();
        if (left <= 0) return -1;
        int r = uart_read_bytes(port, dst + got, n - got,
                                pdMS_TO_TICKS((uint32_t)(left / 1000) + 1));
        if (r <= 0) return -1;
        got += r;
    }
    return got;
}

/* Run one arbitrary RTU request and return the response ADU without its CRC.
 *
 * RTU has no length prefix, so the response size has to be derived from the
 * function code -- that is the whole reason this cannot just be a byte pipe:
 *   FC 01/02/03/04/23 -> [id][fc][bytecount][data..][crc]  (length in byte 2)
 *   FC 05/06/15/16    -> [id][fc][addr][value|qty][crc]    (always 8 bytes)
 *   fc | 0x80         -> [id][fc][exception][crc]          (always 5 bytes)
 * An exception response is a VALID answer and is passed back to the TCP client
 * verbatim -- the inverter refusing a register is the client's business.
 *
 * `req` and `resp` must BOTH be MB_RTU_ADU_MAX bytes -- spelled as [static ...]
 * so the compiler rejects a smaller buffer: the CRC is appended into `req` in
 * place and the answer is received straight into `resp`. Scratch copies would
 * cost 512 B of stack on the bus task, which also runs the Deye poll and the
 * Eastron emulation -- not worth it for two memcpys. */
static int rtu_raw(int port, uint8_t req[static MB_RTU_ADU_MAX], int req_len,
                   uint8_t resp[static MB_RTU_ADU_MAX], uint32_t tmo_ms)
{
    if (req_len < 2 || req_len + 2 > MB_RTU_ADU_MAX) return -10;

    uint16_t c = crc16(req, req_len);
    req[req_len]     = (uint8_t)(c & 0xFF);
    req[req_len + 1] = (uint8_t)(c >> 8);

    uart_flush_input(port);
    if (uart_write_bytes(port, req, req_len + 2) != req_len + 2) return -11;

    int64_t deadline = esp_timer_get_time() + (int64_t)tmo_ms * 1000;
    int     got;

    if (rtu_read_exact(port, resp, 2, deadline) < 0) { rtu_drain(port); return -12; }  /* timeout */
    got = 2;

    int body;                       /* bytes still outstanding after the header */
    if (resp[1] & 0x80) {
        body = 3;                                   /* exception code + CRC     */
    } else switch (resp[1]) {
    case 0x01: case 0x02: case 0x03: case 0x04: case 0x17:
        if (rtu_read_exact(port, resp + 2, 1, deadline) < 0) { rtu_drain(port); return -12; }
        got  = 3;
        body = resp[2] + 2;                         /* data + CRC               */
        break;
    case 0x05: case 0x06: case 0x0F: case 0x10:
        body = 6;                                   /* addr + qty/value + CRC   */
        break;
    default:
        return -13;                                 /* unframeable function     */
    }
    if (got + body > MB_RTU_ADU_MAX) return -14;
    if (rtu_read_exact(port, resp + got, body, deadline) < 0) { rtu_drain(port); return -12; }
    got += body;

    if ((resp[got - 2] | (resp[got - 1] << 8)) != crc16(resp, got - 2)) return -15;
    if (resp[0] != req[0]) return -16;              /* answer from another id   */
    if ((resp[1] & 0x7F) != req[1]) return -17;     /* answer to another request */

    return got - 2;                                 /* strip CRC                */
}

static inline bool bus_can_gw_nolock(int bus);

/* A parked bridge request that may no longer be sent is answered at once,
 * with MB_RTU_TXN_ERR_CFG and without a byte on the wire: it was parked
 * under another bus configuration than the one in force, or its bus is no
 * bridge bus any more (switched off, made a slave -- there an injected frame
 * would collide with the Deye's own polling). Called by every pass of the
 * bus task, so also on a bus that do_master() no longer runs on. True when
 * a request was refused. */
static bool txn_refuse_stale(int idx)
{
    rtu_txn_t *t = &s_txn[idx];
    bool refused = false;
    portENTER_CRITICAL(&s_mux);
    if (t->pending && !(cfg_gen_current(t->gen) && bus_can_gw_nolock(idx))) {
        t->rc      = MB_RTU_TXN_ERR_CFG;
        t->pending = false;
        refused    = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (refused) {
        if (t->done) xSemaphoreGive(t->done);
        ESP_LOGW(TAG, "bus%d: bridge request refused -- the bus configuration changed "
                      "since it was parked, nothing sent", idx);
    }
    return refused;
}

/* Serve a parked bridge request on this bus, if one is waiting. `gen` is the
 * configuration this pass works by; with an older copy than the one in force
 * the request stays parked for the next pass, like a Deye request
 * (serve_deye_req). The answer is handed to the request number that was
 * sent: a caller that gave up and a next one that parked meanwhile do not
 * get it. */
static void serve_txn(int idx, int port, uint32_t gen)
{
    rtu_txn_t *t = &s_txn[idx];
    if (txn_refuse_stale(idx)) return;

    uint32_t seq = 0;
    bool send = false;
    portENTER_CRITICAL(&s_mux);
    if (t->pending && cfg_gen_current(gen)) {
        seq  = t->seq;
        send = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!send) return;

    int rc = rtu_raw(port, t->req, t->req_len, t->resp, t->timeout_ms);

    bool mine;
    portENTER_CRITICAL(&s_mux);
    mine = t->pending && t->seq == seq;
    if (mine) {
        t->rc      = rc;
        t->pending = false;
    }
    portEXIT_CRITICAL(&s_mux);
    if (mine && t->done) xSemaphoreGive(t->done);
}

static void do_master(int idx, int port, const mb_rtu_bus_cfg_t *c, uint32_t gen)
{
    /* Only the control bus IS the Deye (modbus_rtu_deye_bus). A second
     * master serves the bridge below and nothing else: it must neither pick
     * up the global Deye request -- write on one bus, read-back on the other
     * -- nor feed its own readings into the one set of live values. */
    const bool ctrl = (modbus_rtu_deye_bus() == idx);

    /* Requests jump the poll (below) -- but not for ever. A browser on /deye
     * or a bridge client that keeps the queue filled used to keep the poll
     * from ever coming round: the state of charge froze, and with it
     * everything that watches a limit by it. Once the poll is overdue by
     * DEYE_POLL_STARVE_MS it goes first, once. It costs the waiter one short
     * read: poll_deye() itself skips the optional blocks while someone
     * waits for the bus. */
    if (ctrl && esp_timer_get_time() >= s_next_poll_us[idx] + (int64_t)DEYE_POLL_STARVE_MS * 1000 &&
        (s_deye_req.pending || s_txn[idx].pending)) {
        s_next_poll_us[idx] = esp_timer_get_time() + DEYE_POLL_MS * 1000;
        poll_deye(idx, port, c->slave_id, gen);
    }

    /* Serve an on-demand /deye read/write first if one is queued (skip the
     * regular battery read this cycle; it resumes next loop). NOT with
     * c->slave_id: `c` is the copy this pass started with, and the poll
     * above may have taken long enough for the id to be switched and a new
     * request -- for the new device -- to be queued meanwhile. The request
     * names its own target, and serve_deye_req() holds it against the
     * configuration in force. */
    if (ctrl && s_deye_req.pending) { serve_deye_req(idx, port, gen); return; }

    /* Then a parked TCP-bridge request. Both jump the poll cadence so a
     * Modbus-TCP client sees gateway-typical latency, not multi-second waits. */
    if (s_txn[idx].pending) { serve_txn(idx, port, gen); return; }

    /* The poll cadence is a DEADLINE, not "once per loop": serving a request
     * returns from here, so a loop-counted poll would fire again immediately
     * afterwards and a 5 Hz bridge client would multiply the Deye's own RS485
     * traffic tenfold -- on the bus that carries the control path. */
    if (ctrl && esp_timer_get_time() >= s_next_poll_us[idx]) {
        s_next_poll_us[idx] = esp_timer_get_time() + DEYE_POLL_MS * 1000;
        poll_deye(idx, port, c->slave_id, gen);
        eff_lt_save(false);
        eff_curve_save(false);
    }
    if (!ctrl) {
        /* Not polled by us: say so instead of showing an old reading. */
        portENTER_CRITICAL(&s_mux);
        s_st.bus[idx].online = false;
        s_st.bus[idx].a = s_st.bus[idx].b = 0;
        portEXIT_CRITICAL(&s_mux);
    }

    /* Break the poll interval early for a self-test or a queued /deye or
     * TCP-bridge request. A bridged bus is checked every 20 ms so a Modbus-TCP
     * client polling once a second does not spend most of its round-trip
     * waiting for this loop to notice; without the bridge there is nothing to
     * notice quickly, so stay at 100 ms and keep this priority-5 task (above
     * LVGL) at 10 wakeups/s instead of 50. */
    const int step = modbus_rtu_bus_can_gateway(idx) ? 20 : 100;
    for (int i = 0; i < DEYE_POLL_MS / step && !s_selftest_req &&
                    !(ctrl && s_deye_req.pending) && !s_txn[idx].pending; i++)
        vTaskDelay(pdMS_TO_TICKS(step));
}

/* ----------------------- Self-test ------------------------------------ */

/* The MASTER bus sends a Modbus FC03 request carrying the SLAVE bus's id; the
 * slave task, running normally, picks it up and responds. Which bus is which
 * comes from the configuration -- it used to be hard-wired to "bus 1 sends,
 * bus 0 answers", which is exactly backwards on a device configured the other
 * way round (bus 0 master, bus 1 slave, the layout in use here). The test then
 * transmitted onto the bus the Deye is actively polling -- a collision on the
 * live control bus -- and asked for the Deye's own id, so it could only ever
 * report FAIL. modbus_rtu_selftest_start() refuses the request unless a real
 * master/slave pair exists, so by the time we get here the roles are sound
 * -- and selftest_take() has made sure they still are. `seq` is the number of
 * the test this run belongs to: its result is stored for that test only. */
static void do_selftest(int port, uint8_t slave_id, uint32_t seq)
{
    mb_rtu_selftest_result_t res = { .state = MB_RTU_SELFTEST_FAIL, .latency_ms = -1 };

    /* FC03: read 2 registers at address 0 (SDM630 Phase-1 voltage). */
    uint8_t req[8] = { slave_id, 0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00 };
    uint16_t c = crc16(req, 6);
    req[6] = (uint8_t)(c & 0xFF);
    req[7] = (uint8_t)(c >> 8);

    uart_flush_input(port);
    int64_t t0 = esp_timer_get_time();
    uart_write_bytes(port, req, 8);

    /* Expected response: [id][0x03][0x04][b0..b3][b4..b7][crclo][crchi] = 9 bytes */
    uint8_t resp[9];
    int got = uart_read_bytes(port, resp, sizeof(resp), pdMS_TO_TICKS(500));
    res.latency_ms = (int32_t)((esp_timer_get_time() - t0) / 1000);

    if (got != 9) {
        snprintf(res.error, sizeof(res.error), "Timeout: %d/9 Bytes empfangen", got);
    } else {
        uint16_t calc = crc16(resp, 7);
        uint16_t recv = (uint16_t)(resp[7] | (resp[8] << 8));
        if (calc != recv) {
            snprintf(res.error, sizeof(res.error),
                     "CRC-Fehler: erw.=%04X got=%04X", calc, recv);
        } else if (resp[0] != slave_id || resp[1] != 0x03 || resp[2] != 0x04) {
            snprintf(res.error, sizeof(res.error),
                     "Ungueltige Antwort: id=%02X fc=%02X cnt=%02X",
                     resp[0], resp[1], resp[2]);
        } else {
            res.state = MB_RTU_SELFTEST_PASS;
        }
    }

    ESP_LOGI(TAG, "selftest: %s (%ldms)%s%s",
             res.state == MB_RTU_SELFTEST_PASS ? "PASS" : "FAIL",
             (long)res.latency_ms,
             res.state != MB_RTU_SELFTEST_PASS ? " - " : "",
             res.state != MB_RTU_SELFTEST_PASS ? res.error : "");

    portENTER_CRITICAL(&s_mux);
    /* A test started again meanwhile waits for ITS run, not for this one. */
    if (s_selftest_seq == seq) s_selftest_result = res;
    portEXIT_CRITICAL(&s_mux);
}

/* Is the queued self-test this bus's to run, now? Like every queued request
 * it is bound to what it was checked for (modbus_rtu_selftest_start): the
 * asking bus, the id asked for and the bus configuration. A configuration
 * changed since then ends the test as FAILED with nothing sent -- the pair
 * may be gone, and a frame on what has become the slave bus would land in
 * the middle of the Deye's polling. With an older copy of the configuration
 * than the one in force (`gen`) the test waits for the next pass. */
static bool selftest_take(int idx, uint32_t gen, uint8_t *slave, uint32_t *seq)
{
    bool run = false, stale = false;
    portENTER_CRITICAL(&s_mux);
    if (s_selftest_req) {
        if (!cfg_gen_current(s_selftest_gen)) {
            s_selftest_req = false;
            s_selftest_result.state      = MB_RTU_SELFTEST_FAIL;
            s_selftest_result.latency_ms = -1;
            snprintf(s_selftest_result.error, sizeof(s_selftest_result.error),
                     "Konfiguration ge\xc3\xa4ndert -- Test nicht gesendet");
            stale = true;
        } else if (s_selftest_bus == idx && cfg_gen_current(gen) &&
                   s_cfg.bus[idx].enabled && s_cfg.bus[idx].role == MB_RTU_MASTER) {
            s_selftest_req = false;
            *slave = s_selftest_slave;
            *seq   = s_selftest_seq;
            run    = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    if (stale) ESP_LOGW(TAG, "selftest dropped: the bus configuration changed since it was started");
    return run;
}

/* ------------------------- per-bus task ------------------------------ */

static void bus_task(void *arg)
{
    int idx  = (int)(intptr_t)arg;
    int port = BUS_HW[idx].uart, tx = BUS_HW[idx].tx, rx = BUS_HW[idx].rx;
    uint32_t applied_baud = 0;
    bool     installed    = false;

    for (;;) {
        /* The configuration and its generation, as one: what this round asks
         * by, and the number its results are checked against (poll_deye). */
        mb_rtu_cfg_t all;
        uint32_t gen;
        portENTER_CRITICAL(&s_mux);
        all = s_cfg;
        gen = s_cfg_gen;
        portEXIT_CRITICAL(&s_mux);
        mb_rtu_bus_cfg_t c = all.bus[idx];

        if (!installed || c.baud != applied_baud) {
            uart_setup(port, tx, rx, c.baud ? c.baud : 9600);
            uart_flush_input(port);
            applied_baud = c.baud;
            installed = true;
        }

        portENTER_CRITICAL(&s_mux);
        s_st.bus[idx].running = c.enabled;
        s_st.bus[idx].role    = c.role;
        portEXIT_CRITICAL(&s_mux);

        /* Requests that were queued for a configuration that is gone get
         * their answer here, on every pass and on every bus -- also one that
         * is switched off or a slave now and never reaches do_master(). */
        txn_refuse_stale(idx);

        /* Self-test: whichever bus is the enabled MASTER sends, the enabled
         * SLAVE answers out of its normal loop. Checked here and not by index,
         * and only for an enabled bus -- the old `idx == 1` sat in front of the
         * enabled check and would transmit on a bus that is switched off.
         * The pair was validated in modbus_rtu_selftest_start(); the test is
         * bound to that validation (selftest_take): it runs on the bus and
         * for the id found THEN, and not at all once the configuration has
         * changed. It used to go by this pass's copy of the role and by
         * whatever id the other bus had at the moment it ran. */
        uint8_t st_slave = 0;
        uint32_t st_seq = 0;
        if (s_selftest_req && selftest_take(idx, gen, &st_slave, &st_seq)) {
            do_selftest(port, st_slave, st_seq);
            continue;
        }

        if (!c.enabled) { vTaskDelay(pdMS_TO_TICKS(200)); continue; }

        if (c.role == MB_RTU_SLAVE) do_slave(idx, port, &c);
        else                        do_master(idx, port, &c, gen);
    }
}

/* ----------------------------- public -------------------------------- */

const char *modbus_rtu_role_name(uint8_t role)
{
    return role == MB_RTU_SLAVE ? "Slave (Eastron)" : "Master (Deye)";
}

int modbus_rtu_get_grid_setpoint(void) { return s_grid_sp; }

void modbus_rtu_set_hold(uint32_t for_s)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (for_s > 3600) for_s = 3600;
    uint32_t until = for_s ? now + for_s * 1000u : 0;
    if (for_s && !until) until = 1;                 /* 0 means "off" */
    if ((s_hold_until_ms != 0) != (until != 0))
        ESP_LOGI(TAG, "battery HOLD %s", until ? "on" : "off");
    s_hold_until_ms = until;
}

bool modbus_rtu_hold_active(void)
{
    uint32_t until = s_hold_until_ms;
    return until && (int32_t)(until - (uint32_t)(esp_timer_get_time() / 1000)) > 0;
}

/* The operator's lock: the same hold as the energy manager's, from a second
 * source, so neither can lift the other's. */
void modbus_rtu_set_lock(uint32_t for_s)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if (for_s > 3600) for_s = 3600;
    uint32_t until = for_s ? now + for_s * 1000u : 0;
    if (for_s && !until) until = 1;
    if ((s_lock_until_ms != 0) != (until != 0))
        ESP_LOGI(TAG, "battery LOCK %s", until ? "on" : "off");
    s_lock_until_ms = until;
}

bool modbus_rtu_lock_active(void)
{
    uint32_t until = s_lock_until_ms;
    return until && (int32_t)(until - (uint32_t)(esp_timer_get_time() / 1000)) > 0;
}

const char *modbus_rtu_hold_why_text(uint8_t why)
{
    switch (why) {
    case MB_HOLD_WHY_NO_SLAVE:   return "kein Bus im Z\xc3\xa4hler-Modus";
    case MB_HOLD_WHY_NOT_POLLED: return "der Deye fragt den Z\xc3\xa4hler nicht ab";
    case MB_HOLD_WHY_GRID_STALE: return "kein frischer Netzmesswert";
    case MB_HOLD_WHY_NO_OUTPUT:  return "kein aktueller Ausgangswert des Deye";
    default:                     return "";
    }
}

void modbus_rtu_get_hold_state(mb_hold_state_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->bat_w = NAN;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    out->requested = modbus_rtu_hold_active() || modbus_rtu_lock_active();
    bool grid_fresh = modbus_tcp_grid_w_fresh(NULL, MB_CTRL_MAX_AGE_MS);

    bool slave = false, out_ok, bat_ok;
    uint32_t sent_ms, dis_ms;
    float bat_p;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < MB_RTU_BUSES; i++)
        if (s_cfg.bus[i].enabled && s_cfg.bus[i].role == MB_RTU_SLAVE) slave = true;
    bool live_fresh = s_live.valid && s_live.online && (uint32_t)(now - s_live_ms) < 6000;
    out_ok  = live_fresh && (s_live.blocks & MB_DEYE_BLK_OUT);
    bat_ok  = live_fresh && (s_live.blocks & MB_DEYE_BLK_BAT);
    bat_p   = s_live.bat_p;
    sent_ms = s_hold_sent_ms;
    dis_ms  = s_hold_dis_ms;
    portEXIT_CRITICAL(&s_mux);

    if (bat_ok) out->bat_w = bat_p;
    if (!out->requested) return;

    out->sent = sent_ms && (uint32_t)(now - sent_ms) <= MB_HOLD_SENT_MAX_MS;
    if (!out->sent)
        out->why = !slave      ? MB_HOLD_WHY_NO_SLAVE
                 : !grid_fresh ? MB_HOLD_WHY_GRID_STALE
                 : !out_ok     ? MB_HOLD_WHY_NO_OUTPUT
                 :               MB_HOLD_WHY_NOT_POLLED;

    if (!bat_ok) {
        out->effect = MB_HOLD_EFFECT_UNKNOWN;
    } else if (bat_p <= MB_HOLD_TOL_W) {
        out->effect = MB_HOLD_EFFECT_OK;
    } else {
        out->discharge_s = dis_ms ? (uint32_t)(now - dis_ms) / 1000u : 0;
        out->violated    = out->discharge_s > MB_HOLD_TOL_S;
        out->effect      = out->violated ? MB_HOLD_EFFECT_NONE : MB_HOLD_EFFECT_PENDING;
    }
}

/* The setpoint shifts what the inverter is told the grid does, so a runaway
 * value here is a runaway inverter. The web form already refuses anything
 * beyond +-30 kW; the module itself accepted any int -- also straight from
 * NVS at boot, where a corrupted record would have been applied silently. */
#define MB_GRID_SP_MAX_W 30000
static int clamp_grid_sp(int w)
{
    if (w >  MB_GRID_SP_MAX_W) return  MB_GRID_SP_MAX_W;
    if (w < -MB_GRID_SP_MAX_W) return -MB_GRID_SP_MAX_W;
    return w;
}

void modbus_rtu_set_grid_setpoint(int w)
{
    w = clamp_grid_sp(w);
    s_grid_sp = w;
    nvs_store_set_grid_sp(w);
}

const char *modbus_rtu_phase_mode_name(uint8_t mode)
{
    switch (mode) {
    case MB_PH_OFFSET: return "offset";
    case MB_PH_ABS:    return "absolut";
    case MB_PH_SCALE:  return "skalieren";
    default:           return "aus";
    }
}

void modbus_rtu_get_manip(mb_manip_cfg_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    *out = s_manip;
    portEXIT_CRITICAL(&s_mux);
}

uint32_t modbus_rtu_manip_left_s(void)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    uint32_t left = 0;
    portENTER_CRITICAL(&s_mux);
    if (s_manip.enabled) {
        uint32_t age = (now - s_manip_ms) / 1000u;
        left = (age >= MB_MANIP_MAX_S) ? 0 : (uint32_t)MB_MANIP_MAX_S - age;
    }
    portEXIT_CRITICAL(&s_mux);
    return left;
}

esp_err_t modbus_rtu_set_manip(const mb_manip_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    mb_manip_cfg_t m = *cfg;
    clamp_manip(&m);
    esp_err_t e = nvs_store_set_mb_manip(&m, sizeof(m));
    portENTER_CRITICAL(&s_mux);
    bool was_on = s_manip.enabled;
    s_manip = m;                 /* apply immediately, even if NVS refused */
    if (m.enabled && !was_on) s_manip_ms = (uint32_t)(esp_timer_get_time() / 1000);
    portEXIT_CRITICAL(&s_mux);
    ESP_LOGW(TAG, "phase manipulation %s: L1=%s/%.0f L2=%s/%.0f L3=%s/%.0f",
             m.enabled ? "ON" : "off",
             modbus_rtu_phase_mode_name(m.ph[0].mode), m.ph[0].value,
             modbus_rtu_phase_mode_name(m.ph[1].mode), m.ph[1].value,
             modbus_rtu_phase_mode_name(m.ph[2].mode), m.ph[2].value);
    return e;
}

/* Snapshot of the inverter's own live measurements. `age_ms` counts from the
 * last successful poll round, so the page can grey the values out when the
 * master bus goes quiet. */
void modbus_rtu_get_deye_live(mb_deye_live_t *out)
{
    if (!out) return;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    *out = s_live;
    out->age_ms = s_live_ms ? (uint32_t)(now - s_live_ms) : 0;
    /* "Online" is a statement about NOW. It was only ever cleared by a read
     * that failed -- a round that never came left it standing. */
    if (out->online && out->age_ms > MB_DEYE_ONLINE_MAX_AGE_MS) {
        out->online = false;
        out->blocks = 0;
    }
    /* bat_soc_ok says "measured in a round that still counts", so that a
     * consumer needs this one flag and not three. */
    if (!out->online || !(out->blocks & MB_DEYE_BLK_BAT)) out->bat_soc_ok = false;
    int64_t us  = esp_timer_get_time();
    out->eff_s        = (uint32_t)((us - s_eff_t0_us) / 1000000);
    out->eff_dis_s    = (uint32_t)((us - s_eff_dis_t0_us) / 1000000);
    out->eff_dis_full = s_eff_dis_full;
    out->full_s       = s_full_since_us ? (uint32_t)((us - s_full_since_us) / 1000000) : 0;
    out->ectr_ok      = s_ectr_chg.valid && s_ectr_dis.valid;
    if (out->ectr_ok) {
        uint32_t ac = (uint32_t)(now - s_ectr_chg.ms), ad = (uint32_t)(now - s_ectr_dis.ms);
        out->ectr_age_ms = ac > ad ? ac : ad;
        out->bat_chg_kwh = s_ectr_chg.val / 10.0;
        out->bat_dis_kwh = s_ectr_dis.val / 10.0;
    }
    portEXIT_CRITICAL(&s_mux);
}

void modbus_rtu_reset_deye_eff(void)
{
    portENTER_CRITICAL(&s_mux);
    s_live.e_dis_dc = s_live.e_dis_ac = s_live.e_chg_ac = s_live.e_chg_dc = 0.0;
    s_eff_t0_us     = esp_timer_get_time();
    s_eff_dis_t0_us = s_eff_t0_us;
    s_eff_dis_full  = false;
    s_eff_reset     = true;
    portEXIT_CRITICAL(&s_mux);
}

void modbus_rtu_get_served(mb_served_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));

    /* Recompute rather than report the last answered request: the page must show
     * the chain even on a setup where no bus is in slave mode at all. */
    float grid_w = 0.0f;
    bool  fresh  = modbus_tcp_grid_w_fresh(&grid_w, MB_CTRL_MAX_AGE_MS);
    bool  per_phase = false;
    float real[3], p[3], total = 0.0f;
    served_info_t info;
    compute_served(fresh, grid_w, &per_phase, real, p, &total, &info);

    out->fresh        = fresh;
    out->per_phase    = per_phase;
    out->phase_est    = info.est;
    out->setpoint     = s_grid_sp;
    out->real_total   = fresh ? ((per_phase || info.est) ? real[0] + real[1] + real[2] : grid_w) : 0.0f;
    out->served_total = total;
    for (int k = 0; k < 3; k++) {
        out->real_p[k]   = real[k];
        out->served_p[k] = p[k];
        out->served_v[k] = SDM_NOMINAL_V;
        out->served_i[k] = fabsf(p[k]) / SDM_NOMINAL_V;
    }

    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    out->requests      = s_req_seen;
    out->age_ms        = s_req_seen_ms ? (uint32_t)(now - s_req_seen_ms) : 0;
    out->answered      = s_answers;
    out->answer_age_ms = s_answer_ms ? (uint32_t)(now - s_answer_ms) : 0;
    out->skipped       = s_skipped;
    out->sent_valid    = s_sent_pw_ms != 0;
    out->sent_fresh    = s_sent_fresh;
    out->sent_total    = s_sent_total;
    for (int k = 0; k < 3; k++) out->sent_p[k] = s_sent_p[k];
    bool slave = false;
    for (int i = 0; i < MB_RTU_BUSES; i++)
        if (s_cfg.bus[i].enabled && s_cfg.bus[i].role == MB_RTU_SLAVE) slave = true;
    out->slave_running = slave;
    out->quiet   = s_slave_quiet;
    out->hold_s  = (s_cfg.slave_hold_s == MB_SLAVE_HOLD_FOREVER)
                       ? 0 : (s_cfg.slave_hold_s ? s_cfg.slave_hold_s
                                                 : MB_SLAVE_HOLD_DEFAULT_S);
    out->stale_s = s_stale_ms / 1000u;
    portEXIT_CRITICAL(&s_mux);
}

/* Queue a request and fix its target: the control bus and its slave id as
 * configured at this moment, together with the configuration number and a
 * fresh request number -- one critical section, so the three cannot belong
 * to different configurations.
 *   want_bus < 0   "the Deye as configured now" (modbus_rtu_deye_read/_write)
 *   want_bus >= 0  the caller names the device it means (the _at variants);
 *                  if that is not the control target, nothing is queued.
 * Returns the request number, or 0 with *rc set when nothing was queued:
 * -103 without a control bus (there is nobody to send to -- this used to be
 * found out by waiting 3 s for a bus task that never came), or
 * MB_DEYE_REQ_ERR_TARGET. The caller holds s_deye_req_mtx. */
static uint32_t deye_req_post(bool is_write, uint16_t addr, uint16_t count, uint16_t wval,
                              int want_bus, uint8_t want_slave, int *rc)
{
    uint32_t seq = 0;
    portENTER_CRITICAL(&s_mux);
    int     b  = mb_rtu_deye_bus_of(&s_cfg);
    uint8_t id = b >= 0 ? s_cfg.bus[b].slave_id : 0;
    if (b < 0) {
        *rc = -103;
    } else if (want_bus >= 0 && (want_bus != b || want_slave != id)) {
        *rc = MB_DEYE_REQ_ERR_TARGET;
    } else {
        if (++s_deye_req_seq == 0) s_deye_req_seq = 1;     /* 0 = "none" */
        seq = s_deye_req_seq;
        s_deye_req.is_write = is_write;
        s_deye_req.addr     = addr;
        s_deye_req.count    = count;
        s_deye_req.wval     = wval;
        s_deye_req.bus      = (int8_t)b;
        s_deye_req.slave    = id;
        s_deye_req.gen      = s_cfg_gen;
        s_deye_req.seq      = seq;
        s_deye_req.rc       = -1;
        s_deye_req.done     = false;
        s_deye_req.pending  = true;            /* the bus task picks it up */
        *rc = 0;
    }
    portEXIT_CRITICAL(&s_mux);
    return seq;
}

/* Has request `seq` been answered? Then *rc (and for a read `out`) hold the
 * outcome. A request that is still queued although its target has gone is
 * answered here as well: with no master bus left there is no bus task that
 * would do it, and the caller would sit out the whole timeout. */
static bool deye_req_collect(uint32_t seq, bool is_write, uint16_t count,
                             uint16_t *out, int *rc)
{
    bool fin = false;
    portENTER_CRITICAL(&s_mux);
    if (s_deye_req.seq == seq) {
        if (s_deye_req.pending && !deye_req_target_ok())
            deye_req_fail(MB_DEYE_REQ_ERR_TARGET);
        if (s_deye_req.done) {
            *rc = s_deye_req.rc;
            if (*rc == 0 && !is_write && out)
                memcpy(out, s_deye_req.result, count * sizeof(uint16_t));
            fin = true;
        }
    }
    portEXIT_CRITICAL(&s_mux);
    return fin;
}

/* On-demand Deye access for the /deye web page. Queues a request that the
 * Deye-master bus task serves, then waits for the result. Returns 0 on success,
 * a negative Modbus/transport error, or a negative timeout/availability code. */
static int deye_req_run(bool is_write, uint16_t addr, uint16_t count,
                        uint16_t wval, uint16_t *out, int want_bus, uint8_t want_slave)
{
    if (!s_deye_req_mtx) return -101;          /* not started */
    if (xSemaphoreTake(s_deye_req_mtx, pdMS_TO_TICKS(3000)) != pdTRUE) return -102;

    int rc = -1;
    uint32_t seq = deye_req_post(is_write, addr, count, wval, want_bus, want_slave, &rc);
    if (!seq) {
        xSemaphoreGive(s_deye_req_mtx);
        return rc;
    }

    /* Served by the control bus only (do_master), so a write and its
     * read-back always meet the same inverter. */
    rc = -103;                                 /* timeout (bus task not coming round) */
    bool finished = false;
    for (int i = 0; i < 60 && !finished; i++) { /* up to ~3 s */
        finished = deye_req_collect(seq, is_write, count, out, &rc);
        if (!finished) vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (!finished) {
        /* The bus task may be mid-exchange on THIS request. Its late answer
         * can no longer land on the next caller (the request number sees to
         * that, serve_deye_req), but the bus is busy with it all the same:
         * give it the same grace modbus_rtu_txn() gives before the next
         * request is queued behind it. */
        int late;
        for (int i = 0; i < 60 && !deye_req_collect(seq, true, 0, NULL, &late); i++)
            vTaskDelay(pdMS_TO_TICKS(50));
    }
    portENTER_CRITICAL(&s_mux);
    if (s_deye_req.seq == seq) s_deye_req.pending = false;
    portEXIT_CRITICAL(&s_mux);
    xSemaphoreGive(s_deye_req_mtx);
    return rc;
}

int modbus_rtu_deye_read(uint16_t addr, uint16_t count, uint16_t *out)
{
    if (count == 0 || count > DEYE_REQ_MAX || !out) return -100;
    return deye_req_run(false, addr, count, 0, out, -1, 0);
}

int modbus_rtu_deye_write(uint16_t addr, uint16_t val)
{
    return deye_req_run(true, addr, 1, val, NULL, -1, 0);
}

int modbus_rtu_deye_read_at(int bus, uint8_t slave, uint16_t addr, uint16_t count, uint16_t *out)
{
    if (count == 0 || count > DEYE_REQ_MAX || !out) return -100;
    if (bus < 0 || bus >= MB_RTU_BUSES) return MB_DEYE_REQ_ERR_TARGET;
    return deye_req_run(false, addr, count, 0, out, bus, slave);
}

int modbus_rtu_deye_write_at(int bus, uint8_t slave, uint16_t addr, uint16_t val)
{
    if (bus < 0 || bus >= MB_RTU_BUSES) return MB_DEYE_REQ_ERR_TARGET;
    return deye_req_run(true, addr, 1, val, NULL, bus, slave);
}

/* ---------------- TCP <-> RTU bridge back-end -------------------------- */

/* The eligibility rule, in ONE place -- it is the safety invariant that keeps
 * injected traffic off a SLAVE bus, so it must not exist as two copies that can
 * drift apart. Caller holds s_mux; `bus` is already range-checked. */
static inline bool bus_can_gw_nolock(int bus)
{
    return s_cfg.gw_enabled && (s_cfg.gw_bus_mask & (1u << bus)) &&
           s_cfg.bus[bus].enabled && s_cfg.bus[bus].role == MB_RTU_MASTER;
}

bool modbus_rtu_bus_can_gateway(int bus)
{
    if (bus < 0 || bus >= MB_RTU_BUSES) return false;
    bool ok;
    portENTER_CRITICAL(&s_mux);
    ok = bus_can_gw_nolock(bus);
    portEXIT_CRITICAL(&s_mux);
    return ok;
}

int modbus_rtu_gw_route(uint8_t unit)
{
    int hit = -1, only = -1, n = 0;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < MB_RTU_BUSES; i++) {
        if (!bus_can_gw_nolock(i)) continue;
        n++; only = i;
        if (s_cfg.bus[i].slave_id == unit && hit < 0) hit = i;
    }
    portEXIT_CRITICAL(&s_mux);
    /* Exact slave-id match wins (lets both buses be addressed at once). With a
     * single bridge bus, everything else falls through to it so other slaves on
     * that RS485 segment stay reachable. */
    if (hit >= 0) return hit;
    return (n == 1) ? only : -1;
}

int modbus_rtu_txn(int bus, const uint8_t *req, int req_len,
                   uint8_t *resp, int resp_max, uint32_t timeout_ms)
{
    if (bus < 0 || bus >= MB_RTU_BUSES)          return -100;
    if (!req || !resp)                           return -101;
    if (req_len < 2 || req_len + 2 > MB_RTU_ADU_MAX) return -102;
    if (!modbus_rtu_bus_can_gateway(bus))        return -103;

    rtu_txn_t *t = &s_txn[bus];
    if (!t->lock || !t->done)                    return -104;

    /* Serialise the TCP clients: one RS485 exchange at a time per bus. */
    if (xSemaphoreTake(t->lock, pdMS_TO_TICKS(timeout_ms + 2000)) != pdTRUE)
        return -105;

    xSemaphoreTake(t->done, 0);      /* drop a stale signal from a past timeout */

    memcpy(t->req, req, req_len);
    t->req_len    = req_len;
    t->timeout_ms = timeout_ms;
    /* Parked together with the configuration it is valid for and a fresh
     * request number, in one step with the check that the bus (still) is a
     * bridge bus: the check above may be as old as the wait for `lock`. */
    bool parked = false;
    portENTER_CRITICAL(&s_mux);
    if (bus_can_gw_nolock(bus)) {
        t->rc      = -106;
        t->gen     = s_cfg_gen;
        t->seq++;
        t->pending = true;           /* set LAST -- the bus task picks it up    */
        parked     = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!parked) {
        xSemaphoreGive(t->lock);
        return -103;
    }

    int rc;
    /* Budget: up to 20 ms for the bus task to notice + the RTU exchange itself,
     * plus slack for a poll/write it may already be in the middle of. */
    if (xSemaphoreTake(t->done, pdMS_TO_TICKS(timeout_ms + 2000)) == pdTRUE) {
        rc = t->rc;                  /* rtu_raw(): response length, or < 0      */
        if (rc > 0) {
            if (rc > resp_max) rc = -107;
            else memcpy(resp, t->resp, rc);
        }
    } else {
        /* The bus task may be mid-exchange and about to write t->resp. Give it
         * a grace period before releasing the lock, otherwise its late result
         * would land in the NEXT caller's buffers. (Its completion signal no
         * longer can: that is given to the request number alone, serve_txn.) */
        if (xSemaphoreTake(t->done, pdMS_TO_TICKS(3000)) != pdTRUE) {
            portENTER_CRITICAL(&s_mux);
            t->pending = false;
            portEXIT_CRITICAL(&s_mux);
        }
        rc = -108;                   /* bus task stalled or bus switched off    */
    }
    xSemaphoreGive(t->lock);
    return rc;
}

esp_err_t modbus_rtu_start(void)
{
    s_grid_sp = clamp_grid_sp(nvs_store_get_grid_sp());
    if (s_grid_sp != 0)
        ESP_LOGW(TAG, "grid setpoint from NVS: %d W (meter reports real - setpoint)", s_grid_sp);
    load_manip();
    eff_lt_load();
    eff_curve_load();
    s_lt_saved_us = s_curve_saved_us = esp_timer_get_time();
    esp_register_shutdown_handler(eff_lt_shutdown);
    s_started = false;
    if (!s_deye_req_mtx) s_deye_req_mtx = xSemaphoreCreateMutex();
    /* Checked like the bridge slots below: without it every Deye register
     * request ends at once with -101 (deye_req_run). */
    if (!s_deye_req_mtx) return ESP_ERR_NO_MEM;
    if (!s_cfg_mtx) s_cfg_mtx = xSemaphoreCreateMutex();
    if (!s_cfg_mtx) return ESP_ERR_NO_MEM;
    for (int i = 0; i < MB_RTU_BUSES; i++) {
        if (!s_txn[i].lock) s_txn[i].lock = xSemaphoreCreateMutex();
        if (!s_txn[i].done) s_txn[i].done = xSemaphoreCreateBinary();
        if (!s_txn[i].lock || !s_txn[i].done) return ESP_ERR_NO_MEM;
    }
    load_cfg();
    for (int i = 0; i < MB_RTU_BUSES; i++) {
        char name[12];
        snprintf(name, sizeof(name), "rtu_bus%d", i);
        if (xTaskCreate(bus_task, name, 4096, (void *)(intptr_t)i, 5, NULL) != pdPASS)
            return ESP_FAIL;
    }
    s_started = true;
    ESP_LOGI(TAG, "Modbus-RTU started (bus0=UART%d, bus1=UART%d)",
             BUS_HW[0].uart, BUS_HW[1].uart);
    return ESP_OK;
}

bool modbus_rtu_started(void)
{
    if (!s_started || !s_deye_req_mtx || !s_cfg_mtx) return false;
    for (int i = 0; i < MB_RTU_BUSES; i++)
        if (!s_txn[i].lock || !s_txn[i].done) return false;
    return true;
}

void modbus_rtu_get_status(mb_rtu_status_t *out)
{
    if (!out) return;
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&s_mux);
    *out = s_st;
    out->deye_bus = (int8_t)mb_rtu_deye_bus_of(&s_cfg);
    /* Same rule as modbus_rtu_get_deye_live(): no round for too long is not
     * "online", whatever the last one said. */
    int db = out->deye_bus;
    if (db >= 0 && out->bus[db].online &&
        (!s_live_ms || (uint32_t)(now - s_live_ms) > MB_DEYE_ONLINE_MAX_AGE_MS))
        out->bus[db].online = false;
    portEXIT_CRITICAL(&s_mux);
}

/* ---------------- the Deye's state of charge and its age ---------------- */

uint32_t modbus_rtu_deye_soc_age_ms(void)
{
    uint32_t age;
    return modbus_rtu_deye_soc(NULL, &age) ? age : UINT32_MAX;
}

bool modbus_rtu_deye_soc(float *soc, uint32_t *age_ms)
{
    int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_mux);
    int64_t at = s_soc_us;
    float   v  = s_soc_val;
    portEXIT_CRITICAL(&s_mux);
    if (!at) {
        if (age_ms) *age_ms = UINT32_MAX;
        return false;
    }
    int64_t age = (now - at) / 1000;
    if (age < 0) age = 0;
    if (soc)    *soc    = v;
    /* UINT32_MAX is "never": an age that large (49 days) stops one short. */
    if (age_ms) *age_ms = age >= (int64_t)UINT32_MAX ? UINT32_MAX - 1u : (uint32_t)age;
    return true;
}

/* ---------------- the control target ----------------------------------- */

void modbus_rtu_deye_target(int *bus, uint8_t *slave)
{
    portENTER_CRITICAL(&s_mux);
    int b = mb_rtu_deye_bus_of(&s_cfg);
    uint8_t id = b >= 0 ? s_cfg.bus[b].slave_id : 0;
    portEXIT_CRITICAL(&s_mux);
    if (bus)   *bus   = b;
    if (slave) *slave = id;
}

static void cfg_lock(void)   { if (s_cfg_mtx) xSemaphoreTake(s_cfg_mtx, portMAX_DELAY); }
static void cfg_unlock(void) { if (s_cfg_mtx) xSemaphoreGive(s_cfg_mtx); }

void modbus_rtu_deye_target_lock(bool on)
{
    /* Under the configuration lock like the rest: a lock set while
     * modbus_rtu_set_cfg() is between its check and the takeover would
     * otherwise bind an order to a target that is just being moved. */
    cfg_lock();
    if (s_target_lock != on)
        ESP_LOGI(TAG, "Deye control target %s", on ? "LOCKED against configuration changes" : "released");
    s_target_lock = on;
    cfg_unlock();
}

esp_err_t modbus_rtu_deye_target_acquire(int *bus, uint8_t *slave)
{
    cfg_lock();
    portENTER_CRITICAL(&s_mux);
    int b = mb_rtu_deye_bus_of(&s_cfg);
    uint8_t id = b >= 0 ? s_cfg.bus[b].slave_id : 0;
    portEXIT_CRITICAL(&s_mux);
    bool newly = b >= 0 && !s_target_lock;
    if (b >= 0) s_target_lock = true;
    cfg_unlock();
    if (newly)
        ESP_LOGI(TAG, "Deye control target bus%d id %u LOCKED against configuration changes",
                 b, (unsigned)id);
    if (bus)   *bus   = b;
    if (slave) *slave = id;
    return b >= 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

bool modbus_rtu_deye_target_locked(void) { return s_target_lock; }

esp_err_t modbus_rtu_cfg_check(const mb_rtu_cfg_t *next)
{
    if (!next) return ESP_ERR_INVALID_ARG;
    if (!s_target_lock) return ESP_OK;
    mb_rtu_cfg_t c = *next, cur;
    clamp_cfg(&c);
    portENTER_CRITICAL(&s_mux);
    cur = s_cfg;
    portEXIT_CRITICAL(&s_mux);
    return mb_rtu_target_moves(&cur, &c) ? ESP_ERR_INVALID_STATE : ESP_OK;
}

/* ---------------- is the Deye fed a real grid reading? ------------------ */

/* The rule of modbus_rtu_grid_feed_state(), pure. has_reading = a reading of
 * the active meter exists and is age_ms old; without one, age_ms is the time
 * since the meter was configured or chosen (there has been no value for at
 * least that long). */
static mb_grid_feed_t grid_feed_judge(bool has_meter, bool has_reading, uint32_t age_ms,
                                      bool slave, uint8_t hold_cfg)
{
    if (!has_meter) return MB_GRID_FEED_NONE;
    uint32_t stale_ms = age_ms;
    if (has_reading) {
        if (age_ms <= MB_CTRL_MAX_AGE_MS) return MB_GRID_FEED_FRESH;
        stale_ms = age_ms - MB_CTRL_MAX_AGE_MS;
    }
    if (!slave) return MB_GRID_FEED_STALE;
    if (hold_cfg == MB_SLAVE_HOLD_FOREVER) return MB_GRID_FEED_BRIDGED;
    uint32_t hold_s = hold_cfg ? hold_cfg : MB_SLAVE_HOLD_DEFAULT_S;
    return stale_ms > hold_s * 1000u ? MB_GRID_FEED_SILENT : MB_GRID_FEED_BRIDGED;
}

mb_grid_feed_t modbus_rtu_grid_feed_state(uint32_t *age_ms)
{
    uint32_t age = 0;
    bool has_meter   = modbus_tcp_grid_slot() >= 0;
    bool has_reading = modbus_tcp_grid_age_ms(&age);
    bool slave = false;
    uint8_t hold_cfg;
    portENTER_CRITICAL(&s_mux);
    for (int i = 0; i < MB_RTU_BUSES; i++)
        if (s_cfg.bus[i].enabled && s_cfg.bus[i].role == MB_RTU_SLAVE) slave = true;
    hold_cfg = s_cfg.slave_hold_s;
    portEXIT_CRITICAL(&s_mux);
    if (age_ms) *age_ms = (has_meter && has_reading) ? age : UINT32_MAX;
    return grid_feed_judge(has_meter, has_reading, age, slave, hold_cfg);
}

const char *modbus_rtu_grid_feed_text(mb_grid_feed_t st)
{
    switch (st) {
    case MB_GRID_FEED_BRIDGED: return "Netzmesswert veraltet \xe2\x80\x93 der Deye bekommt 0 W (\xc3\x9c" "berbr\xc3\xbc" "ckung)";
    case MB_GRID_FEED_SILENT:  return "Netzmesswert veraltet \xe2\x80\x93 Z\xc3\xa4hler-Emulation schweigt, der Deye regelt nach eigenem Wandler";
    case MB_GRID_FEED_STALE:   return "Netzmesswert veraltet";
    default:                   return "";
    }
}

int modbus_rtu_deye_bus(void)
{
    portENTER_CRITICAL(&s_mux);
    int b = mb_rtu_deye_bus_of(&s_cfg);
    portEXIT_CRITICAL(&s_mux);
    return b;
}

void modbus_rtu_get_cfg(mb_rtu_cfg_t *out)
{
    if (!out) return;
    portENTER_CRITICAL(&s_mux);
    *out = s_cfg;
    portEXIT_CRITICAL(&s_mux);
}

/* Runs under s_cfg_mtx. */
static esp_err_t set_cfg_locked(const mb_rtu_cfg_t *c)
{
    mb_rtu_cfg_t cur;
    portENTER_CRITICAL(&s_mux);
    cur = s_cfg;
    portEXIT_CRITICAL(&s_mux);

    /* Every widget in the "Mod RTU" tab saves the whole struct on each change,
     * so re-opening a dropdown and picking the same entry used to cost an NVS
     * write and a blanked Deye tile. Nothing changed -> do nothing. (Differing
     * struct padding can only make this MISS a no-op, never invent one.) */
    if (memcmp(&cur, c, sizeof(*c)) == 0) return ESP_OK;

    /* An intervention is bound to the device it was written to. While it is
     * in force (or Normal is still owed) the control target stays where it
     * is: enabling a master below the control bus, or another slave id,
     * would send "Normal" to a different inverter and book it as done.
     * Changes that leave the target alone go through.
     * The lock cannot be set between this check and the takeover below:
     * whoever sets it (modbus_rtu_deye_target_acquire) waits for s_cfg_mtx. */
    if (s_target_lock && mb_rtu_target_moves(&cur, c)) {
        ESP_LOGW(TAG, "RTU configuration refused: it would move the Deye control "
                      "target while a forced mode is in force or Normal is owed");
        return ESP_ERR_INVALID_STATE;
    }

    /* Only a changed bus invalidates what the master has read; the bridge
     * fields (port, client mask) must not blank the Deye reading. */
    bool bus_changed = memcmp(cur.bus, c->bus, sizeof(cur.bus)) != 0;

    esp_err_t e = nvs_store_set_mb_rtu(c, sizeof(*c));
    if (e == ESP_OK) {
        portENTER_CRITICAL(&s_mux);
        s_cfg = *c;
        if (bus_changed) {
            /* A round that is on the bus right now asked the OLD device: its
             * number is out of date from here on (poll_deye drops it). */
            s_cfg_gen++;
            s_live.online = false; s_live.blocks = 0;
            s_live.bat_soc_ok = false;
            s_soc_us = 0;      /* maybe another inverter now: not its SoC */
        }
        portEXIT_CRITICAL(&s_mux);
        /* clear stale Deye value; an enabled master re-populates within 2 s */
        if (bus_changed) modbus_tcp_set_rtu_deye(0, 0, false);
    }
    return e;
}

esp_err_t modbus_rtu_set_cfg(const mb_rtu_cfg_t *cfg)
{
    if (!cfg) return ESP_ERR_INVALID_ARG;
    mb_rtu_cfg_t c = *cfg;
    clamp_cfg(&c);
    cfg_lock();
    esp_err_t e = set_cfg_locked(&c);
    cfg_unlock();
    return e;
}

/* The test needs one enabled MASTER to ask and one enabled SLAVE to answer.
 * Without that pair nothing can respond, so refusing here is the whole point:
 * the master bus would otherwise put a request onto the wire that only the
 * Deye can hear -- and on a slave bus that request lands in the middle of the
 * Deye's own polling. Returns a reason string, or NULL when the pair is fine. */
static const char *selftest_why_not(const mb_rtu_cfg_t *c)
{
    int master = -1, slave = -1;
    for (int i = 0; i < MB_RTU_BUSES; i++) {
        if (!c->bus[i].enabled) continue;
        if (c->bus[i].role == MB_RTU_MASTER) master = i;
        else                                 slave  = i;
    }
    if (master < 0 && slave < 0) return "Kein RS485-Bus ist eingeschaltet";
    if (master < 0)              return "Kein Bus ist Master -- niemand kann fragen";
    if (slave  < 0)              return "Kein Bus ist Slave -- niemand kann antworten";
    return NULL;
}

void modbus_rtu_selftest_start(void)
{
    /* Checked and queued in ONE step, with what the check was made for: the
     * asking bus, the id of the answering one, the configuration number and
     * a fresh test number (selftest_take, do_selftest). */
    portENTER_CRITICAL(&s_mux);
    const char *why = selftest_why_not(&s_cfg);
    s_selftest_seq++;                          /* a result still on its way is the old test's */
    s_selftest_result.state      = why ? MB_RTU_SELFTEST_FAIL : MB_RTU_SELFTEST_PENDING;
    s_selftest_result.latency_ms = -1;
    s_selftest_result.error[0]   = '\0';
    if (why) {
        snprintf(s_selftest_result.error, sizeof(s_selftest_result.error), "%s", why);
        s_selftest_req = false;                /* deliberately NOT queued: nothing may go out */
    } else {
        for (int i = 0; i < MB_RTU_BUSES; i++) {    /* the pair selftest_why_not() found */
            if (!s_cfg.bus[i].enabled) continue;
            if (s_cfg.bus[i].role == MB_RTU_MASTER) s_selftest_bus   = (int8_t)i;
            else                                    s_selftest_slave = s_cfg.bus[i].slave_id;
        }
        s_selftest_gen = s_cfg_gen;
        s_selftest_req = true;                 /* picked up by the master bus's task */
    }
    portEXIT_CRITICAL(&s_mux);

    if (why) ESP_LOGW(TAG, "selftest refused: %s", why);
}

mb_rtu_selftest_result_t modbus_rtu_selftest_result(void)
{
    mb_rtu_selftest_result_t r;
    portENTER_CRITICAL(&s_mux);
    r = s_selftest_result;
    portEXIT_CRITICAL(&s_mux);
    return r;
}
