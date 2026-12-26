/*
 * Filametrics mode: scans are handled on the bridge itself instead of being
 * sent to MQTT. First the thing (roll or spool), then the place (storage
 * location or printer) within a set time; then the move is booked at
 * Filametrics (see fmclient.h). This file joins the scan sequence (fmflow.h),
 * the lookups and bookings (fmclient.h) and the timer for reminder and expiry,
 * and reports what happened as events; main.c turns those into sound and light.
 */
#pragma once

#include <stddef.h>

#include "fmclient.h"

typedef enum {
    FMM_READING,        /* an unknown label is being looked up (no verdict yet) */
    FMM_ITEM,           /* a roll or spool was recognised: now scan the place */
    FMM_REPLACED,       /* ... and it replaced the one held before */
    FMM_BOOKING,        /* the place was recognised: the booking has begun */
    FMM_REMIND,         /* still waiting for the place */
    FMM_EXPIRED,        /* the time between thing and place ran out */
    FMM_ORDER,          /* a place was scanned before any thing */
    FMM_WRONG,          /* not a code this mode can use */
    FMM_SECOND,         /* another thing while one is held (replacing is off) */
    FMM_LOOKUP_FAILED,  /* the label could not be looked up (see result) */
    FMM_RESULT,         /* a booking finished, was queued or was refused (see result) */
    FMM_EMPTY,          /* an empty spool was read: now scan the refill roll (or a roll was read, then the spool) */
} fmm_event_t;

typedef struct {
    /* `text` is a short English line for the log. `r` is set for
     * FMM_LOOKUP_FAILED and FMM_RESULT. `window_ms` is the open time for
     * FMM_ITEM and FMM_REPLACED. Called on the scan, timer or booking task:
     * do not block. */
    void (*on_event)(fmm_event_t ev, const char *text, const fmc_result_t *r, unsigned window_ms);
} fmm_callbacks_t;

/* Reads the saved settings and starts. Call once, after WiFi has been started. */
void fmmode_start(const fmm_callbacks_t *cb);

/* Hands over one scanned text. Safe to call from the BLE task; it only queues. */
bool fmmode_scan(const char *code, size_t len);

/* Seconds left for the place while a thing is held, else -1. */
int fmmode_wait_left_s(void);
