#pragma once
/* Knobs for the RS485/inverter fake used by the deye_ctrl suite. */

#include <stdbool.h>
#include <stdint.h>

typedef struct { uint16_t addr, val; } fake_rtu_write_t;

extern fake_rtu_write_t fake_rtu_log[64];   /* every write, in order */
extern int              fake_rtu_log_n;
extern int              fake_rtu_write_rc;  /* != 0 -> every write fails       */
extern int              fake_rtu_read_rc;   /* != 0 -> every read-back fails   */
extern bool             fake_rtu_deaf;      /* writes "succeed", nothing changes */
/* Targeted faults, to break a sequence at exactly one step:
 *   fail_addr  -- writes to this register fail (0 = none);
 *   deaf_addr  -- writes to this register "succeed" and change nothing;
 *   fail_from  -- the n-th bus access (reads and writes, counted from 1) and
 *                 every later one fail (0 = none): "the bus died here";
 *   no_block   -- a read of more than one register is refused. */
extern uint16_t         fake_rtu_fail_addr;
extern uint16_t         fake_rtu_deaf_addr;
extern int              fake_rtu_fail_from;
extern bool             fake_rtu_no_block;
extern int              fake_rtu_accesses;  /* reads + writes so far */
extern int              fake_rtu_reads;
/* Clear the log and the fault knobs but KEEP the register file: a restart of
 * the display does not reset the inverter. */
void     fake_rtu_keep_regs_reset(void);

/* Called BEFORE the n-th bus access is served (n counted from 1): lets a test
 * place a second order at an exact point of a running sequence. Cleared by
 * the resets; a hook may clear itself. */
extern void (*fake_rtu_on_access)(int n, uint16_t addr, bool write);
/* The RTU control target and its lock. */
extern int     fake_rtu_bus;
extern uint8_t fake_rtu_slave;
extern bool    fake_rtu_locked;

/* The SoC modbus_rtu_deye_soc() reports: set_soc measures `soc` NOW (its age
 * grows with fake time; any float, NAN and 65535 included); reset = never
 * measured. fake_rtu_reset() resets it. */
extern bool    fake_rtu_soc_measured;
extern float   fake_rtu_soc;
extern int64_t fake_rtu_soc_at_ms;
void     fake_rtu_set_soc(float soc);
void     fake_rtu_soc_reset(void);

void     fake_rtu_reset(void);
uint16_t fake_rtu_reg(uint16_t addr);
void     fake_rtu_set_reg(uint16_t addr, uint16_t val);
int      fake_rtu_wrote(uint16_t addr);     /* how often that register was written */

/* The stored forced mode, as if it had survived a restart. */
void fake_deye_nvs_reset(void);
void fake_deye_nvs_set(uint8_t mode, uint16_t power);

/* The stored own Normal profile ("dnprof"); len 0 = none. Survives
 * reset_ctrl() like the forced-mode marker, cleared by fake_deye_nvs_reset(). */
#include <stddef.h>
extern uint8_t fake_nprof_blob[64];
extern size_t  fake_nprof_len;
