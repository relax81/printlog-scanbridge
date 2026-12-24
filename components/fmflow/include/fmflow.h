/*
 * The scan sequence of the Filametrics mode: first the thing (a spool or a
 * roll), then, within a time window, the place (a storage location or a
 * printer). No ESP-IDF in here, so a PC can test it.
 *
 * What a code means comes from its address alone, so a scan is understood
 * without any network:
 *
 *   https://api.myfilametrics.com/api/qr-codes/by-resource/spools/<uuid>
 *                                                         filaments/<uuid>
 *                                                         locations/<uuid>
 *
 * (a printer is a location that carries printer data). The older form
 * .../qrcodes/<uuid> does not say what it points to; it is recognised and
 * refused with its own message.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define FM_ID_LEN 37     /* uuid text + NUL */

typedef enum {
    FM_KIND_NONE = 0,    /* not a Filametrics code */
    FM_KIND_SPOOL,
    FM_KIND_FILAMENT,    /* a roll */
    FM_KIND_LOCATION,
    FM_KIND_LEGACY,      /* .../qrcodes/<uuid>: type unknown without a lookup */
} fm_kind_t;

typedef struct {
    fm_kind_t kind;
    char      id[FM_ID_LEN];     /* lower case */
} fm_code_t;

/* Classifies a scanned text. Returns the kind (also in out->kind). */
fm_kind_t fm_parse(const char *code, fm_code_t *out);

typedef enum {
    FM_ACT_NONE = 0,
    FM_ACT_ITEM,         /* the thing is remembered, now scan the place */
    FM_ACT_REPLACED,     /* ... and it replaced the one held before */
    FM_ACT_BOOK,         /* thing + place complete: book it (out->item, out->target) */
    FM_ACT_ORDER_ERR,    /* a place with no thing before it */
    FM_ACT_WRONG_ERR,    /* not a Filametrics code */
    FM_ACT_LEGACY_ERR,   /* old label form, not supported */
    FM_ACT_SECOND_ERR,   /* another thing while one is held (replacing is off) */
} fm_act_t;

typedef struct {
    fm_act_t  act;
    fm_code_t item;
    fm_code_t target;
} fm_out_t;

typedef enum {
    FM_TICK_NONE = 0,
    FM_TICK_REMIND,      /* still waiting for the place: play the reminder */
    FM_TICK_EXPIRED,     /* the window ran out, the thing is forgotten */
} fm_tick_t;

typedef struct {
    bool      replace;       /* a second thing replaces the held one */
    uint32_t  window_ms;
    uint32_t  remind_ms;     /* 0 = no reminder */
    bool      holding;
    fm_code_t item;
    uint32_t  since_ms;      /* when the thing was scanned */
    uint32_t  last_remind_ms;
} fm_flow_t;

void fm_flow_init(fm_flow_t *f, uint32_t window_ms, uint32_t remind_ms, bool replace);

/* Feeds one scan. `now_ms` is any monotonic millisecond clock. */
void fm_flow_scan(fm_flow_t *f, const char *code, uint32_t now_ms, fm_out_t *out);

/* Call about once a second. */
fm_tick_t fm_flow_tick(fm_flow_t *f, uint32_t now_ms);

/* True while a thing is held and its window is open; *left_ms = time left. */
bool fm_flow_waiting(const fm_flow_t *f, uint32_t now_ms, uint32_t *left_ms);
