/*
 * The scan sequence of the Filametrics mode: first the thing (a spool or a
 * roll), then, within a time window, the place (a storage location or a
 * printer). No ESP-IDF in here, so a PC can test it.
 *
 * What a code means comes from two kinds of label:
 *
 *   .../api/qr-codes/by-resource/spools/<uuid>      says what it is (refillable
 *                                filaments/<uuid>   spools carry this one)
 *                                locations/<uuid>
 *   https://app.myfilametrics.com/qrcodes/<uuid>    does not: rolls, storage
 *                                                   locations and printers carry
 *                                                   this one. Filametrics has to
 *                                                   be asked what it points to.
 *
 * (A printer is a location that carries printer data.) The first kind is
 * understood on the spot; for the second, fm_flow_scan() answers FM_ACT_RESOLVE
 * and the caller looks the code up and feeds the answer to fm_flow_feed().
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
    FM_KIND_LABEL,       /* .../qrcodes/<uuid>: what it is must be looked up */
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
    FM_ACT_RESOLVE,      /* a .../qrcodes/<uuid> label: look it up (out->item.id), then fm_flow_feed() */
    FM_ACT_SECOND_ERR,   /* another thing while one is held (replacing is off) */
    FM_ACT_LOAD,         /* a spool and a roll, in either order: put the roll on the spool
                          * (out->item = the roll, out->target = the spool) */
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
    bool      refill;        /* a spool and a roll together mean "put the roll on the spool"
                              * (fm_flow_init leaves it off; the caller sets it) */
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

/* Feeds a code that is already classified: used after a lookup, with the
 * time the code was scanned. kind FM_KIND_NONE = the lookup said "something
 * else" (a project, say) and counts as a wrong code. */
void fm_flow_feed(fm_flow_t *f, const fm_code_t *c, uint32_t now_ms, fm_out_t *out);

/* Call about once a second. */
fm_tick_t fm_flow_tick(fm_flow_t *f, uint32_t now_ms);

/* True while a thing is held and its window is open; *left_ms = time left. */
bool fm_flow_waiting(const fm_flow_t *f, uint32_t now_ms, uint32_t *left_ms);
