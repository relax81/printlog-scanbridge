/* Host test of the scan sequence: gcc -I components/fmflow/include tests/host/test_fmflow.c components/fmflow/fmflow.c */
#include <stdio.h>
#include <string.h>

#include "fmflow.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

#define U1 "11111111-aaaa-4bbb-8ccc-222222222222"
#define U2 "33333333-AAAA-4BBB-8CCC-444444444444"
#define BASE "https://api.myfilametrics.com/api/qr-codes/by-resource/"
#define SPOOL BASE "spools/" U1
#define ROLL BASE "filaments/" U1
#define LOC BASE "locations/" U2

int main(void)
{
    fm_code_t c;
    CHECK(fm_parse(SPOOL, &c) == FM_KIND_SPOOL && strcmp(c.id, U1) == 0);
    CHECK(fm_parse(ROLL, &c) == FM_KIND_FILAMENT);
    CHECK(fm_parse(LOC, &c) == FM_KIND_LOCATION);
    CHECK(strcmp(c.id, "33333333-aaaa-4bbb-8ccc-444444444444") == 0);   /* lower case */
    CHECK(fm_parse("https://app.myfilametrics.com/qrcodes/" U1, &c) == FM_KIND_LABEL);
    CHECK(fm_parse("L-ABCD", &c) == FM_KIND_NONE);
    CHECK(fm_parse(BASE "printers/" U1, &c) == FM_KIND_NONE);
    CHECK(fm_parse(BASE "spools/not-a-uuid", &c) == FM_KIND_NONE);
    CHECK(fm_parse(NULL, &c) == FM_KIND_NONE);

    fm_flow_t f;
    fm_out_t o;
    fm_flow_init(&f, 30000, 10000, true);

    /* the place first: complaint, nothing held */
    fm_flow_scan(&f, LOC, 1000, &o);
    CHECK(o.act == FM_ACT_ORDER_ERR);

    /* spool, then place: booked */
    fm_flow_scan(&f, SPOOL, 2000, &o);
    CHECK(o.act == FM_ACT_ITEM);
    uint32_t left = 0;
    CHECK(fm_flow_waiting(&f, 12000, &left) && left == 20000);
    fm_flow_scan(&f, LOC, 12000, &o);
    CHECK(o.act == FM_ACT_BOOK && o.item.kind == FM_KIND_SPOOL && strcmp(o.target.id, "33333333-aaaa-4bbb-8ccc-444444444444") == 0);
    CHECK(!fm_flow_waiting(&f, 12001, NULL));
    fm_flow_scan(&f, LOC, 12100, &o);
    CHECK(o.act == FM_ACT_ORDER_ERR);                 /* nothing held any more */

    /* a second thing replaces the first */
    fm_flow_scan(&f, SPOOL, 0, &o);
    fm_flow_scan(&f, ROLL, 500, &o);
    CHECK(o.act == FM_ACT_REPLACED);
    fm_flow_scan(&f, LOC, 900, &o);
    CHECK(o.act == FM_ACT_BOOK && o.item.kind == FM_KIND_FILAMENT);

    /* replacing off: complain, keep the first */
    fm_flow_init(&f, 30000, 0, false);
    fm_flow_scan(&f, SPOOL, 0, &o);
    fm_flow_scan(&f, ROLL, 100, &o);
    CHECK(o.act == FM_ACT_SECOND_ERR);
    fm_flow_scan(&f, LOC, 200, &o);
    CHECK(o.act == FM_ACT_BOOK && o.item.kind == FM_KIND_SPOOL);

    /* wrong codes never disturb what is held */
    fm_flow_init(&f, 30000, 0, true);
    fm_flow_scan(&f, SPOOL, 0, &o);
    fm_flow_scan(&f, "A-1234", 100, &o);
    CHECK(o.act == FM_ACT_WRONG_ERR);
    fm_flow_scan(&f, "https://app.myfilametrics.com/qrcodes/" U1, 200, &o);
    CHECK(o.act == FM_ACT_RESOLVE && strcmp(o.item.id, U1) == 0);
    CHECK(fm_flow_waiting(&f, 300, NULL));          /* asking does not disturb what is held */

    /* a label that turned out to be a place, fed after the lookup */
    {
        fm_code_t r = { .kind = FM_KIND_LOCATION };
        strcpy(r.id, "55555555-aaaa-4bbb-8ccc-666666666666");
        fm_flow_feed(&f, &r, 400, &o);
        CHECK(o.act == FM_ACT_BOOK && strcmp(o.target.id, r.id) == 0);
        /* a label that turned out to be a roll */
        r.kind = FM_KIND_FILAMENT;
        fm_flow_feed(&f, &r, 500, &o);
        CHECK(o.act == FM_ACT_ITEM);
        /* a label that is neither */
        r.kind = FM_KIND_NONE;
        fm_flow_feed(&f, &r, 600, &o);
        CHECK(o.act == FM_ACT_WRONG_ERR);
        CHECK(fm_flow_waiting(&f, 700, NULL));
    }

    /* reminder and expiry */
    fm_flow_init(&f, 30000, 10000, true);
    fm_flow_scan(&f, SPOOL, 1000, &o);
    CHECK(fm_flow_tick(&f, 5000) == FM_TICK_NONE);
    CHECK(fm_flow_tick(&f, 11000) == FM_TICK_REMIND);
    CHECK(fm_flow_tick(&f, 12000) == FM_TICK_NONE);
    CHECK(fm_flow_tick(&f, 21000) == FM_TICK_REMIND);
    CHECK(fm_flow_tick(&f, 31000) == FM_TICK_EXPIRED);
    CHECK(fm_flow_tick(&f, 32000) == FM_TICK_NONE);
    fm_flow_scan(&f, LOC, 33000, &o);
    CHECK(o.act == FM_ACT_ORDER_ERR);                 /* forgotten after expiry */

    /* expiry noticed by the scan itself, before a tick ran */
    fm_flow_scan(&f, SPOOL, 100000, &o);
    fm_flow_scan(&f, LOC, 131000, &o);
    CHECK(o.act == FM_ACT_ORDER_ERR);

    /* the millisecond clock wraps */
    fm_flow_init(&f, 30000, 0, true);
    fm_flow_scan(&f, SPOOL, 0xFFFFFF00u, &o);
    fm_flow_scan(&f, LOC, 5000, &o);
    CHECK(o.act == FM_ACT_BOOK);

    /* no reminder when set to 0 */
    fm_flow_init(&f, 30000, 0, true);
    fm_flow_scan(&f, SPOOL, 0, &o);
    CHECK(fm_flow_tick(&f, 20000) == FM_TICK_NONE);

    /* refill: a spool and a roll together, in either order */
    fm_flow_init(&f, 30000, 0, true);
    f.refill = true;
    fm_flow_scan(&f, SPOOL, 0, &o);
    CHECK(o.act == FM_ACT_ITEM);
    fm_flow_scan(&f, ROLL, 1000, &o);
    CHECK(o.act == FM_ACT_LOAD && o.item.kind == FM_KIND_FILAMENT && o.target.kind == FM_KIND_SPOOL);
    fm_flow_scan(&f, LOC, 2000, &o);
    CHECK(o.act == FM_ACT_ORDER_ERR);                 /* nothing held any more */
    fm_flow_scan(&f, ROLL, 3000, &o);
    fm_flow_scan(&f, SPOOL, 4000, &o);
    CHECK(o.act == FM_ACT_LOAD && o.item.kind == FM_KIND_FILAMENT && o.target.kind == FM_KIND_SPOOL);
    /* two of a kind still replace, and a place still books */
    fm_flow_scan(&f, SPOOL, 5000, &o);
    fm_flow_scan(&f, SPOOL, 6000, &o);
    CHECK(o.act == FM_ACT_REPLACED);
    fm_flow_scan(&f, LOC, 7000, &o);
    CHECK(o.act == FM_ACT_BOOK);
    /* a late roll does not load onto a forgotten spool */
    fm_flow_scan(&f, SPOOL, 10000, &o);
    fm_flow_scan(&f, ROLL, 50000, &o);
    CHECK(o.act == FM_ACT_ITEM);
    /* switched off: as before */
    f.refill = false;
    fm_flow_scan(&f, SPOOL, 60000, &o);
    fm_flow_scan(&f, ROLL, 61000, &o);
    CHECK(o.act == FM_ACT_REPLACED);

    printf(fails ? "%d FAILED\n" : "all ok\n", fails);
    return fails != 0;
}
