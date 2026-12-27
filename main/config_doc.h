#pragma once

/* The settings backup document (GET/POST /config), without the HTTP around it.
 *
 * Kept apart from config_web.c so the part that can lose a password runs in
 * the host tests (test/test_config_doc.c): it needs NVS, cJSON and base64 and
 * nothing else. The table of blobs is passed in, because their sizes come from
 * half the firmware's headers.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CFG_DOC_CAP      8192   /* the whole document, both directions      */
#define CFG_DOC_B64_CAP  2048   /* base64 of the largest blob, with NUL     */
#define CFG_DOC_FORMAT   1      /* "format" this firmware writes and reads  */
#define CFG_DOC_DEVICE   "deye-display"

/* One settings blob NVS holds, with the size the owning module expects. */
typedef struct {
    const char *key;
    size_t      size;      /* 0 = variable length (list blobs) */
    size_t      cap;       /* buffer to read into               */
    esp_err_t (*get_fixed)(void *buf, size_t len);
    esp_err_t (*set_fixed)(const void *buf, size_t len);
    esp_err_t (*get_var)(void *buf, size_t *len);
    esp_err_t (*set_var)(const void *buf, size_t len);
    /* Optional: bring the decoded bytes of an older firmware's record to the
     * current layout, in place (at most `cap` bytes). Returns the new length,
     * 0 = this is no layout we know. Called before the size check. */
    size_t    (*fixup)(uint8_t *raw, size_t len, size_t cap);
    /* Optional: would the device refuse this (valid) record for a reason
     * that is already known NOW -- before anything is written? Returns NULL
     * for "no objection", else a constant German text for the answer. Asked
     * in the checking pass, for every blob, before the first write: a known
     * conflict refuses the whole file instead of leaving half of it applied
     * (the RTU record that would move a locked Deye target). The setter may
     * still fail later; that is then reported for its area as before. */
    const char *(*precheck)(const uint8_t *raw, size_t len);
} cfg_blob_t;

/* JSON string escaping: `"`, `\` and control characters. Bytes >= 0x80 pass
 * through (UTF-8). Returns the length written, or -1 when `cap` is too small
 * (the output is then an empty string, never a cut-off escape). */
int config_doc_escape(char *out, size_t cap, const char *in);

/* Build the document into doc[cap]. `raw` must hold the largest blob cap,
 * `b64` CFG_DOC_B64_CAP bytes. Returns the length, or -1 with *err pointing at
 * a constant text: a setting that exists but could not be read FAILS the
 * export instead of going out as a default. */
int config_doc_export(char *doc, size_t cap,
                      const cfg_blob_t *blobs, size_t n_blobs,
                      uint8_t *raw, char *b64, const char **err);

typedef enum {
    CFG_AREA_ABSENT = 0,   /* not in the file (or null): left as it is */
    CFG_AREA_APPLIED,      /* written                                   */
    CFG_AREA_FAILED,       /* valid in the file, but the write failed   */
} cfg_area_state_t;

#define CFG_DOC_MAX_AREAS 40

typedef struct {
    int         n;
    const char *name[CFG_DOC_MAX_AREAS];
    uint8_t     state[CFG_DOC_MAX_AREAS];   /* cfg_area_state_t */
    int         applied, absent, failed;
    /* Why the file was refused. Names the area, never a value. */
    char        err[200];
} cfg_import_t;

/* The tabs of /deye whose card order has its own NVS key ("so_<tab>"). The
 * meter tab is the older "sec_order"; these go out as "sec_order_<tab>" next
 * to it. A tab that is not listed here is not in the backup. */
#define CFG_DOC_ORDER_TABS { "em", "cfg", "inv", "regs", "frm", "sys", "emtiles" }
#define CFG_DOC_N_ORDER_TABS 7

/* Restore a document. The WHOLE file is checked first -- device, format, every
 * scalar, every blob, and every blob's precheck -- and nothing is written
 * unless all of it is valid and unobjected:
 * ESP_ERR_INVALID_ARG with res->err set, settings untouched. Otherwise ESP_OK
 * and one state per area; res->failed > 0 means some writes did not happen.
 * `set_web_pw` writes the web password (web_auth_set on the device, so its
 * cache stays in step). */
esp_err_t config_doc_import(const char *body,
                            const cfg_blob_t *blobs, size_t n_blobs,
                            uint8_t *raw,
                            esp_err_t (*set_web_pw)(const char *pw),
                            cfg_import_t *res);

/* The answer of POST /config for a file that was accepted. Returns the length,
 * -1 if it does not fit. */
int config_doc_result_json(const cfg_import_t *res, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
