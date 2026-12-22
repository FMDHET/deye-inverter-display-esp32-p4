#include "harness.h"
#include "nvs.h"
#include "nvs_flash.h"

/* The saved WiFi networks against the real nvs_store.c and the NVS fake.
 * What is tested here is what a restart does to the list -- which on the
 * device means pulling the plug a few times and reading a 4" screen. */
#include "nvs_store.c"
#include "wifi_creds.h"

static wifi_creds_t l;

static void fresh(void)
{
    fake_nvs_store_reset();
    nvs_store_init();
    memset(&l, 0, sizeof(l));
}

/* A device from the time of the single network: only the two legacy keys. */
static void legacy_device(const char *ssid, const char *psk)
{
    fresh();
    fake_nvs_put("wifi", "sta_ssid", ssid, strlen(ssid) + 1);
    fake_nvs_put("wifi", "sta_psk", psk, strlen(psk) + 1);
}

static bool legacy_present(void)
{
    return fake_nvs_size("wifi", "sta_ssid") >= 0 || fake_nvs_size("wifi", "sta_psk") >= 0;
}

/* "Restart": everything in RAM is gone, the list is read from flash again. */
static void restart(void)
{
    memset(&l, 0xEE, sizeof(l));
    wifi_creds_load(&l);
}

static void test_the_legacy_entry_is_taken_over_once(void)
{
    legacy_device("Altnetz", "geheim123");
    CHECK(wifi_creds_load(&l));
    CHECK_I(l.n, 1);
    CHECK(strcmp(l.c[0].ssid, "Altnetz") == 0);
    CHECK(strcmp(l.c[0].psk, "geheim123") == 0);
    CHECK_I(fake_nvs_size("wifi", "stalist"), (int)sizeof(wifi_cred_t));
    CHECK(!legacy_present());                 /* the migration is finished */

    memset(&l, 0, sizeof(l));
    CHECK(!wifi_creds_load(&l));              /* second start: from the list */
    CHECK_I(l.n, 1);
    CHECK(strcmp(l.c[0].ssid, "Altnetz") == 0);
}

/* The finding: delete the last network, restart, and it was back. */
static void test_a_deleted_last_network_stays_deleted(void)
{
    legacy_device("Altnetz", "geheim123");
    wifi_creds_load(&l);
    CHECK_I(wifi_creds_remove(&l, "Altnetz"), ESP_OK);
    CHECK_I(l.n, 0);

    restart();
    CHECK_I(l.n, 0);
    restart();
    CHECK_I(l.n, 0);
    CHECK(!legacy_present());
    CHECK_I(fake_nvs_size("wifi", "stalist"), -1);
}

/* A device an OLDER firmware migrated: list filled, legacy keys left behind.
 * That is the state every device in the field is in today. */
static void test_leftover_legacy_keys_of_an_older_migration(void)
{
    legacy_device("Altnetz", "geheim123");
    wifi_cred_t one;
    memset(&one, 0, sizeof(one));
    strcpy(one.ssid, "Altnetz");
    strcpy(one.psk, "geheim123");
    fake_nvs_put("wifi", "stalist", &one, sizeof(one));

    CHECK(!wifi_creds_load(&l));
    CHECK_I(l.n, 1);
    CHECK(!legacy_present());                 /* cleaned up at the first start */

    /* And had that cleanup not happened (it can fail): deleting the last
     * network takes the legacy entry with it. */
    fake_nvs_put("wifi", "sta_ssid", "Altnetz", 8);
    fake_nvs_put("wifi", "sta_psk", "geheim123", 10);
    CHECK_I(wifi_creds_remove(&l, "Altnetz"), ESP_OK);
    CHECK(!legacy_present());
    restart();
    CHECK_I(l.n, 0);
    restart();
    CHECK_I(l.n, 0);
}

static void test_forget_everything_covers_the_legacy_entry(void)
{
    legacy_device("Altnetz", "geheim123");
    wifi_creds_load(&l);
    CHECK_I(wifi_creds_put(&l, "Zweitnetz", "nochgeheimer"), ESP_OK);
    fake_nvs_put("wifi", "sta_ssid", "Altnetz", 8);      /* as left by old firmware */
    CHECK_I(wifi_creds_clear(&l), ESP_OK);
    CHECK_I(l.n, 0);
    restart();
    CHECK_I(l.n, 0);
    restart();
    CHECK_I(l.n, 0);
}

static void test_add_update_remove_keep_the_order(void)
{
    fresh();
    CHECK(!wifi_creds_load(&l));
    CHECK_I(l.n, 0);
    CHECK_I(wifi_creds_put(&l, "A", "aaaaaaaa"), ESP_OK);
    CHECK_I(wifi_creds_put(&l, "B", "bbbbbbbb"), ESP_OK);
    CHECK_I(wifi_creds_put(&l, "C", ""), ESP_OK);            /* open network */
    CHECK_I(wifi_creds_put(&l, "B", "neuneuneu"), ESP_OK);   /* new password */
    CHECK_I(l.n, 3);
    CHECK_I(wifi_creds_put(&l, "", "x"), ESP_ERR_INVALID_ARG);
    CHECK_I(wifi_creds_remove(&l, "gibtsnicht"), ESP_ERR_NOT_FOUND);

    CHECK_I(wifi_creds_remove(&l, "A"), ESP_OK);
    restart();
    CHECK_I(l.n, 2);
    CHECK(strcmp(l.c[0].ssid, "B") == 0);
    CHECK(strcmp(l.c[0].psk, "neuneuneu") == 0);
    CHECK(strcmp(l.c[1].ssid, "C") == 0);
    CHECK(l.c[1].psk[0] == '\0');
}

static void test_a_full_list_refuses_a_new_name_only(void)
{
    fresh();
    char name[8];
    for (int i = 0; i < WIFI_MGR_MAX_CREDS; i++) {
        snprintf(name, sizeof(name), "n%d", i);
        CHECK_I(wifi_creds_put(&l, name, "12345678"), ESP_OK);
    }
    CHECK_I(wifi_creds_put(&l, "einsmehr", "12345678"), ESP_ERR_NO_MEM);
    CHECK_I(l.n, WIFI_MGR_MAX_CREDS);
    CHECK_I(wifi_creds_put(&l, "n3", "abcdefgh"), ESP_OK);   /* a known one still works */
    restart();
    CHECK_I(l.n, WIFI_MGR_MAX_CREDS);
    CHECK(strcmp(l.c[3].psk, "abcdefgh") == 0);
}

/* The store refuses (here: NVS in its recovery state, every write fails).
 * The caller must hear about it, and the list on screen must keep showing
 * what is really stored -- not what the operator hoped for. */
static void test_storage_errors_are_reported_and_ram_is_put_back(void)
{
    fresh();
    wifi_creds_put(&l, "A", "aaaaaaaa");
    wifi_creds_put(&l, "B", "bbbbbbbb");
    wifi_creds_put(&l, "C", "cccccccc");

    fake_nvs_flash_init_rc = ESP_ERR_NVS_NO_FREE_PAGES;
    CHECK(nvs_store_init() != ESP_OK);                   /* writes fail from here */

    CHECK(wifi_creds_remove(&l, "B") != ESP_OK);
    CHECK_I(l.n, 3);
    CHECK(strcmp(l.c[0].ssid, "A") == 0);
    CHECK(strcmp(l.c[1].ssid, "B") == 0);
    CHECK(strcmp(l.c[1].psk, "bbbbbbbb") == 0);
    CHECK(strcmp(l.c[2].ssid, "C") == 0);

    esp_err_t e = wifi_creds_put(&l, "D", "dddddddd");
    CHECK(e != ESP_OK && e != ESP_ERR_NO_MEM);
    CHECK_I(l.n, 3);
    CHECK_I(wifi_creds_find(&l, "D"), -1);

    CHECK(wifi_creds_put(&l, "A", "anderesPW") != ESP_OK);
    CHECK(strcmp(l.c[0].psk, "aaaaaaaa") == 0);          /* the old one still holds */

    CHECK(wifi_creds_clear(&l) != ESP_OK);
    CHECK_I(l.n, 3);

    /* Down to the last one: the refusal must not leave an empty list in RAM. */
    CHECK_I(nvs_store_init(), ESP_OK);
    CHECK_I(wifi_creds_remove(&l, "B"), ESP_OK);
    CHECK_I(wifi_creds_remove(&l, "C"), ESP_OK);
    fake_nvs_flash_init_rc = ESP_ERR_NVS_NO_FREE_PAGES;
    nvs_store_init();
    CHECK(wifi_creds_remove(&l, "A") != ESP_OK);
    CHECK_I(l.n, 1);
    CHECK(strcmp(l.c[0].ssid, "A") == 0);

    CHECK_I(nvs_store_init(), ESP_OK);                   /* readable again */
    restart();
    CHECK_I(l.n, 1);                                     /* flash agrees with RAM */
    CHECK(strcmp(l.c[0].ssid, "A") == 0);
    CHECK(strcmp(l.c[0].psk, "aaaaaaaa") == 0);
}

int main(void)
{
    RUN(test_the_legacy_entry_is_taken_over_once);
    RUN(test_a_deleted_last_network_stays_deleted);
    RUN(test_leftover_legacy_keys_of_an_older_migration);
    RUN(test_forget_everything_covers_the_legacy_entry);
    RUN(test_add_update_remove_keep_the_order);
    RUN(test_a_full_list_refuses_a_new_name_only);
    RUN(test_storage_errors_are_reported_and_ram_is_put_back);
    return t_report("wifi_creds");
}
