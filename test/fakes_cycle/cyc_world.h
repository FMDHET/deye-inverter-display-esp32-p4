#pragma once
/* The world of the cycle suite (test_cycle.c): everything that is NOT the
 * display's RAM.
 *
 * A "boot" of the firmware under test is a forked child process: its copy of
 * every module's static state is the pristine one, exactly like RAM after a
 * reset -- nobody has to list the statics of energy_mgr.c or deye_ctrl.c to
 * "restart" them, and a static added tomorrow is covered without a change
 * here. What survives a restart in the real plant lives in ONE shared mapping
 * (this struct): the flash (NVS), the two inverters with their registers, the
 * wall clock, the feeds, and the log of every bus access with the address it
 * went to. A power cut is the child leaving in the middle of whatever it was
 * doing (cyc_power_cut).
 *
 * Rule as for test/fakes: simple, but not dishonest. A device that is not
 * addressed does not answer; a write to the wrong slave id lands in the wrong
 * register file and is seen there. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "em_types.h"
#include "price_feed.h"
#include "modbus_tcp.h"

/* ------------------------------ RS485 side ------------------------------ */

#define CYC_RTU_DEVS   2
#define CYC_RTU_REGS   512
#define CYC_RTU_LOG    4096

typedef struct {
    int      bus;
    uint8_t  slave;
    bool     online;                 /* answers on the bus                     */
    float    soc, bat_w;             /* what its battery poll would deliver    */
    uint16_t reg[CYC_RTU_REGS];
} cyc_rtu_dev_t;

typedef struct {
    int8_t   bus;                    /* the address the request WENT to        */
    uint8_t  slave;
    uint8_t  write;                  /* 1 = FC16, 0 = read                     */
    uint8_t  locked;                 /* the control target was locked (against a
                                      * configuration change) when it was sent */
    int16_t  rc;                     /* what the caller was told (MB_DEYE_REQ_ERR_TARGET
                                      * does not fit eight bits)                */
    uint16_t addr, val, count;
    uint16_t boot;                   /* which boot issued it                   */
} cyc_rtu_acc_t;

/* ------------------------------ Fronius side ---------------------------- */

#define CYC_FR_DEVS    2
#define CYC_FR_BASE    40000
#define CYC_FR_REGS    400
#define CYC_FR_M124    40303
#define CYC_FR_P(f)    (CYC_FR_M124 + 2 + (f))    /* payload register of field f */
#define CYC_FR_LOG     1024
/* Model 124 fields used by the suite (SunSpec order). */
enum { CYC_F_WCHAMAX = 0, CYC_F_STORCTL = 3, CYC_F_MINRSV = 5, CYC_F_CHASTATE = 6,
       CYC_F_OUTWRTE = 10, CYC_F_INWRTE = 11, CYC_F_RVRT = 13, CYC_F_CHAGRISET = 15 };

typedef struct {
    char     ip[32];
    uint8_t  unit;
    bool     reachable;              /* connect succeeds                       */
    uint16_t r[CYC_FR_REGS];
} cyc_fr_dev_t;

typedef struct {
    uint8_t  dev;                    /* index into fr[]: the IP that was opened */
    uint8_t  unit;                   /* unit id in the frame                    */
    uint16_t reg, val;
    uint16_t boot;
} cyc_fr_wr_t;

/* --------------------------------- flash -------------------------------- */

#define CYC_NVS_ENTRIES 64
#define CYC_NVS_VAL     2048
typedef struct {
    char    ns[16], key[16];
    uint8_t val[CYC_NVS_VAL];
    size_t  len;
    bool    used;
} cyc_nvs_entry_t;

/* ------------------------------- the world ------------------------------ */

typedef struct {
    /* the wall clock (an NTP-set RTC that keeps running through a restart) */
    int64_t unix_now;
    int64_t unix_ms;                 /* the same in ms: a 40-ms bus answer is not rounded away */
    uint16_t boot_no;

    /* flash */
    cyc_nvs_entry_t nvs[CYC_NVS_ENTRIES];
    int   nvs_init_rc;               /* what nvs_flash_init answers            */
    bool  nvs_write_fail;            /* every write is refused                 */

    /* RS485: the inverters on the buses and the configured control target
     * (modbus_rtu's configuration: it lives in NVS on the device, so it
     * survives a restart -- and can be changed while the display is down). */
    cyc_rtu_dev_t rtu[CYC_RTU_DEVS];
    int     rtu_tgt_bus;             /* -1 = no enabled master                 */
    uint8_t rtu_tgt_slave;
    cyc_rtu_acc_t rtu_log[CYC_RTU_LOG];
    int     rtu_log_n;
    /* faults: slow and lost answers */
    int     rtu_answer_ms;           /* every answer takes this long           */
    int     rtu_timeout_ms;          /* a lost answer costs this long          */
    int     rtu_lose_writes;         /* the next n writes never reach the inverter */
    int     rtu_lose_acks;           /* the next n writes LAND, their answer is lost */
    int     rtu_lose_reads;          /* the next n reads time out              */
    int     rtu_cut_at;              /* power cut BEFORE the n-th access of this boot (0 = none) */
    int     rtu_cut_after_write;     /* power cut right AFTER the n-th write of this boot landed */
    /* The bus configuration as modbus_rtu.c keeps it: every change of it
     * counts (s_cfg_gen), and a request is bound to the configuration it was
     * queued under -- an answer that arrives after a change is not handed
     * over (MB_DEYE_REQ_ERR_TARGET; a write may have landed all the same).
     * After a change the battery SoC is forgotten until the poll has read the
     * new device (uptime of the world in ms, see cyc_rtu_set_cfg). */
    uint32_t rtu_cfg_gen;
    int64_t  rtu_soc_back_ms;
    int      rtu_mid_ms;             /* how long a hooked answer (cyc_rtu_mid) is on its way */

    /* Fronius dataloggers, the Modbus-TCP device list, the regular poll */
    cyc_fr_dev_t fr[CYC_FR_DEVS];
    mb_dev_cfg_t tcp_list[MB_MAX_DEVICES];
    int     tcp_list_n;
    bool    tcp_connected;           /* the regular poll has its devices       */
    float   pv_w, house_w, grid_w;
    cyc_fr_wr_t fr_log[CYC_FR_LOG];
    int     fr_log_n;
    int     fr_lose_writes;          /* the next n write requests get no answer (and do not land) */
    int     fr_cut_after_write;      /* power cut right after the n-th register write of this boot */

    /* feeds */
    price_set_t prices;
    uint32_t    price_rev;

    /* The Deye's plan from a table (as test_energy_mgr.c does) or from the
     * real optimiser. */
    bool    plan_table;
    uint8_t plan_act[EM_MAX_SLOTS];
    float   plan_kw[EM_MAX_SLOTS], plan_soc_end[EM_MAX_SLOTS];

    /* History: what em_hist would fold into each quarter hour -- the Deye's
     * (order source, confirmation) pair as the energy manager hands it over,
     * counted per em_hist_tick of the slot (em_hist keeps the pair seen
     * longest; the ticks are 10 s apart). Slot k starts at hist_t0 + k * 900. */
#define CYC_HIST_SLOTS 64
    int64_t  hist_t0;
    uint16_t hist_n[CYC_HIST_SLOTS][16][4];

    /* results of the boots, summed up by the parent */
    int     checks, fails;
    int     findings;                /* expected-fail checks that did fail (FINDING) */
    /* scratch a scenario carries from one boot into the next */
    int64_t  note_i[8];
} cyc_world_t;

extern cyc_world_t *W;

void cyc_world_create(void);         /* parent, once: the shared mapping       */
void cyc_world_reset(void);          /* a new plant: both inverters in their normal state */

/* ------------------------ per-boot (process) state ---------------------- */

/* Tasks the modules "create": ids for the scheduler in test_cycle.c. */
enum { CYC_TASK_NONE = 0, CYC_TASK_DEYE, CYC_TASK_EM, CYC_TASK_FEEDS, CYC_TASK_MQTT, CYC_TASK_OTHER, CYC_TASK_N };
extern bool cyc_task_made[CYC_TASK_N];
extern bool cyc_task_notified[CYC_TASK_N];
extern int  cyc_rtu_acc_boot, cyc_rtu_wr_boot, cyc_fr_wr_boot;   /* accesses of THIS boot */

void cyc_power_cut(void) __attribute__((noreturn));
void cyc_sync_counts(void);
/* Both clocks at once: time passes for the display and for the world. */
void cyc_time_pass_ms(int64_t ms);

/* --- another task, acting while the RS485 answer is on its way ---
 * cyc_rtu_mid (this boot only) is called once the request has gone out to
 * the address it was bound to -- a write has landed -- and before its answer
 * is handed over. Whatever it does (change the configuration, place an order
 * through web or MQTT) happens "on another task" in the middle of deye_ctrl's
 * request. It returns true when this was its access -- that answer then takes
 * W->rtu_mid_ms longer (the deliberately slow answer) -- and false to stay
 * armed for the next access.
 * cyc_pre_acquire runs once, at the start of the next
 * modbus_rtu_deye_target_acquire(): something that lands between a caller's
 * quick look and the step that picks and locks the target. */
typedef bool (*cyc_rtu_mid_fn)(const cyc_rtu_acc_t *a);
extern cyc_rtu_mid_fn cyc_rtu_mid;
extern void (*cyc_pre_acquire)(void);
/* The same at the next modbus_rtu_deye_target_lock(true): a change that lands
 * after a caller read the target and before its lock takes effect (the real
 * lock waits for a configuration change that is already under way). */
extern void (*cyc_pre_lock)(void);

/* A change of the control target through the path the firmware has for it
 * (modbus_rtu_set_cfg, which the settings page, the display and the web API
 * use): refused with ESP_ERR_INVALID_STATE while the target is locked and the
 * change would move it; otherwise in force at once, the configuration counted
 * and the SoC forgotten. bus -1 = no enabled master any more. */
esp_err_t cyc_rtu_set_cfg(int bus, uint8_t slave);

/* What history would record (em_hist is faked). */
extern uint8_t cyc_hist_src, cyc_hist_conf, cyc_hist_bsrc, cyc_hist_bconf, cyc_hist_bkind;
extern uint32_t cyc_hold_s;          /* last modbus_rtu_set_hold()             */

/* ------------------------------ helpers --------------------------------- */

cyc_rtu_dev_t *cyc_rtu_at(int bus, uint8_t slave);       /* NULL = nobody there */
uint16_t      *cyc_fr_reg(int dev, int reg);
void           cyc_fr_set_soc(int dev, float pct);       /* NAN = "not implemented" */
void           cyc_rtu_normal_profile(cyc_rtu_dev_t *d);
bool           cyc_rtu_is_normal(const cyc_rtu_dev_t *d);

/* ---------------- hooks into the wrapped modules (cyc_*.c) -------------- */

void cyc_deye_tick(bool requested);  /* one pass of deye_ctrl's task           */
void cyc_em_task_init(void);         /* what em_task does before its loop      */
void cyc_em_round(void);             /* one round of the manager's task        */
void cyc_fs_attach(void);            /* install the simulated datalogger I/O   */

void        cyc_mqtt_boot(void);     /* configured, connected, subscribed      */
void        cyc_mqtt_deliver(const char *topic, const char *data, bool retained);
void        cyc_mqtt_publish_all(void);            /* serve requests + both state messages */
const char *cyc_mqtt_last(const char *topic);      /* newest payload, NULL = none */
const char *cyc_mqtt_topic(const char *which);     /* "state", "em", "mode_cmd", "pwr_cmd", "em_cmd" */
