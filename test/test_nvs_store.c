#include "harness.h"
#include "nvs.h"
#include "nvs_flash.h"

/* nvs_store.c owns every setting the device has. The interesting part is
 * get_blob_prefix(), and its most important case -- a record written by a
 * NEWER firmware -- cannot be produced on the device at all: it would take a
 * future version to write it. So it gets produced here. */
#include "nvs_store.c"

/* Stand-ins for two struct layouts of the same config: v1 is what an older
 * firmware knows, v2 what a newer one writes after appending a field. */
typedef struct { uint8_t a; uint16_t b; char s[8]; } cfg_v1_t;
typedef struct { uint8_t a; uint16_t b; char s[8]; uint32_t added; } cfg_v2_t;

/* A fresh device: empty partition, opened without error. */
static void reset(void) { fake_nvs_store_reset(); nvs_store_init(); }

/* ------------------------- the normal case ----------------------------- */

static void test_round_trip(void)
{
    reset();
    cfg_v1_t in = { .a = 7, .b = 4711, .s = "hallo" };
    CHECK_I(nvs_store_set_mqtt(&in, sizeof(in)), ESP_OK);

    cfg_v1_t out;
    memset(&out, 0, sizeof(out));
    CHECK_I(nvs_store_get_mqtt(&out, sizeof(out)), ESP_OK);
    CHECK_I(out.a, 7);
    CHECK_I(out.b, 4711);
    CHECK(strcmp(out.s, "hallo") == 0);
}

static void test_missing_key_is_reported_not_invented(void)
{
    reset();
    cfg_v1_t out;
    memset(&out, 0xAA, sizeof(out));
    CHECK(nvs_store_get_mqtt(&out, sizeof(out)) != ESP_OK);
    /* And it must not have written anything into the caller's buffer -- the
     * modules rely on "error = my pre-zeroed defaults stand". */
    CHECK_I(out.a, 0xAA);
}

/* ---------------- older record: the fields that did not exist ---------- */

static void test_a_shorter_record_keeps_its_fields(void)
{
    reset();
    cfg_v1_t old = { .a = 3, .b = 1234, .s = "alt" };
    fake_nvs_put("mqtt", "cfg", &old, sizeof(old));

    cfg_v2_t out;
    memset(&out, 0, sizeof(out));           /* the caller pre-zeroes */
    CHECK_I(nvs_store_get_mqtt(&out, sizeof(out)), ESP_OK);

    CHECK_I(out.a, 3);
    CHECK_I(out.b, 1234);
    CHECK(strcmp(out.s, "alt") == 0);
    CHECK_I(out.added, 0);                  /* stays 0 -> module default */
}

/* ------------- newer record: the rollback that used to lose it --------- */

static void test_a_longer_record_is_read_not_rejected(void)
{
    reset();
    cfg_v2_t newer = { .a = 5, .b = 2345, .s = "neu", .added = 0xDEADBEEF };
    fake_nvs_put("mqtt", "cfg", &newer, sizeof(newer));

    /* An older firmware reads with its own, smaller struct. Before the fix
     * nvs_get_blob answered ESP_ERR_NVS_INVALID_LENGTH, the module saw "no
     * config" and fell back to defaults -- and overwrote the record with them
     * at the next save. Everything the owner had typed, gone. */
    cfg_v1_t out;
    memset(&out, 0, sizeof(out));
    CHECK_I(nvs_store_get_mqtt(&out, sizeof(out)), ESP_OK);

    CHECK_I(out.a, 5);
    CHECK_I(out.b, 2345);
    CHECK(strcmp(out.s, "neu") == 0);

    /* Reading must not have shortened the stored record: the newer firmware
     * has to find its extra field again after a roll-forward. */
    CHECK_I(fake_nvs_size("mqtt", "cfg"), (int)sizeof(cfg_v2_t));
}

/* The same rule has to hold for every config that uses it, or the next
 * rollback loses whichever one was forgotten. */
static void test_every_blob_reader_follows_the_prefix_rule(void)
{
    struct {
        const char *ns, *key;
        esp_err_t (*get)(void *buf, size_t len);
    } readers[] = {
        { "mqtt",   "cfg",    nvs_store_get_mqtt   },
        { "ntp",    "cfg",    nvs_store_get_ntp    },
        { "wg",     "cfg",    nvs_store_get_wg     },
        { "modbus", "rtu2",   nvs_store_get_mb_rtu },
        { "modbus", "manip1", nvs_store_get_mb_manip },
    };

    for (size_t i = 0; i < sizeof(readers) / sizeof(readers[0]); i++) {
        reset();
        cfg_v2_t newer = { .a = (uint8_t)(i + 1), .b = 999, .s = "x", .added = 1 };
        fake_nvs_put(readers[i].ns, readers[i].key, &newer, sizeof(newer));

        cfg_v1_t out;
        memset(&out, 0, sizeof(out));
        CHECK_I(readers[i].get(&out, sizeof(out)), ESP_OK);
        CHECK_I(out.a, (int)(i + 1));
        CHECK_I(out.b, 999);
    }
}

/* ------------------------- the plain values ---------------------------- */

static void test_scalars_round_trip_and_default(void)
{
    reset();
    /* Nothing stored -> the documented defaults, not zero. */
    CHECK_I(nvs_store_get_brightness(), 80);
    CHECK_I(nvs_store_get_sls_a(), 35);
    CHECK_I(nvs_store_get_mb_port(), 502);
    CHECK_I(nvs_store_get_grid_sp(), 0);
    CHECK_I(nvs_store_get_deye_mode(), 0);

    nvs_store_set_brightness(25);
    nvs_store_set_sls_a(63);
    nvs_store_set_grid_sp(-350);
    nvs_store_set_deye_power(4000);
    CHECK_I(nvs_store_get_brightness(), 25);
    CHECK_I(nvs_store_get_sls_a(), 63);
    CHECK_I(nvs_store_get_grid_sp(), -350);
    CHECK_I(nvs_store_get_deye_power(), 4000);

    /* A negative setpoint is the normal case here (export), so it must
     * survive the trip through NVS as a signed value. */
    nvs_store_set_grid_sp(-30000);
    CHECK_I(nvs_store_get_grid_sp(), -30000);
}

static void test_ap_password_falls_back_to_the_documented_default(void)
{
    reset();
    char psk[64] = "";
    CHECK_I(nvs_store_get_ap_psk(psk, sizeof(psk)), ESP_OK);
    CHECK(strcmp(psk, "deyedisplay") == 0);   /* the published constant */

    nvs_store_set_ap_psk("etwas-eigenes");
    memset(psk, 0, sizeof(psk));
    nvs_store_get_ap_psk(psk, sizeof(psk));
    CHECK(strcmp(psk, "etwas-eigenes") == 0);
}

static void test_web_password_is_empty_until_set(void)
{
    reset();
    char pw[32] = "x";
    CHECK_I(nvs_store_get_web_pw(pw, sizeof(pw)), ESP_OK);
    CHECK_I(pw[0], '\0');                     /* empty = gate off */

    nvs_store_set_web_pw("geheim");
    nvs_store_get_web_pw(pw, sizeof(pw));
    CHECK(strcmp(pw, "geheim") == 0);
}

/* -------------------------- a damaged partition ------------------------ */

/* The partition holds the only record of what this device did to the two
 * inverters. A start error must leave it in flash -- the firmware used to
 * erase everything here and come up "clean", with a Deye still charging and
 * a Fronius still blocked and nothing left that knew. */
typedef struct { uint8_t active; uint16_t orig[4]; } fs_state_like_t;

static void store_undo_records(void)
{
    reset();
    CHECK_I(nvs_store_init(), ESP_OK);
    nvs_store_set_sls_a(63);
    CHECK_I(nvs_store_set_deye_mode(2), ESP_OK);          /* forced mode marker */
    CHECK_I(nvs_store_set_deye_power(3500), ESP_OK);
    CHECK_I(nvs_store_set_deye_target(0, 7), ESP_OK);     /* bus 0, slave 7     */
    fs_state_like_t fs = { .active = 1, .orig = { 100, 100, 0, 3 } };
    CHECK_I(nvs_store_set_fs_state(&fs, sizeof(fs)), ESP_OK);   /* Fronius base values */
}

static void start_error_keeps_everything(esp_err_t start_err)
{
    store_undo_records();
    fake_nvs_flash_init_rc = start_err;

    CHECK_I(nvs_store_init(), start_err);     /* reported, not papered over */
    CHECK(nvs_store_degraded());
    CHECK_I(nvs_store_init_error(), start_err);
    CHECK(nvs_store_degraded_reason()[0] != '\0');

    /* Nothing was erased: the records are still in flash. */
    CHECK_I(fake_nvs_size("modbus", "dmode"), 1);
    CHECK_I(fake_nvs_size("modbus", "dpwr"), 2);
    CHECK_I(fake_nvs_size("modbus", "dtgt"), 2);
    CHECK_I(fake_nvs_size("em", "fsblk"), (int)sizeof(fs_state_like_t));
    CHECK_I(fake_nvs_size("modbus", "sls_a"), 1);

    /* Getters answer their defaults -- which is exactly why the control code
     * has to ask nvs_store_degraded(): "mode 0, no target" is not a fact. */
    CHECK_I(nvs_store_get_deye_mode(), 0);
    uint8_t bus = 1, slave = 1;
    nvs_store_get_deye_target(&bus, &slave);
    CHECK_I(bus, 0xFF);
    CHECK_I(slave, 0xFF);
    fs_state_like_t fs;
    memset(&fs, 0, sizeof(fs));
    CHECK(nvs_store_get_fs_state(&fs, sizeof(fs)) != ESP_OK);
    CHECK_I(fs.active, 0);
    CHECK_I(nvs_store_get_sls_a(), 35);
    CHECK_I((int)nvs_store_free_entries(), 0);
    char psk[NVS_AP_PSK_MAX];
    CHECK(nvs_store_get_ap_psk(psk, sizeof(psk)) != ESP_OK);   /* the backup refuses */

    /* Setters fail and change nothing: a "Normal" written over the stored
     * marker would destroy the record the next readable start needs. */
    CHECK(nvs_store_set_deye_mode(0) != ESP_OK);
    CHECK(nvs_store_set_deye_target(1, 1) != ESP_OK);
    fs_state_like_t none = { 0 };
    CHECK(nvs_store_set_fs_state(&none, sizeof(none)) != ESP_OK);
    CHECK(nvs_store_set_sls_a(16) != ESP_OK);
    CHECK(nvs_store_set_wifi_list("x", 1) != ESP_OK);
    CHECK(nvs_store_set_sec_order("a,b") != ESP_OK);
    CHECK(nvs_store_clear_sta() != ESP_OK);

    /* A start that CAN read the partition (the firmware that wrote it, after
     * going back) finds every record as it was. */
    CHECK_I(nvs_store_init(), ESP_OK);
    CHECK(!nvs_store_degraded());
    CHECK_I(nvs_store_get_deye_mode(), 2);
    CHECK_I(nvs_store_get_deye_power(), 3500);
    nvs_store_get_deye_target(&bus, &slave);
    CHECK_I(bus, 0);
    CHECK_I(slave, 7);
    CHECK_I(nvs_store_get_fs_state(&fs, sizeof(fs)), ESP_OK);
    CHECK_I(fs.active, 1);
    CHECK_I(fs.orig[3], 3);
    CHECK_I(nvs_store_get_sls_a(), 63);
}

static void test_no_free_pages_keeps_the_undo_records(void)
{
    start_error_keeps_everything(ESP_ERR_NVS_NO_FREE_PAGES);
}

static void test_newer_format_keeps_the_undo_records(void)
{
    start_error_keeps_everything(ESP_ERR_NVS_NEW_VERSION_FOUND);
}

/* Erasing is the operator's order, and only the way out of the recovery
 * state: a healthy partition is never erased through it. */
static void test_erase_is_explicit_and_only_in_the_recovery_state(void)
{
    store_undo_records();
    CHECK_I(nvs_store_erase_all(), ESP_ERR_INVALID_STATE);      /* healthy: refused */
    CHECK_I(nvs_store_get_deye_mode(), 2);

    fake_nvs_flash_init_rc = ESP_ERR_NVS_NEW_VERSION_FOUND;
    CHECK(nvs_store_init() != ESP_OK);
    CHECK_I(fake_nvs_size("modbus", "dmode"), 1);               /* still there */

    CHECK_I(nvs_store_erase_all(), ESP_OK);
    CHECK(!nvs_store_degraded());
    CHECK_I(fake_nvs_size("modbus", "dmode"), -1);              /* now it is gone */
    CHECK_I(fake_nvs_size("em", "fsblk"), -1);
    CHECK_I(nvs_store_get_sls_a(), 35);
    CHECK_I(nvs_store_set_sls_a(50), ESP_OK);                   /* and usable again */
    CHECK_I(nvs_store_get_sls_a(), 50);
}

/* The efficiency curve is statistics in the partition that holds every
 * credential. It must give way when space runs out, not the settings. */
static void test_the_curve_gives_way_when_nvs_runs_full(void)
{
    reset();
    uint8_t blob[716];
    memset(blob, 0x11, sizeof(blob));

    fake_nvs_available_entries = 140;           /* under the 128 + 23 needed */
    CHECK_I(nvs_store_set_deye_effc(blob, sizeof(blob)), ESP_ERR_NVS_NOT_ENOUGH_SPACE);
    CHECK_I(fake_nvs_size("modbus", "deye_effc"), -1);   /* nothing written */

    fake_nvs_available_entries = 200;
    CHECK_I(nvs_store_set_deye_effc(blob, sizeof(blob)), ESP_OK);
    uint8_t back[716];
    memset(back, 0, sizeof(back));
    CHECK_I(nvs_store_get_deye_effc(back, sizeof(back)), ESP_OK);
    CHECK(memcmp(back, blob, sizeof(blob)) == 0);
    CHECK_I(nvs_store_free_entries(), 200);
}

/* The section order ends up in a JSON string and in the page: only the
 * page's own alphabet may go in, whatever a request or a backup file says. */
static void test_section_order(void)
{
    reset();
    char buf[NVS_SEC_ORDER_MAX];
    nvs_store_get_sec_order(buf, sizeof(buf));
    CHECK(buf[0] == '\0');                               /* nothing stored */

    CHECK_I(nvs_store_set_sec_order("curve,live,sweep"), ESP_OK);
    nvs_store_get_sec_order(buf, sizeof(buf));
    CHECK(strcmp(buf, "curve,live,sweep") == 0);

    CHECK(nvs_store_set_sec_order("live\",\"x") != ESP_OK);  /* would break the JSON */
    CHECK(nvs_store_set_sec_order("Live") != ESP_OK);
    CHECK(nvs_store_set_sec_order("a b") != ESP_OK);
    char longer[NVS_SEC_ORDER_MAX + 1];
    memset(longer, 'a', NVS_SEC_ORDER_MAX); longer[NVS_SEC_ORDER_MAX] = '\0';
    CHECK(nvs_store_set_sec_order(longer) != ESP_OK);
    nvs_store_get_sec_order(buf, sizeof(buf));
    CHECK(strcmp(buf, "curve,live,sweep") == 0);         /* refusals changed nothing */

    CHECK_I(nvs_store_set_sec_order(""), ESP_OK);        /* empty erases */
    CHECK_I(fake_nvs_size("disp", "sec_order"), -1);
    CHECK_I(nvs_store_set_sec_order(""), ESP_OK);        /* ...also when already gone */

    /* A record that is not of that alphabet (older or damaged) reads as "". */
    fake_nvs_put("disp", "sec_order", "x<y", 4);
    nvs_store_get_sec_order(buf, sizeof(buf));
    CHECK(buf[0] == '\0');
}

int main(void)
{
    RUN(test_round_trip);
    RUN(test_missing_key_is_reported_not_invented);
    RUN(test_a_shorter_record_keeps_its_fields);
    RUN(test_a_longer_record_is_read_not_rejected);
    RUN(test_every_blob_reader_follows_the_prefix_rule);
    RUN(test_scalars_round_trip_and_default);
    RUN(test_ap_password_falls_back_to_the_documented_default);
    RUN(test_web_password_is_empty_until_set);
    RUN(test_no_free_pages_keeps_the_undo_records);
    RUN(test_newer_format_keeps_the_undo_records);
    RUN(test_erase_is_explicit_and_only_in_the_recovery_state);
    RUN(test_the_curve_gives_way_when_nvs_runs_full);
    RUN(test_section_order);
    return t_report("nvs_store");
}
