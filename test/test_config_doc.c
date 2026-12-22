#include "harness.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "cJSON.h"

/* The settings backup (GET/POST /config) without the HTTP around it. What can
 * go wrong here is quiet and expensive: a backup that carries another password
 * than the device, or a restore that stops halfway. Both source files are
 * pulled in, so the document runs against the real nvs_store.c and the NVS
 * fake -- export, wipe, import, compare byte by byte. */
#define TAG TAG_nvs_store          /* two files, two log tags, one unit */
#include "nvs_store.c"
#undef TAG
/* deye_ctrl's side of the own Normal profile (the real rules are checked in
 * test_deye_ctrl.c): a device with ONE running control target (s_np_bus < 0:
 * none) and at most one stored profile. A profile from a backup is taken only
 * for the target the import names -- and that one comes, as in the firmware,
 * from the RTU record IN NVS, not from what is running. Here that record is
 * the 8-byte stand-in of the tables further down: its first byte is the slave
 * id on the control bus (bus 0); no record, or id 0 = no master. */
#include "deye_ctrl.h"
static bool         s_np_have;         /* a usable profile is stored                */
static bool         s_np_unusable;     /* a record the firmware does not use is     */
static deye_nprof_t s_np_prof;
static int          s_np_bus;          /* the RUNNING target                        */
static uint8_t      s_np_slave = 1;
static int          s_np_imports, s_np_fail_store;
static int          s_np_asked_bus = -2;   /* the target the last import named      */
static uint8_t      s_np_asked_slave;
static bool         s_np_asked_pending;

bool deye_ctrl_nprof_export(deye_nprof_t *out)
{
    if (s_np_have && out) *out = s_np_prof;
    return s_np_have;
}
void deye_ctrl_nprof_status(deye_nprof_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->stored = s_np_have;
    if (s_np_have) out->prof = s_np_prof;
    out->why = !s_np_have ? (s_np_unusable ? DEYE_NP_UNKNOWN : DEYE_NP_NONE)
             : ((int)s_np_prof.bus == s_np_bus && s_np_prof.slave == s_np_slave) ? DEYE_NP_PERSONAL
                                                                                 : DEYE_NP_BINDING;
    out->cur_bus   = s_np_bus;
    out->cur_slave = s_np_bus < 0 ? 0 : s_np_slave;
}
void deye_ctrl_nprof_import_target(int *bus, uint8_t *slave, bool *pending)
{
    uint8_t rtu[8] = { 0 };
    int b = -1; uint8_t id = 0;
    if (nvs_store_get_mb_rtu(rtu, sizeof(rtu)) == ESP_OK && rtu[0]) { b = 0; id = rtu[0]; }
    s_np_asked_pending = b != s_np_bus || (b >= 0 && id != s_np_slave);
    if (bus)     *bus = b;
    if (slave)   *slave = id;
    if (pending) *pending = s_np_asked_pending;
}
static bool np_plain_sn(const char *sn)
{
    size_t n = strnlen(sn, DEYE_NPROF_SN_LEN + 1);
    if (n != 0 && n != DEYE_NPROF_SN_LEN) return false;
    for (size_t i = 0; i < n; i++)
        if (!((sn[i] >= '0' && sn[i] <= '9') || (sn[i] >= 'A' && sn[i] <= 'Z') ||
              (sn[i] >= 'a' && sn[i] <= 'z'))) return false;
    return true;
}
int deye_ctrl_nprof_import(const deye_nprof_t *in, int tgt_bus, uint8_t tgt_slave, bool check)
{
    s_np_asked_bus = tgt_bus; s_np_asked_slave = tgt_slave;
    /* In the order of the real one: first the values (here just two of its
     * rules -- register 143 above 20000 W, a serial that is not ten plain
     * characters), then the binding. */
    if (in->val[1] > 20000 || !np_plain_sn(in->sn)) return DEYE_NPE_RANGE;
    if (tgt_bus != (int)in->bus || tgt_slave != in->slave) return DEYE_NPE_BINDING;
    if (check) return DEYE_NPE_OK;
    if (s_np_fail_store) return DEYE_NPE_STORE;
    s_np_prof = *in; s_np_have = true; s_np_unusable = false; s_np_imports++;
    return DEYE_NPE_OK;
}
#include "config_doc.c"

/* ------------------------------ the table ------------------------------ */

/* Stand-ins for the firmware's blobs: one list (variable length), two fixed
 * records, and one whose older layout is 4 bytes shorter. */
static int       s_fail_ntp;          /* makes the "ntp" write fail            */
static esp_err_t set_ntp_maybe(const void *b, size_t n)
{
    return s_fail_ntp ? ESP_FAIL : nvs_store_set_ntp(b, n);
}
static size_t fix_pad_em(uint8_t *raw, size_t len, size_t cap)
{
    if (len == 12 && cap >= 16) { memset(raw + 12, 0, 4); return 16; }
    return len;
}

static const cfg_blob_t BL[] = {
    { "wifi_list", 0,  200, NULL, NULL, nvs_store_get_wifi_list, nvs_store_set_wifi_list, NULL },
    { "mqtt",      40, 40,  nvs_store_get_mqtt,   nvs_store_set_mqtt,   NULL, NULL, NULL },
    { "em",        16, 16,  nvs_store_get_em_cfg, nvs_store_set_em_cfg, NULL, NULL, fix_pad_em },
    { "ntp",       24, 24,  nvs_store_get_ntp,    set_ntp_maybe,        NULL, NULL, NULL },
};
#define NBL (sizeof(BL) / sizeof(BL[0]))

#define N_TABS CFG_DOC_N_ORDER_TABS    /* per-tab card orders in the document */

static char    s_doc[CFG_DOC_CAP];
static uint8_t s_raw[256];
static char    s_b64[CFG_DOC_B64_CAP];

static esp_err_t set_pw(const char *pw) { return nvs_store_set_web_pw(pw); }

/* The device's Deye side: the running control target and, in NVS, the RTU
 * record that names it (bus < 0: a record without a master). */
static void np_running(int bus, uint8_t slave)
{
    s_np_bus = bus; s_np_slave = bus >= 0 ? slave : 0;
    uint8_t rtu[8] = { s_np_slave, 1, 2, 3, 4, 5, 6, 7 };
    (void)nvs_store_set_mb_rtu(rtu, 8);
}

/* An empty store on a device that controls bus 0 / address 1, no profile. */
static void reset(void)
{
    fake_nvs_store_reset();
    s_fail_ntp = 0;
    s_np_have = s_np_unusable = false;
    s_np_fail_store = s_np_imports = 0;
    s_np_asked_bus = -2; s_np_asked_slave = 0; s_np_asked_pending = false;
    np_running(0, 1);
}

static void fill(uint8_t *b, size_t n, uint8_t seed)
{
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(seed + i * 7);
}

static int do_export(void)
{
    const char *why = "";
    memset(s_doc, 0, sizeof(s_doc));
    return config_doc_export(s_doc, sizeof(s_doc), BL, NBL, s_raw, s_b64, &why);
}

static esp_err_t do_import(const char *doc, cfg_import_t *res)
{
    return config_doc_import(doc, BL, NBL, s_raw, set_pw, res);
}

static int state_of(const cfg_import_t *r, const char *name)
{
    for (int i = 0; i < r->n; i++) if (!strcmp(r->name[i], name)) return r->state[i];
    return -1;
}

/* ------------------------------- escaping ------------------------------ */

static void test_escape(void)
{
    char o[64];
    CHECK_I(config_doc_escape(o, sizeof(o), "abc"), 3);
    CHECK(strcmp(o, "abc") == 0);
    CHECK_I(config_doc_escape(o, sizeof(o), "a\"b\\c"), 7);
    CHECK(strcmp(o, "a\\\"b\\\\c") == 0);
    CHECK_I(config_doc_escape(o, sizeof(o), "x\ny\x01"), 14);
    CHECK(strcmp(o, "x\\u000ay\\u0001") == 0);
    /* UTF-8 passes through byte for byte. */
    CHECK_I(config_doc_escape(o, sizeof(o), "\xc3\xa4\xe2\x82\xac"), 5);
    CHECK(strcmp(o, "\xc3\xa4\xe2\x82\xac") == 0);
    /* Too small: an empty string, never half an escape. */
    char s[4];
    CHECK_I(config_doc_escape(s, sizeof(s), "ab\""), -1);
    CHECK(s[0] == '\0');
    CHECK_I(config_doc_escape(s, sizeof(s), "abc"), 3);
    CHECK_I(config_doc_escape(s, sizeof(s), "abcd"), -1);
}

/* --------------------- the password that started this ------------------ */

/* Export, wipe the store, import, compare. */
static void round_trip_passwords(const char *ap, const char *web)
{
    reset();
    CHECK_I(nvs_store_set_ap_psk(ap), ESP_OK);
    CHECK_I(nvs_store_set_web_pw(web), ESP_OK);

    int n = do_export();
    CHECK(n > 0);
    CHECK_I((int)strlen(s_doc), n);

    /* The file must be JSON a foreign parser reads back to the same bytes. */
    cJSON *root = cJSON_Parse(s_doc);
    CHECK(root != NULL);
    const cJSON *sc = cJSON_GetObjectItem(root, "scalars");
    const cJSON *a = cJSON_GetObjectItem(sc, "ap_psk");
    const cJSON *w = cJSON_GetObjectItem(sc, "web_pw");
    CHECK(cJSON_IsString(a) && strcmp(a->valuestring, ap) == 0);
    CHECK(cJSON_IsString(w) && strcmp(w->valuestring, web) == 0);
    cJSON_Delete(root);

    static char copy[CFG_DOC_CAP];
    memcpy(copy, s_doc, sizeof(copy));
    reset();                                   /* an empty device */

    cfg_import_t res;
    CHECK_I(do_import(copy, &res), ESP_OK);
    CHECK_I(res.failed, 0);
    CHECK_I(state_of(&res, "ap_psk"), CFG_AREA_APPLIED);
    CHECK_I(state_of(&res, "web_pw"), CFG_AREA_APPLIED);

    char got[NVS_AP_PSK_MAX + 8];
    memset(got, 0x55, sizeof(got));
    CHECK_I(nvs_store_get_ap_psk(got, NVS_AP_PSK_MAX), ESP_OK);
    CHECK(strlen(got) == strlen(ap) && memcmp(got, ap, strlen(ap) + 1) == 0);
    char gw[WEB_AUTH_PW_MAX];
    CHECK_I(nvs_store_get_web_pw(gw, sizeof(gw)), ESP_OK);
    CHECK(strlen(gw) == strlen(web) && memcmp(gw, web, strlen(web) + 1) == 0);
}

static void test_ap_password_lengths_round_trip(void)
{
    char pw[80];
    static const int LEN[] = { 8, 31, 32, 33, 63 };
    for (size_t i = 0; i < sizeof(LEN) / sizeof(LEN[0]); i++) {
        for (int k = 0; k < LEN[i]; k++) pw[k] = (char)('a' + k % 26);
        pw[LEN[i]] = '\0';
        round_trip_passwords(pw, "web");
    }
}

static void test_special_characters_round_trip(void)
{
    round_trip_passwords("quote\"back\\slash", "p\"w\\x");
    round_trip_passwords("\\\\\\\\\"\"\"\"", "\"");
    round_trip_passwords("tab\there/and{json}:[1,2]", "a,b: c}");
    round_trip_passwords("\xc3\xa4\xc3\xb6\xc3\xbc\xc3\x9f-\xe2\x82\xac-pass", "\xc3\xbc" "ber");
    /* 63 bytes of the two characters that need escaping: twice the size in
     * the file, same bytes after the round trip. */
    char pw[64];
    for (int k = 0; k < 63; k++) pw[k] = (k & 1) ? '\\' : '"';
    pw[63] = '\0';
    round_trip_passwords(pw, "\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\\");
}

static void test_one_length_limit_in_bytes(void)
{
    reset();
    char pw[80];
    memset(pw, 'x', sizeof(pw));
    pw[7] = '\0';  CHECK(nvs_store_set_ap_psk(pw) != ESP_OK);
    pw[7] = 'x'; pw[64] = '\0'; CHECK(nvs_store_set_ap_psk(pw) != ESP_OK);
    pw[63] = '\0'; CHECK_I(nvs_store_set_ap_psk(pw), ESP_OK);
    CHECK_I(NVS_AP_PSK_MAX, 64);
}

static void test_a_read_failure_is_not_the_factory_password(void)
{
    reset();
    /* Nothing stored: the default, and that is a success. */
    char psk[NVS_AP_PSK_MAX];
    CHECK_I(nvs_store_get_ap_psk(psk, sizeof(psk)), ESP_OK);
    CHECK(strcmp(psk, NVS_AP_PSK_DEFAULT) == 0);

    /* The old export buffer: 32 bytes for a 40-character password. The
     * emergency WiFi still gets a key, but the caller is told. */
    const char *real = "0123456789012345678901234567890123456789";
    CHECK_I(nvs_store_set_ap_psk(real), ESP_OK);
    char small[32];
    CHECK(nvs_store_get_ap_psk(small, sizeof(small)) != ESP_OK);
    CHECK(strcmp(small, NVS_AP_PSK_DEFAULT) == 0);

    /* A record no buffer of ours can hold (damaged, or a future firmware):
     * the export refuses instead of writing the default into the file. */
    char huge[100];
    memset(huge, 'z', sizeof(huge));
    huge[99] = '\0';
    fake_nvs_put("wifi", "ap_psk", huge, sizeof(huge));
    CHECK_I(do_export(), -1);

    reset();
    fake_nvs_put("wifi", "web_pw", huge, sizeof(huge));
    char w[WEB_AUTH_PW_MAX];
    CHECK(nvs_store_get_web_pw(w, sizeof(w)) != ESP_OK);
    CHECK(w[0] == '\0');
    CHECK_I(do_export(), -1);
}

/* ------------------------------ whole file ----------------------------- */

static void store_everything(void)
{
    uint8_t b[200];
    fill(b, 150, 1);  CHECK_I(nvs_store_set_wifi_list(b, 150), ESP_OK);
    fill(b, 40, 50);  CHECK_I(nvs_store_set_mqtt(b, 40), ESP_OK);
    fill(b, 16, 90);  CHECK_I(nvs_store_set_em_cfg(b, 16), ESP_OK);
    fill(b, 24, 130); CHECK_I(nvs_store_set_ntp(b, 24), ESP_OK);
    CHECK_I(nvs_store_set_brightness(42), ESP_OK);
    CHECK_I(nvs_store_set_contrast(77), ESP_OK);
    CHECK_I(nvs_store_set_sleep_secs(600), ESP_OK);
    CHECK_I(nvs_store_set_orientation(180), ESP_OK);
    CHECK_I(nvs_store_set_grid_sp(-350), ESP_OK);
    CHECK_I(nvs_store_set_sls_a(50), ESP_OK);
    CHECK_I(nvs_store_set_ap_psk("geheim\"es\\passwort"), ESP_OK);
    CHECK_I(nvs_store_set_web_pw("web\"pw"), ESP_OK);
    CHECK_I(nvs_store_set_sec_order("live,curve"), ESP_OK);
    /* Tabs with their own keys -- the energy tiles with a stacked pair. */
    CHECK_I(nvs_store_set_sec_order_tab("em", "plan,status,hist"), ESP_OK);
    CHECK_I(nvs_store_set_sec_order_tab("emtiles", "price+mix,pv,deye"), ESP_OK);
    CHECK_I(nvs_store_set_sec_order_tab("sys", "update,log"), ESP_OK);
    /* The own Deye Normal profile, bound to this device's control target. */
    s_np_bus = 0; s_np_slave = 1;
    memset(&s_np_prof, 0, sizeof(s_np_prof));
    s_np_prof.bus = 0; s_np_prof.slave = 1;
    for (int i = 0; i < DEYE_NORMAL_ROWS; i++) s_np_prof.val[i] = (uint16_t)(20 + i);
    s_np_have = true;
}

static void check_everything(void)
{
    uint8_t b[200], w[200];
    size_t len = sizeof(b);
    CHECK_I(nvs_store_get_wifi_list(b, &len), ESP_OK);
    fill(w, 150, 1);  CHECK(len == 150 && memcmp(b, w, 150) == 0);
    CHECK_I(nvs_store_get_mqtt(b, 40), ESP_OK);
    fill(w, 40, 50);  CHECK(memcmp(b, w, 40) == 0);
    CHECK_I(nvs_store_get_em_cfg(b, 16), ESP_OK);
    fill(w, 16, 90);  CHECK(memcmp(b, w, 16) == 0);
    CHECK_I(nvs_store_get_ntp(b, 24), ESP_OK);
    fill(w, 24, 130); CHECK(memcmp(b, w, 24) == 0);
    CHECK_I(nvs_store_get_brightness(), 42);
    CHECK_I(nvs_store_get_contrast(), 77);
    CHECK_I(nvs_store_get_sleep_secs(), 600);
    CHECK_I(nvs_store_get_orientation(), 180);
    CHECK_I(nvs_store_get_grid_sp(), -350);
    CHECK_I(nvs_store_get_sls_a(), 50);
    char s[NVS_SEC_ORDER_MAX];
    CHECK_I(nvs_store_get_ap_psk(s, NVS_AP_PSK_MAX), ESP_OK);
    CHECK(strcmp(s, "geheim\"es\\passwort") == 0);
    CHECK_I(nvs_store_get_web_pw(s, WEB_AUTH_PW_MAX), ESP_OK);
    CHECK(strcmp(s, "web\"pw") == 0);
    nvs_store_get_sec_order(s, sizeof(s));
    CHECK(strcmp(s, "live,curve") == 0);
    nvs_store_get_sec_order_tab("em", s, sizeof(s));
    CHECK(strcmp(s, "plan,status,hist") == 0);
    nvs_store_get_sec_order_tab("emtiles", s, sizeof(s));
    CHECK(strcmp(s, "price+mix,pv,deye") == 0);
    nvs_store_get_sec_order_tab("sys", s, sizeof(s));
    CHECK(strcmp(s, "update,log") == 0);
    nvs_store_get_sec_order_tab("cfg", s, sizeof(s));
    CHECK(s[0] == '\0');                              /* never sorted: built-in */
}

static char s_good[CFG_DOC_CAP];       /* a complete, valid export */

static void make_good(void)
{
    reset();
    store_everything();
    CHECK(do_export() > 0);
    memcpy(s_good, s_doc, sizeof(s_good));
}

static void test_everything_round_trips_into_an_empty_store(void)
{
    make_good();
    reset();
    cfg_import_t res;
    CHECK_I(do_import(s_good, &res), ESP_OK);
    CHECK_I(res.applied, 10 + N_TABS + (int)NBL);
    CHECK_I(res.absent, 0);
    CHECK_I(res.failed, 0);
    check_everything();
    CHECK(s_np_have);
    CHECK_I(s_np_prof.val[16], 36);

    /* And the second export of the restored device is the same file. */
    CHECK(do_export() > 0);
    CHECK(strcmp(s_doc, s_good) == 0);
}

static void test_nothing_stored_exports_null_and_imports_as_absent(void)
{
    reset();
    CHECK(do_export() > 0);
    CHECK(strstr(s_doc, "\"mqtt\": null") != NULL);
    CHECK(strstr(s_doc, "\"ntp\": null") != NULL);

    static char copy[CFG_DOC_CAP];
    memcpy(copy, s_doc, sizeof(copy));
    reset();
    uint8_t b[40];
    fill(b, 40, 9);
    CHECK_I(nvs_store_set_mqtt(b, 40), ESP_OK);      /* the device has one */

    cfg_import_t res;
    CHECK_I(do_import(copy, &res), ESP_OK);
    CHECK_I(res.failed, 0);
    CHECK_I(state_of(&res, "mqtt"), CFG_AREA_ABSENT);
    CHECK_I(state_of(&res, "wifi_list"), CFG_AREA_ABSENT);
    CHECK_I(state_of(&res, "brightness"), CFG_AREA_APPLIED);
    /* "Not in the file" leaves the device's record alone. */
    uint8_t g[40];
    CHECK_I(nvs_store_get_mqtt(g, 40), ESP_OK);
    CHECK(memcmp(g, b, 40) == 0);
}

/* Replace the first occurrence of `from` in s_good by `to`, into `out`. */
static void patch(char *out, const char *from, const char *to)
{
    const char *p = strstr(s_good, from);
    CHECK(p != NULL);
    if (!p) { strcpy(out, s_good); return; }
    size_t pre = (size_t)(p - s_good);
    memcpy(out, s_good, pre);
    strcpy(out + pre, to);
    strcat(out, p + strlen(from));
}

/* A device with OTHER settings; a refused file must leave every one of them. */
static void other_device(void)
{
    reset();
    uint8_t b[40];
    fill(b, 40, 200);
    CHECK_I(nvs_store_set_mqtt(b, 40), ESP_OK);
    CHECK_I(nvs_store_set_brightness(11), ESP_OK);
    CHECK_I(nvs_store_set_ap_psk("das-alte-passwort"), ESP_OK);
}

static void check_other_device_untouched(void)
{
    uint8_t b[40], w[40];
    fill(w, 40, 200);
    CHECK_I(nvs_store_get_mqtt(b, 40), ESP_OK);
    CHECK(memcmp(b, w, 40) == 0);
    CHECK_I(nvs_store_get_brightness(), 11);
    char s[NVS_AP_PSK_MAX];
    CHECK_I(nvs_store_get_ap_psk(s, sizeof(s)), ESP_OK);
    CHECK(strcmp(s, "das-alte-passwort") == 0);
    CHECK_I(fake_nvs_size("wifi", "list"), -1);
    CHECK(nvs_store_get_ntp(b, 24) != ESP_OK);
}

static void expect_refused(const char *doc)
{
    other_device();
    cfg_import_t res;
    CHECK_I(do_import(doc, &res), ESP_ERR_INVALID_ARG);
    CHECK(res.err[0] != '\0');
    CHECK_I(res.applied, 0);
    /* The reason names the area, never a value from the file. */
    CHECK(strstr(res.err, "geheim") == NULL);
    CHECK(strstr(res.err, "web\"pw") == NULL);
    check_other_device_untouched();
}

static void test_a_foreign_or_unknown_file_changes_nothing(void)
{
    static char d[CFG_DOC_CAP + 64];
    make_good();

    expect_refused("");
    expect_refused("not json");
    expect_refused("[1,2,3]");
    expect_refused("{\"device\":\"deye-display\",\"format\":1}");       /* empty */

    patch(d, "\"device\": \"deye-display\"", "\"device\": \"other-thing\"");
    expect_refused(d);
    patch(d, "\"format\": 1", "\"format\": 2");                          /* newer */
    expect_refused(d);
    patch(d, "\"format\": 1,", "");                                      /* none  */
    expect_refused(d);
    patch(d, "\"scalars\": {", "\"scalars\": 5, \"x\": {");
    expect_refused(d);
}

static void test_one_bad_value_refuses_the_whole_file(void)
{
    static char d[CFG_DOC_CAP + 64];
    make_good();

    patch(d, "\"brightness\": 42", "\"brightness\": \"hell\"");
    expect_refused(d);
    patch(d, "\"brightness\": 42", "\"brightness\": 4200");
    expect_refused(d);
    patch(d, "\"sec_order\": \"live,curve\"", "\"sec_order\": \"<script>\"");
    expect_refused(d);
    patch(d, "\"ap_psk\": \"geheim\\\"es\\\\passwort\"", "\"ap_psk\": \"kurz\"");
    expect_refused(d);
    patch(d, "\"ap_psk\": \"geheim\\\"es\\\\passwort\"",
             "\"ap_psk\": \"0123456789012345678901234567890123456789"
             "012345678901234567890123\"");                              /* 64 bytes */
    expect_refused(d);
    patch(d, "\"web_pw\": \"web\\\"pw\"",
             "\"web_pw\": \"01234567890123456789012345678901\"");        /* 32 bytes */
    expect_refused(d);
    patch(d, "\"web_pw\": \"web\\\"pw\"", "\"web_pw\": 7");
    expect_refused(d);
}

/* The last block is the one the old import reached only after it had written
 * the scalars and every block before it. */
static void test_a_damaged_last_block_changes_nothing(void)
{
    static char d[CFG_DOC_CAP + 64];
    make_good();
    const char *ntp = strstr(s_good, "\"ntp\": \"");
    CHECK(ntp != NULL);
    if (!ntp) return;
    char from[80];
    snprintf(from, sizeof(from), "%.20s", ntp);          /* "ntp": "<12 chars> */

    patch(d, from, "\"ntp\": \"!!!!not-base64!!!!");                     /* garbage  */
    expect_refused(d);
    patch(d, from, "\"ntp\": \"AAAA");                                   /* 3 bytes longer */
    expect_refused(d);
    patch(d, "\"ntp\": \"", "\"ntp\": 12, \"x\": \"");                   /* no string */
    expect_refused(d);

    /* Cut short: one group of four characters less = three bytes missing. */
    char to[80];
    snprintf(to, sizeof(to), "%.16s", ntp);
    patch(d, from, to);
    expect_refused(d);

    /* Too large for its buffer. */
    static char big[CFG_DOC_CAP];
    int o = snprintf(big, sizeof(big), "{\"device\":\"deye-display\",\"format\":1,"
                     "\"scalars\":{\"brightness\":99},\"blobs\":{\"ntp\":\"");
    for (int i = 0; i < 400; i++) big[o++] = 'A';
    strcpy(big + o, "\"}}");
    expect_refused(big);
}

static void test_an_older_layout_is_padded_by_its_owner(void)
{
    reset();
    /* 12 bytes of 0x01 -> base64 "AQEBAQEBAQEBAQEB". */
    cfg_import_t res;
    CHECK_I(do_import("{\"device\":\"deye-display\",\"format\":1,"
                      "\"blobs\":{\"em\":\"AQEBAQEBAQEBAQEB\"}}", &res), ESP_OK);
    CHECK_I(state_of(&res, "em"), CFG_AREA_APPLIED);
    CHECK_I(res.applied, 1);
    CHECK_I(fake_nvs_size("em", "cfg"), 16);
    uint8_t b[16];
    CHECK_I(nvs_store_get_em_cfg(b, 16), ESP_OK);
    CHECK(b[11] == 1 && b[12] == 0 && b[15] == 0);

    /* A length no layout has is refused, not written through. */
    CHECK_I(do_import("{\"device\":\"deye-display\",\"format\":1,"
                      "\"blobs\":{\"em\":\"AQEBAQEB\"}}", &res), ESP_ERR_INVALID_ARG);
    CHECK(strstr(res.err, "em") != NULL);
}

static void test_a_failed_write_is_named_not_counted_as_applied(void)
{
    make_good();
    reset();
    s_fail_ntp = 1;
    cfg_import_t res;
    CHECK_I(do_import(s_good, &res), ESP_OK);        /* the file was fine */
    CHECK_I(res.failed, 1);
    CHECK_I(res.applied, 10 + N_TABS + (int)NBL - 1);   /* incl. the own Deye Normal profile */
    CHECK_I(state_of(&res, "ntp"), CFG_AREA_FAILED);
    CHECK_I(state_of(&res, "mqtt"), CFG_AREA_APPLIED);

    char msg[1024];
    CHECK(config_doc_result_json(&res, msg, sizeof(msg)) > 0);
    cJSON *r = cJSON_Parse(msg);
    CHECK(r != NULL);
    CHECK(cJSON_IsFalse(cJSON_GetObjectItem(r, "ok")));
    CHECK_I(cJSON_GetObjectItem(r, "failed")->valueint, 1);
    const cJSON *ar = cJSON_GetObjectItem(r, "areas");
    CHECK(strcmp(cJSON_GetObjectItem(ar, "ntp")->valuestring, "failed") == 0);
    CHECK(strcmp(cJSON_GetObjectItem(ar, "mqtt")->valuestring, "applied") == 0);
    CHECK(strcmp(cJSON_GetObjectItem(ar, "ap_psk")->valuestring, "applied") == 0);
    cJSON_Delete(r);
    /* No credential in the answer. */
    CHECK(strstr(msg, "geheim") == NULL);
    CHECK(strstr(msg, "web\\\"pw") == NULL);

    /* A refused web password write (the setter says no) is a failure too. */
    char tiny[8];
    CHECK_I(config_doc_result_json(&res, tiny, sizeof(tiny)), -1);
}

static void test_the_answer_tells_absent_from_applied(void)
{
    reset();
    cfg_import_t res;
    CHECK_I(do_import("{\"device\":\"deye-display\",\"format\":1,"
                      "\"scalars\":{\"sls_a\":40,\"ap_psk\":\"\"}}", &res), ESP_OK);
    CHECK_I(res.applied, 1);
    CHECK_I(res.failed, 0);
    CHECK_I(res.absent, 9 + N_TABS + (int)NBL);
    CHECK_I(state_of(&res, "sls_a"), CFG_AREA_APPLIED);
    CHECK_I(state_of(&res, "ap_psk"), CFG_AREA_ABSENT);   /* empty = not in the file */
    CHECK_I(nvs_store_get_sls_a(), 40);

    char msg[1024];
    CHECK(config_doc_result_json(&res, msg, sizeof(msg)) > 0);
    cJSON *r = cJSON_Parse(msg);
    CHECK(r != NULL);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "ok")));
    CHECK_I(cJSON_GetObjectItem(r, "skipped")->valueint, 9 + N_TABS + (int)NBL);
    CHECK(strcmp(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "areas"), "wifi_list")->valuestring,
                 "absent") == 0);
    cJSON_Delete(r);
}

/* ------------------- the other tabs' card orders ----------------------- */

/* Only the meter tab's order used to be in the file; the Energie tab, its
 * tiles and the rest have keys of their own and were silently left out. */
static void test_every_tab_order_is_in_the_backup(void)
{
    make_good();
    static const char *const tabs[] = CFG_DOC_ORDER_TABS;
    CHECK_I((int)(sizeof(tabs) / sizeof(tabs[0])), CFG_DOC_N_ORDER_TABS);
    cJSON *root = cJSON_Parse(s_good);
    CHECK(root != NULL);
    const cJSON *sc = cJSON_GetObjectItem(root, "scalars");
    for (int i = 0; i < CFG_DOC_N_ORDER_TABS; i++) {
        char key[32];
        snprintf(key, sizeof(key), "sec_order_%s", tabs[i]);
        CHECK(cJSON_IsString(cJSON_GetObjectItem(sc, key)));
    }
    CHECK(strcmp(cJSON_GetObjectItem(sc, "sec_order_emtiles")->valuestring, "price+mix,pv,deye") == 0);
    CHECK(strcmp(cJSON_GetObjectItem(sc, "sec_order_regs")->valuestring, "") == 0);
    cJSON_Delete(root);

    /* Restored over a device that has sorted differently. */
    reset();
    CHECK_I(nvs_store_set_sec_order_tab("emtiles", "deye,pv"), ESP_OK);
    CHECK_I(nvs_store_set_sec_order_tab("regs", "b,a"), ESP_OK);
    cfg_import_t res;
    CHECK_I(do_import(s_good, &res), ESP_OK);
    CHECK_I(state_of(&res, "sec_order_emtiles"), CFG_AREA_APPLIED);
    char s[NVS_SEC_ORDER_MAX];
    nvs_store_get_sec_order_tab("emtiles", s, sizeof(s));
    CHECK(strcmp(s, "price+mix,pv,deye") == 0);
    nvs_store_get_sec_order_tab("regs", s, sizeof(s));
    CHECK(s[0] == '\0');                              /* "" in the file = built-in */

    /* A backup of an older firmware has none of them: left alone. */
    reset();
    CHECK_I(nvs_store_set_sec_order_tab("emtiles", "deye,pv"), ESP_OK);
    CHECK_I(do_import("{\"device\":\"deye-display\",\"format\":1,"
                      "\"scalars\":{\"sec_order\":\"live\"}}", &res), ESP_OK);
    CHECK_I(state_of(&res, "sec_order_emtiles"), CFG_AREA_ABSENT);
    nvs_store_get_sec_order_tab("emtiles", s, sizeof(s));
    CHECK(strcmp(s, "deye,pv") == 0);

    /* Nothing but the page's alphabet gets in, and nothing is written then. */
    CHECK_I(do_import("{\"device\":\"deye-display\",\"format\":1,"
                      "\"scalars\":{\"sls_a\":16,\"sec_order_em\":\"a<b\"}}", &res), ESP_ERR_INVALID_ARG);
    CHECK(strstr(res.err, "sec_order_em") != NULL);
    CHECK_I(nvs_store_get_sls_a(), 35);
}

/* ---------------- a conflict that is known beforehand ------------------ */

/* Stand-in for the RTU record and the locked Deye target: "rtu" is refused
 * by the device while the lock is on, when its first byte (the slave id of
 * the control bus, say) differs from the stored one. Like on the device, the
 * setter checks too -- and it sits BEHIND the device list and the WiFi list. */
static int s_target_locked, s_rtu_sets, s_dev_sets, s_wifi_sets;

static bool rtu_moves_target(const uint8_t *raw)
{
    uint8_t cur[8] = { 0 };
    return nvs_store_get_mb_rtu(cur, sizeof(cur)) == ESP_OK && cur[0] != raw[0];
}
static const char *rtu_precheck(const uint8_t *raw, size_t len)
{
    (void)len;
    return s_target_locked && rtu_moves_target(raw) ? "wuerde das gesperrte Deye-Ziel aendern" : NULL;
}
static esp_err_t rtu_set(const void *b, size_t n)
{
    s_rtu_sets++;
    if (s_target_locked && rtu_moves_target(b)) return ESP_ERR_INVALID_STATE;
    return nvs_store_set_mb_rtu(b, n);
}
static esp_err_t dev_set(const void *b, size_t n)  { s_dev_sets++;  return nvs_store_set_mb_devices(b, n); }
static esp_err_t wifi_set(const void *b, size_t n) { s_wifi_sets++; return nvs_store_set_wifi_list(b, n); }

static const cfg_blob_t BL_RTU[] = {
    { "mb_devices", 0, 200, NULL, NULL, nvs_store_get_mb_devices, dev_set,  NULL, NULL },
    { "wifi_list",  0, 200, NULL, NULL, nvs_store_get_wifi_list,  wifi_set, NULL, NULL },
    { "mb_rtu",     8, 8,   nvs_store_get_mb_rtu, rtu_set, NULL, NULL, NULL, rtu_precheck },
};
/* The same table as an older caller would have written it: no precheck. */
static const cfg_blob_t BL_RTU_LATE[] = {
    { "mb_devices", 0, 200, NULL, NULL, nvs_store_get_mb_devices, dev_set,  NULL, NULL },
    { "wifi_list",  0, 200, NULL, NULL, nvs_store_get_wifi_list,  wifi_set, NULL, NULL },
    { "mb_rtu",     8, 8,   nvs_store_get_mb_rtu, rtu_set, NULL, NULL, NULL, NULL },
};

static void device_with(uint8_t dev_seed, uint8_t wifi_seed, uint8_t slave)
{
    uint8_t b[200];
    fill(b, 66, dev_seed);   CHECK_I(nvs_store_set_mb_devices(b, 66), ESP_OK);
    fill(b, 98, wifi_seed);  CHECK_I(nvs_store_set_wifi_list(b, 98), ESP_OK);
    uint8_t rtu[8] = { slave, 1, 2, 3, 4, 5, 6, 7 };
    CHECK_I(nvs_store_set_mb_rtu(rtu, 8), ESP_OK);
    CHECK_I(nvs_store_set_sls_a(50), ESP_OK);
}

static bool device_is(uint8_t dev_seed, uint8_t wifi_seed, uint8_t slave)
{
    uint8_t b[200], w[200], rtu[8];
    size_t len = sizeof(b);
    if (nvs_store_get_mb_devices(b, &len) != ESP_OK || len != 66) return false;
    fill(w, 66, dev_seed);
    if (memcmp(b, w, 66)) return false;
    len = sizeof(b);
    if (nvs_store_get_wifi_list(b, &len) != ESP_OK || len != 98) return false;
    fill(w, 98, wifi_seed);
    if (memcmp(b, w, 98)) return false;
    return nvs_store_get_mb_rtu(rtu, 8) == ESP_OK && rtu[0] == slave;
}

/* The finding: a backup with ANOTHER device list and ANOTHER RTU address,
 * restored while the Deye target is locked. */
static void test_a_locked_target_refuses_the_whole_import_beforehand(void)
{
    /* The backup: devices 10, WiFi 20, slave 7, SLS 25. */
    reset();
    device_with(10, 20, 7);
    CHECK_I(nvs_store_set_sls_a(25), ESP_OK);
    const char *why = "";
    static char backup[CFG_DOC_CAP];
    CHECK(config_doc_export(backup, sizeof(backup), BL_RTU, 3, s_raw, s_b64, &why) > 0);

    /* The device now: devices 30, WiFi 40, slave 1 -- and a forced mode on. */
    reset();
    device_with(30, 40, 1);
    s_target_locked = 1;
    s_rtu_sets = s_dev_sets = s_wifi_sets = 0;

    cfg_import_t res;
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_ERR_INVALID_ARG);
    CHECK(strstr(res.err, "mb_rtu") != NULL);
    CHECK(strstr(res.err, "gesperrte Deye-Ziel") != NULL);
    CHECK_I(res.applied, 0);
    CHECK_I(s_dev_sets + s_wifi_sets + s_rtu_sets, 0);     /* not one setter ran */
    CHECK(device_is(30, 40, 1));                           /* everything as it was */
    CHECK_I(nvs_store_get_sls_a(), 50);                    /* the scalars too */

    /* What it was like without the check beforehand (and what still happens
     * when the lock only comes on DURING the import): the list and the WiFi
     * are replaced, the RTU record is not -- reported per area. */
    s_rtu_sets = s_dev_sets = s_wifi_sets = 0;
    CHECK_I(config_doc_import(backup, BL_RTU_LATE, 3, s_raw, set_pw, &res), ESP_OK);
    CHECK_I(res.failed, 1);
    CHECK_I(state_of(&res, "mb_rtu"), CFG_AREA_FAILED);
    CHECK_I(state_of(&res, "mb_devices"), CFG_AREA_APPLIED);
    CHECK_I(state_of(&res, "wifi_list"), CFG_AREA_APPLIED);
    CHECK(device_is(10, 20, 1));                           /* half a backup */

    /* Lock off: the same file goes through whole. */
    reset();
    device_with(30, 40, 1);
    s_target_locked = 0;
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_OK);
    CHECK_I(res.failed, 0);
    CHECK(device_is(10, 20, 7));
    CHECK_I(nvs_store_get_sls_a(), 25);

    /* Lock on, but the backup leaves the target where it is: no objection. */
    s_target_locked = 1;
    reset();
    device_with(30, 40, 7);
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_OK);
    CHECK_I(res.failed, 0);
    CHECK(device_is(10, 20, 7));
    s_target_locked = 0;
}

/* ----------------------- NVS in its recovery state --------------------- */

/* Every getter answers its default then. A "backup" made of defaults would
 * restore as a factory reset; an import would fail area by area. */
static void test_the_recovery_state_refuses_both_directions(void)
{
    make_good();
    fake_nvs_flash_init_rc = ESP_ERR_NVS_NEW_VERSION_FOUND;
    CHECK(nvs_store_init() != ESP_OK);

    const char *why = "";
    CHECK_I(config_doc_export(s_doc, sizeof(s_doc), BL, NBL, s_raw, s_b64, &why), -1);
    CHECK(strstr(why, "Wiederherstellungszustand") != NULL);

    cfg_import_t res;
    CHECK_I(do_import(s_good, &res), ESP_ERR_INVALID_ARG);
    CHECK(strstr(res.err, "NVS") != NULL);
    CHECK_I(res.applied + res.failed, 0);

    CHECK_I(nvs_store_init(), ESP_OK);                     /* readable again */
    check_everything();                                    /* and untouched */
}

/* ------------------- the own Deye Normal profile ----------------------- */

static void np_device(int bus, uint8_t slave)
{
    s_np_have = s_np_unusable = false; s_np_imports = s_np_fail_store = 0;
    np_running(bus, slave);
}

/* A profile as deye_ctrl hands it out: bound to (bus, slave), values seed.. */
static deye_nprof_t np_make(uint8_t bus, uint8_t slave, const char *sn, uint16_t seed)
{
    deye_nprof_t p;
    memset(&p, 0, sizeof(p));
    p.bus = bus; p.slave = slave;
    strncpy(p.sn, sn, DEYE_NPROF_SN_LEN);
    for (int i = 0; i < DEYE_NORMAL_ROWS; i++) p.val[i] = (uint16_t)(seed + i);
    return p;
}

static bool np_same(const deye_nprof_t *a, const deye_nprof_t *b)
{
    return a->bus == b->bus && a->slave == b->slave &&
           memcmp(a->sn, b->sn, sizeof(a->sn)) == 0 && memcmp(a->val, b->val, sizeof(a->val)) == 0;
}

/* The answer of the last import as a client reads it: parsed, so a note that
 * broke the JSON would show here. "" = no deye_nprof_note in it. A note is
 * always whole sentences -- one cut off by its buffer would not end in '.'. */
static char s_note[1024];
static const char *np_note(const cfg_import_t *res)
{
    static char msg[2048];
    s_note[0] = '\0';
    CHECK(config_doc_result_json(res, msg, sizeof(msg)) > 0);
    cJSON *r = cJSON_Parse(msg);
    CHECK(r != NULL);
    const cJSON *n = cJSON_GetObjectItem(r, "deye_nprof_note");
    if (n) {
        CHECK(cJSON_IsString(n));
        if (cJSON_IsString(n)) snprintf(s_note, sizeof(s_note), "%s", n->valuestring);
        CHECK(s_note[0] != '\0' && s_note[strlen(s_note) - 1] == '.');
    }
    CHECK(cJSON_IsString(cJSON_GetObjectItem(r, "note")));     /* the rest of the answer is still there */
    cJSON_Delete(r);
    return s_note;
}
#define HAS(note, text) (strstr((note), (text)) != NULL)

/* What a restart does to the Deye side: the RTU record in NVS is the one
 * that runs from then on. */
static void np_restart(void)
{
    uint8_t rtu[8] = { 0 };
    bool master = nvs_store_get_mb_rtu(rtu, sizeof(rtu)) == ESP_OK && rtu[0];
    s_np_bus = master ? 0 : -1;
    s_np_slave = master ? rtu[0] : 0;
}

/* Which profile the next Normal takes, by binding (the serial is the device's
 * to answer; test_deye_ctrl.c). */
static int np_why(void)
{
    deye_nprof_status_t st;
    deye_ctrl_nprof_status(&st);
    return st.why;
}

/* A backup made on a device that controls (bus 0, slave) and holds `prof`
 * (NULL = none): the three blobs of BL_RTU, the RTU record among them. */
static void np_backup(char *out, uint8_t dev_seed, uint8_t wifi_seed, uint8_t slave, const deye_nprof_t *prof)
{
    reset();
    device_with(dev_seed, wifi_seed, slave);
    s_np_bus = 0; s_np_slave = slave;
    s_np_have = prof != NULL;
    if (prof) s_np_prof = *prof;
    const char *why = "";
    CHECK(config_doc_export(out, CFG_DOC_CAP, BL_RTU, 3, s_raw, s_b64, &why) > 0);
}

static void test_the_normal_profile_travels_only_with_its_binding(void)
{
    /* none stored: not in the file, and the import says "absent" */
    reset();
    np_device(0, 1);
    CHECK(do_export() > 0);
    CHECK(strstr(s_doc, "deye_nprof") == NULL);
    cfg_import_t res;
    static char copy[CFG_DOC_CAP];
    memcpy(copy, s_doc, sizeof(copy));
    CHECK_I(do_import(copy, &res), ESP_OK);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_ABSENT);
    CHECK_I(s_np_imports, 0);
    CHECK(np_note(&res)[0] == '\0');       /* none here, none there: nothing to say */

    /* stored: in the file with bus, slave id, serial and all 17 values */
    s_np_have = true;
    memset(&s_np_prof, 0, sizeof(s_np_prof));
    s_np_prof.bus = 0; s_np_prof.slave = 1;
    strcpy(s_np_prof.sn, "2301234567");
    for (int i = 0; i < DEYE_NORMAL_ROWS; i++) s_np_prof.val[i] = (uint16_t)(100 + i);
    CHECK(do_export() > 0);
    cJSON *root = cJSON_Parse(s_doc);
    CHECK(root != NULL);
    const cJSON *np = cJSON_GetObjectItem(root, "deye_nprof");
    CHECK(cJSON_IsObject(np));
    CHECK_I(cJSON_GetObjectItem(np, "bus")->valueint, 0);
    CHECK_I(cJSON_GetObjectItem(np, "slave")->valueint, 1);
    CHECK(strcmp(cJSON_GetObjectItem(np, "sn")->valuestring, "2301234567") == 0);
    CHECK_I(cJSON_GetArraySize(cJSON_GetObjectItem(np, "regs")), DEYE_NORMAL_ROWS);
    CHECK_I(cJSON_GetArrayItem(cJSON_GetObjectItem(np, "regs"), 16)->valueint, 116);
    cJSON_Delete(root);
    memcpy(copy, s_doc, sizeof(copy));

    /* back into the same device: taken */
    deye_nprof_t sent = s_np_prof;
    np_device(0, 1);
    CHECK_I(do_import(copy, &res), ESP_OK);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_APPLIED);
    CHECK_I(s_np_imports, 1);
    CHECK(s_np_have);
    CHECK(np_same(&s_np_prof, &sent));
    /* ... and the answer says for which device it is stored now, and that
     * storing is not applying */
    const char *note = np_note(&res);
    CHECK(HAS(note, "aus der Sicherung gespeichert fuer Bus 0 / Adresse 1, Seriennummer 2301234567."));
    CHECK(HAS(note, " Steuerziel: Bus 0 / Adresse 1."));
    CHECK(HAS(note, "gilt dafuer nach Geraetepruefung"));
    CHECK(!HAS(note, "ersetzt"));                   /* none was stored before */
    CHECK(!HAS(note, "Neustart"));                  /* the target is the running one */
    CHECK(!HAS(note, "feste Profil"));

    /* into a device whose control target is another one: skipped with a
     * message, everything else restored */
    reset();
    np_device(0, 7);
    CHECK_I(do_import(copy, &res), ESP_OK);
    CHECK_I(res.failed, 0);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_ABSENT);
    CHECK_I(state_of(&res, "brightness"), CFG_AREA_APPLIED);
    CHECK_I(s_np_imports, 0);
    CHECK(!s_np_have);
    CHECK_I(s_np_asked_bus, 0);                     /* judged against this device's target */
    CHECK_I(s_np_asked_slave, 7);
    note = np_note(&res);
    CHECK(HAS(note, "der Sicherung (fuer Bus 0 / Adresse 1, Seriennummer 2301234567) uebersprungen: "
                    "es gehoert nicht zum Steuerziel."));
    CHECK(HAS(note, " Es ist kein eigenes Profil gespeichert."));
    CHECK(HAS(note, " Steuerziel: Bus 0 / Adresse 7. Normal schreibt das feste Profil."));
    CHECK(!HAS(note, "Gespeichert bleibt"));
    CHECK(!HAS(note, "Neustart"));

    /* a malformed profile refuses the file like any other bad value */
    np_device(0, 1);
    static char bad[CFG_DOC_CAP];
    const char *p = strstr(copy, "\"regs\": [100,");
    CHECK(p != NULL);
    if (p) {
        size_t pre = (size_t)(p - copy);
        memcpy(bad, copy, pre);
        strcpy(bad + pre, "\"regs\": [70000,");
        strcat(bad, p + strlen("\"regs\": [100,"));
        CHECK_I(do_import(bad, &res), ESP_ERR_INVALID_ARG);
        CHECK(strstr(res.err, "deye_nprof") != NULL);
        CHECK_I(s_np_imports, 0);
    }
}

/* F17, the test case of the review: on the display of inverter A (bus 0 /
 * address 1) a backup made for inverter B (address 7) is read in -- B's RTU
 * record and B's own profile. The import stores the RTU record for the
 * restart; the profile used to be compared with the target still RUNNING and
 * was skipped, on the very device that controls B after the restart. */
static void test_a_backup_for_another_inverter_brings_its_profile_along(void)
{
    static char backup[CFG_DOC_CAP];
    deye_nprof_t pb = np_make(0, 7, "23B7654321", 300);
    np_backup(backup, 10, 20, 7, &pb);

    /* A: other devices, another WiFi, address 1, no profile of its own */
    reset();
    device_with(30, 40, 1);
    cfg_import_t res;
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_OK);
    CHECK_I(res.failed, 0);
    CHECK_I(state_of(&res, "mb_rtu"), CFG_AREA_APPLIED);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_APPLIED);
    CHECK(device_is(10, 20, 7));               /* B's RTU record is what the restart loads */
    CHECK_I(s_np_bus, 0);                      /* ... and A is what still runs */
    CHECK_I(s_np_slave, 1);
    /* judged against the target of THAT record, not against the running one */
    CHECK_I(s_np_asked_bus, 0);
    CHECK_I(s_np_asked_slave, 7);
    CHECK(s_np_asked_pending);
    CHECK_I(s_np_imports, 1);
    CHECK(s_np_have && np_same(&s_np_prof, &pb));

    /* which profile is stored now, for which device, and what applies when */
    const char *note = np_note(&res);
    CHECK(HAS(note, "aus der Sicherung gespeichert fuer Bus 0 / Adresse 7, Seriennummer 23B7654321."));
    CHECK(HAS(note, " Steuerziel nach dem Neustart: Bus 0 / Adresse 7. "
                    "Das gespeicherte Profil gilt dafuer nach Geraetepruefung"));
    CHECK(HAS(note, " Bis zum Neustart gilt noch das laufende Steuerziel: Bus 0 / Adresse 1; "
                    "dafuer schreibt Normal das feste Profil."));
    CHECK(!HAS(note, "uebersprungen"));
    CHECK(!HAS(note, "ersetzt"));

    /* until the restart the stored profile is not A's; after it the device
     * controls B and B's profile is the one that fits (what a Normal then
     * writes to the inverter: test_deye_ctrl.c, same finding) */
    CHECK_I(np_why(), DEYE_NP_BINDING);
    np_restart();
    CHECK_I(s_np_slave, 7);
    CHECK_I(np_why(), DEYE_NP_PERSONAL);
    CHECK(np_same(&s_np_prof, &pb));

    /* the same file once more, now on the running target: nothing is pending */
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_OK);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_APPLIED);
    CHECK(!s_np_asked_pending);
    note = np_note(&res);
    CHECK(HAS(note, " Es ersetzt das bisher gespeicherte (Bus 0 / Adresse 7, Seriennummer 23B7654321)."));
    CHECK(HAS(note, " Steuerziel: Bus 0 / Adresse 7. Das gespeicherte Profil gilt dafuer nach Geraetepruefung"));
    CHECK(!HAS(note, "Neustart"));

    /* A had a profile of its own: there is ONE profile, the backup's replaces
     * it, and the answer names the one that went */
    deye_nprof_t pa = np_make(0, 1, "2301234567", 100);
    reset();
    device_with(30, 40, 1);
    s_np_prof = pa; s_np_have = true;
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_OK);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_APPLIED);
    CHECK(np_same(&s_np_prof, &pb));
    note = np_note(&res);
    CHECK(HAS(note, "gespeichert fuer Bus 0 / Adresse 7, Seriennummer 23B7654321. "
                    "Es ersetzt das bisher gespeicherte (Bus 0 / Adresse 1, Seriennummer 2301234567)."));
    CHECK(HAS(note, " Steuerziel nach dem Neustart: Bus 0 / Adresse 7."));
    CHECK(HAS(note, "Bus 0 / Adresse 1; dafuer schreibt Normal das feste Profil."));

    /* the RTU record of the file is refused at its turn (a forced mode began
     * during the import): the target stays A, so B's profile is not taken */
    reset();
    device_with(30, 40, 1);
    s_target_locked = 1;
    CHECK_I(config_doc_import(backup, BL_RTU_LATE, 3, s_raw, set_pw, &res), ESP_OK);
    s_target_locked = 0;
    CHECK_I(state_of(&res, "mb_rtu"), CFG_AREA_FAILED);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_ABSENT);
    CHECK_I(s_np_asked_slave, 1);
    CHECK(!s_np_asked_pending);
    CHECK(!s_np_have);
    note = np_note(&res);
    CHECK(HAS(note, "(fuer Bus 0 / Adresse 7, Seriennummer 23B7654321) uebersprungen: "
                    "es gehoert nicht zum Steuerziel. Es ist kein eigenes Profil gespeichert. "
                    "Steuerziel: Bus 0 / Adresse 1. Normal schreibt das feste Profil."));
    CHECK(!HAS(note, "Neustart"));
}

/* `src` with the first `from` replaced by `to`. */
static void swap_in(char *out, const char *src, const char *from, const char *to)
{
    const char *p = strstr(src, from);
    CHECK(p != NULL);
    if (!p) { strcpy(out, src); return; }
    size_t pre = (size_t)(p - src);
    memcpy(out, src, pre);
    strcpy(out + pre, to);
    strcat(out, p + strlen(from));
}

#define OLD_FW_FILE "{\"device\":\"deye-display\",\"format\":1,\"scalars\":{\"sls_a\":40}}"

/* F17, the other half: a profile the import does NOT take. The answer used to
 * say that the fixed profile applies -- although a profile already stored on
 * the device is not deleted. Decided: a skipped (or missing) profile in the
 * file changes nothing here, and the answer says what stays stored and what
 * that means for the control target. */
static void test_a_skipped_backup_profile_says_what_stays_stored(void)
{
    static char backup[CFG_DOC_CAP], edited[CFG_DOC_CAP + 64];
    cfg_import_t res;
    const char *note;
    const deye_nprof_t own = np_make(0, 1, "2301234567", 100);
    const deye_nprof_t p9  = np_make(0, 9, "", 500);        /* bound elsewhere, no serial */

    /* (1) for another target, the file moves nothing (no RTU record in it):
     *     the device's own profile stays, and stays the one that applies */
    reset();
    s_np_prof = p9; s_np_have = true;
    CHECK(do_export() > 0);
    memcpy(backup, s_doc, sizeof(backup));
    reset();
    s_np_prof = own; s_np_have = true;
    CHECK_I(do_import(backup, &res), ESP_OK);
    CHECK_I(res.failed, 0);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_ABSENT);
    CHECK_I(s_np_imports, 0);
    CHECK(s_np_have && np_same(&s_np_prof, &own));           /* neither deleted nor changed */
    note = np_note(&res);
    CHECK(HAS(note, "der Sicherung (fuer Bus 0 / Adresse 9) uebersprungen: es gehoert nicht zum Steuerziel."));
    CHECK(HAS(note, " Gespeichert bleibt das bisherige eigene Profil fuer Bus 0 / Adresse 1, "
                    "Seriennummer 2301234567."));
    CHECK(HAS(note, " Steuerziel: Bus 0 / Adresse 1. Das gespeicherte Profil gilt dafuer nach Geraetepruefung"));
    CHECK(!HAS(note, "feste Profil"));                       /* the claim that was wrong */
    CHECK(!HAS(note, "kein eigenes Profil"));
    CHECK(!HAS(note, "Neustart"));
    CHECK_I(np_why(), DEYE_NP_PERSONAL);

    /* (2) the file moves the target to B (address 7), its profile belongs to
     *     neither: the own one stays stored, applies until the restart and
     *     not after it */
    np_backup(backup, 10, 20, 7, &p9);
    reset();
    device_with(30, 40, 1);
    s_np_prof = own; s_np_have = true;
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_OK);
    CHECK_I(state_of(&res, "mb_rtu"), CFG_AREA_APPLIED);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_ABSENT);
    CHECK_I(s_np_asked_slave, 7);
    CHECK(np_same(&s_np_prof, &own));
    note = np_note(&res);
    CHECK(HAS(note, "(fuer Bus 0 / Adresse 9) uebersprungen: es gehoert nicht zum Steuerziel."));
    CHECK(HAS(note, " Gespeichert bleibt das bisherige eigene Profil fuer Bus 0 / Adresse 1, "
                    "Seriennummer 2301234567."));
    CHECK(HAS(note, " Steuerziel nach dem Neustart: Bus 0 / Adresse 7. "
                    "Das gespeicherte Profil gilt dafuer nicht: Normal schreibt das feste Profil."));
    CHECK(HAS(note, " Bis zum Neustart gilt noch das laufende Steuerziel: Bus 0 / Adresse 1; "
                    "dafuer gilt das gespeicherte Profil nach Geraetepruefung."));
    CHECK_I(np_why(), DEYE_NP_PERSONAL);
    np_restart();
    CHECK_I(np_why(), DEYE_NP_BINDING);                      /* stored, not applied */

    /* (3) no profile in the file at all, the target moves */
    np_backup(backup, 10, 20, 7, NULL);
    CHECK(strstr(backup, "deye_nprof") == NULL);
    reset();
    device_with(30, 40, 1);
    s_np_prof = own; s_np_have = true;
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_OK);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_ABSENT);
    CHECK_I(s_np_asked_bus, -2);                             /* nothing to judge */
    CHECK(np_same(&s_np_prof, &own));
    note = np_note(&res);
    CHECK(HAS(note, "Eigenes Deye-Normalprofil: keines in der Sicherung. Gespeichert bleibt das bisherige "
                    "eigene Profil fuer Bus 0 / Adresse 1, Seriennummer 2301234567."));
    CHECK(HAS(note, " Steuerziel nach dem Neustart: Bus 0 / Adresse 7. "
                    "Das gespeicherte Profil gilt dafuer nicht: Normal schreibt das feste Profil."));

    /* (4) ... and a file of an older firmware, which moves nothing */
    reset();
    s_np_prof = own; s_np_have = true;
    CHECK_I(do_import(OLD_FW_FILE, &res), ESP_OK);
    CHECK(np_same(&s_np_prof, &own));
    note = np_note(&res);
    CHECK(HAS(note, "keines in der Sicherung. Gespeichert bleibt das bisherige eigene Profil fuer "
                    "Bus 0 / Adresse 1, Seriennummer 2301234567. Steuerziel: Bus 0 / Adresse 1. "
                    "Das gespeicherte Profil gilt dafuer nach Geraetepruefung"));
    CHECK(!HAS(note, "feste Profil"));

    /* (5) a value deye_ctrl does not accept: skipped, nothing stored here.
     *     Its serial is not quoted back -- it may be the value that is wrong. */
    deye_nprof_t bad = own;
    bad.val[1] = 20001;
    reset();
    s_np_prof = bad; s_np_have = true;
    CHECK(do_export() > 0);
    memcpy(backup, s_doc, sizeof(backup));
    reset();
    CHECK_I(do_import(backup, &res), ESP_OK);
    CHECK_I(res.failed, 0);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_ABSENT);
    CHECK(!s_np_have);
    note = np_note(&res);
    CHECK(HAS(note, "der Sicherung (fuer Bus 0 / Adresse 1) uebersprungen: ein Wert liegt ausserhalb "
                    "des zulaessigen Bereichs. Es ist kein eigenes Profil gespeichert. "
                    "Steuerziel: Bus 0 / Adresse 1. Normal schreibt das feste Profil."));
    CHECK(!HAS(note, "Seriennummer"));

    /* (6) the file leaves the device without a master */
    np_backup(backup, 10, 20, 0, &own);
    reset();
    device_with(30, 40, 1);
    s_np_prof = own; s_np_have = true;
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_OK);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_ABSENT);
    CHECK_I(s_np_asked_bus, -1);
    CHECK(np_same(&s_np_prof, &own));
    note = np_note(&res);
    CHECK(HAS(note, " Gespeichert bleibt das bisherige eigene Profil fuer Bus 0 / Adresse 1, "
                    "Seriennummer 2301234567. Steuerziel nach dem Neustart: keines (kein RS485-Master "
                    "eingerichtet). Ohne Steuerziel wird kein Normal geschrieben. Bis zum Neustart gilt "
                    "noch das laufende Steuerziel: Bus 0 / Adresse 1; dafuer gilt das gespeicherte Profil "
                    "nach Geraetepruefung."));

    /* (7) the profile is fine, storing it fails: a failed area, the answer is
     *     not "ok", and the one that was stored is still the one */
    const deye_nprof_t older = np_make(0, 1, "", 700);
    reset();
    s_np_prof = own; s_np_have = true;
    CHECK(do_export() > 0);
    memcpy(backup, s_doc, sizeof(backup));
    s_np_prof = older;
    s_np_fail_store = 1;
    CHECK_I(do_import(backup, &res), ESP_OK);
    s_np_fail_store = 0;
    CHECK_I(res.failed, 1);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_FAILED);
    CHECK(np_same(&s_np_prof, &older));
    note = np_note(&res);
    CHECK(HAS(note, "(fuer Bus 0 / Adresse 1, Seriennummer 2301234567) NICHT gespeichert: Schreiben "
                    "fehlgeschlagen. Gespeichert bleibt das bisherige eigene Profil fuer Bus 0 / Adresse 1. "
                    "Steuerziel: Bus 0 / Adresse 1. Das gespeicherte Profil gilt dafuer nach Geraetepruefung"));

    /* (8) the device holds a record its firmware does not use (written by a
     *     newer one): it is not "no profile", and it is not what applies */
    reset();
    s_np_unusable = true;
    CHECK_I(do_import(OLD_FW_FILE, &res), ESP_OK);
    note = np_note(&res);
    CHECK(HAS(note, "keines in der Sicherung. Gespeichert bleibt ein Datensatz, den diese Firmware nicht "
                    "verwendet (unbekannte Version oder unzulaessiger Wert). Steuerziel: Bus 0 / Adresse 1. "
                    "Normal schreibt das feste Profil."));
    CHECK(do_import(backup, &res) == ESP_OK && s_np_have);   /* the file of (7): taken */
    note = np_note(&res);
    CHECK(HAS(note, "gespeichert fuer Bus 0 / Adresse 1, Seriennummer 2301234567. Es ersetzt einen "
                    "Datensatz, den diese Firmware nicht verwendet hat."));

    /* (9) whatever a file or a store holds as a serial, the answer stays JSON
     *     (np_note parses it): one from the file that is not ten plain
     *     characters is refused and not repeated ... */
    swap_in(edited, backup, "\"sn\": \"2301234567\"", "\"sn\": \"a\\\"b\\\\c\\u0001\"");
    reset();
    CHECK_I(do_import(edited, &res), ESP_OK);
    CHECK_I(state_of(&res, "deye_nprof"), CFG_AREA_ABSENT);
    CHECK(!s_np_have);
    note = np_note(&res);
    CHECK(HAS(note, "(fuer Bus 0 / Adresse 1) uebersprungen: ein Wert liegt ausserhalb"));
    CHECK(!HAS(note, "a\"b"));
    /* ... and one that is quoted goes out escaped */
    reset();
    s_np_prof = own; s_np_have = true;
    strcpy(s_np_prof.sn, "x\"y\\z\x01q");
    CHECK_I(do_import(OLD_FW_FILE, &res), ESP_OK);
    note = np_note(&res);
    CHECK(HAS(note, "fuer Bus 0 / Adresse 1, Seriennummer x\"y\\z\x01q."));
}

/* The whole answer -- every area of the firmware's table (config_web.c:
 * BLOBS), the longest note there is -- must fit the buffer the HTTP handler
 * has for it (MSG_CAP in config_web.c): otherwise the handler falls back to a
 * bare count, without the areas and without this note. */
static void test_the_longest_answer_fits_the_handlers_buffer(void)
{
    /* The longest note: skipped, a profile stays, it fits the target of after
     * the restart but not the running one; every number at its widest. */
    static char backup[CFG_DOC_CAP];
    const deye_nprof_t far  = np_make(254, 255, "ABCDEFGHIJ", 300);
    const deye_nprof_t kept = np_make(0, 255, "ZZZZZZZZZZ", 100);
    np_backup(backup, 10, 20, 255, &far);
    reset();
    device_with(30, 40, 254);
    s_np_slave = 254;
    s_np_prof = kept; s_np_have = true;
    cfg_import_t res;
    CHECK_I(config_doc_import(backup, BL_RTU, 3, s_raw, set_pw, &res), ESP_OK);
    const char *note = np_note(&res);
    CHECK(HAS(note, "(fuer Bus 254 / Adresse 255, Seriennummer ABCDEFGHIJ) uebersprungen"));
    CHECK(HAS(note, "Seriennummer ZZZZZZZZZZ. Steuerziel nach dem Neustart: Bus 0 / Adresse 255. "
                    "Das gespeicherte Profil gilt dafuer nach Geraetepruefung bei jedem Normal"));
    CHECK(HAS(note, "Bus 0 / Adresse 254; dafuer schreibt Normal das feste Profil."));
    size_t longest = strlen(s_nprof_note);
    CHECK(longest > 480 && longest < sizeof(s_nprof_note) - 64);

    /* The firmware's answer around it: 6 numbers, 3 texts, the tab orders,
     * its 8 blobs, the profile -- every one "applied" (the longest state),
     * one failed (the longer closing note), two-digit counts. */
    static const char *const FW_BLOBS[] = { "mb_devices", "wifi_list", "mb_rtu", "mb_manip",
                                            "mqtt", "ntp", "wg", "em" };
    cfg_import_t fw;
    memset(&fw, 0, sizeof(fw));
    for (size_t i = 0; i < N_NUMS; i++)   fw.name[fw.n++] = NUMS[i].key;
    fw.name[fw.n++] = "ap_psk"; fw.name[fw.n++] = "web_pw"; fw.name[fw.n++] = "sec_order";
    for (size_t i = 0; i < N_ORDERS; i++) fw.name[fw.n++] = ORDERS[i].key;
    for (size_t i = 0; i < sizeof(FW_BLOBS) / sizeof(FW_BLOBS[0]); i++) fw.name[fw.n++] = FW_BLOBS[i];
    fw.name[fw.n++] = NPROF_KEY;
    CHECK(fw.n <= CFG_DOC_MAX_AREAS);
    for (int i = 0; i < fw.n; i++) fw.state[i] = CFG_AREA_APPLIED;
    fw.applied = 23; fw.absent = 10; fw.failed = 1;
    static char msg[4096];
    int len = config_doc_result_json(&fw, msg, sizeof(msg));
    CHECK(len > 0);
    CHECK(len < 1536);                       /* MSG_CAP is 2048: room for more areas */
    CHECK(strstr(msg, "deye_nprof_note") != NULL);
    cJSON *r = cJSON_Parse(msg);
    CHECK(r != NULL);
    cJSON_Delete(r);
}

int main(void)
{
    RUN(test_escape);
    RUN(test_ap_password_lengths_round_trip);
    RUN(test_special_characters_round_trip);
    RUN(test_one_length_limit_in_bytes);
    RUN(test_a_read_failure_is_not_the_factory_password);
    RUN(test_everything_round_trips_into_an_empty_store);
    RUN(test_nothing_stored_exports_null_and_imports_as_absent);
    RUN(test_a_foreign_or_unknown_file_changes_nothing);
    RUN(test_one_bad_value_refuses_the_whole_file);
    RUN(test_a_damaged_last_block_changes_nothing);
    RUN(test_an_older_layout_is_padded_by_its_owner);
    RUN(test_a_failed_write_is_named_not_counted_as_applied);
    RUN(test_the_answer_tells_absent_from_applied);
    RUN(test_every_tab_order_is_in_the_backup);
    RUN(test_a_locked_target_refuses_the_whole_import_beforehand);
    RUN(test_the_recovery_state_refuses_both_directions);
    RUN(test_the_normal_profile_travels_only_with_its_binding);
    RUN(test_a_backup_for_another_inverter_brings_its_profile_along);
    RUN(test_a_skipped_backup_profile_says_what_stays_stored);
    RUN(test_the_longest_answer_fits_the_handlers_buffer);
    return t_report("config_doc");
}
