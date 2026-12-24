/*
 * Books a scanned thing into a scanned place at Filametrics, over HTTPS.
 *
 * What it does for one booking, in order:
 *   1. a spool is looked up (GET /api/spools/<id>) to find the roll on it;
 *      a roll scanned directly needs no lookup,
 *   2. the roll is moved (PATCH /api/filaments/<id> with {"location_id": ...}).
 *      That is the only write the bridge makes, and it needs a Pro plan.
 *
 * A booking is kept until Filametrics has taken it: it sits in a short queue
 * that survives a power cut (NVS), is retried with growing pauses when the
 * network or the server fails, and is dropped only when Filametrics refuses
 * it for good (unknown roll or place, printer full). A refused key (401/403)
 * parks the queue until the problem is fixed, because retrying cannot help.
 *
 * The API key is read from the saved settings for each request and is never
 * logged or reported. The certificate is always checked.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "fmflow.h"

typedef struct {
    bool ok;             /* the booking is done (or, in a dry run, would be) */
    bool dry;
    bool queued;         /* not done, kept for a retry (or parked) */
    bool refused;        /* Filametrics said no for good; the booking is dropped */
    char reason[16];     /* short code: moved dry net time rate auth pro server notfound empty refused */
    char place[48];      /* name of the place, when known */
    char detail[96];     /* what Filametrics said, shortened */
    char item[9];        /* first characters of the roll or spool id, for the log */
} fmc_result_t;

typedef struct {
    /* Runs on the worker task (or the scan task for "parked"): do not block. */
    void (*on_result)(const fmc_result_t *r);
} fmc_callbacks_t;

typedef struct {
    char    kind;            /* 's' spool, 'f' roll */
    char    item[9];
    char    place[9];
    int     tries;
    bool    parked;
    char    last[16];        /* reason of the last attempt */
    int64_t age_s;           /* -1 = unknown (no clock then) */
} fmc_entry_t;

void fmclient_init(const fmc_callbacks_t *cb);

/*
 * What a .../qrcodes/<uuid> label points to (GET /api/qr-codes/<uuid>), kept
 * per label in flash so every label is looked up only once. Blocks for the
 * length of one request: call it from a task, not from the BLE callback.
 * true: *out holds the kind (FM_KIND_NONE = a thing the bridge does not use,
 * such as a project) and the id. false: *err says why (no network, key, ...).
 */
bool fmclient_resolve(const char *qr_uuid, fm_code_t *out, fmc_result_t *err);

/* Queues a booking and starts working on it. false: the queue is full. */
bool fmclient_book(fm_kind_t item_kind, const char *item_id, const char *place_id);

int  fmclient_queued(void);
bool fmclient_paused(void);          /* head of the queue is parked: key, plan or password */
int  fmclient_list(fmc_entry_t *out, int max);
void fmclient_discard(int index);       /* -1 = all */
void fmclient_retry_now(void);          /* un-park and try again right away */
