#pragma once
/* em_side.c on a flash faked in RAM (NOR rules: writes only clear bits, a
 * sector is erased as a whole), for the suites that need the second record
 * or the stored day results. Include once per suite, before the file under
 * test; the rings are shrunk to a few sectors so a wrap is cheap to reach. */
#define EM_SIDE_HOST_TEST
#include "em_side.c"

#define SF_MAX (64 * 1024)
static uint8_t  sf_flash[SF_MAX];
static es_io_t  sf_io;
static int      sf_erases, sf_writes;
static esp_err_t sf_read(size_t o, void *b, size_t l)
{
    if (o + l > sf_io.size) return ESP_ERR_INVALID_SIZE;
    memcpy(b, sf_flash + o, l); return ESP_OK;
}
static esp_err_t sf_write(size_t o, const void *b, size_t l)
{
    if (o + l > sf_io.size) return ESP_ERR_INVALID_SIZE;
    const uint8_t *p = b;
    for (size_t i = 0; i < l; i++) sf_flash[o + i] &= p[i];
    sf_writes++;
    return ESP_OK;
}
static esp_err_t sf_erase(size_t o, size_t l)
{
    if (o % ES_SECTOR || l % ES_SECTOR || o + l > sf_io.size) return ESP_ERR_INVALID_ARG;
    memset(sf_flash + o, 0xFF, l); sf_erases++; return ESP_OK;
}
static es_io_t sf_io = { sf_read, sf_write, sf_erase, SF_MAX };

/* A blank area: `slot_sec` sectors for the quarter hours, `day_sec` for the
 * days (both >= 2). The module is not initialised yet. */
static void side_fresh(int slot_sec, int day_sec)
{
    memset(sf_flash, 0xFF, sizeof(sf_flash));
    sf_erases = sf_writes = 0;
    s_es_ring[ES_RING_SLOT].base = 0;
    s_es_ring[ES_RING_SLOT].size = (size_t)slot_sec * ES_SECTOR;
    s_es_ring[ES_RING_DAY].base  = (size_t)slot_sec * ES_SECTOR;
    s_es_ring[ES_RING_DAY].size  = (size_t)day_sec * ES_SECTOR;
    sf_io.size = (size_t)(slot_sec + day_sec) * ES_SECTOR;
    s_es_io = &sf_io;
    s_es_ready = false;
}
/* No area at all (registration failed on the device). */
static void side_gone(void) { s_es_io = NULL; s_es_ready = false; }
