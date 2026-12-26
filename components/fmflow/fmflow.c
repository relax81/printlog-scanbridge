#include "fmflow.h"

#include <ctype.h>
#include <string.h>

static bool is_uuid(const char *s)
{
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') {
                return false;
            }
        } else if (!isxdigit((unsigned char)s[i])) {
            return false;
        }
    }
    return true;
}

static void take_uuid(const char *s, fm_code_t *out)
{
    for (int i = 0; i < 36; i++) {
        out->id[i] = (char)tolower((unsigned char)s[i]);
    }
    out->id[36] = 0;
}

fm_kind_t fm_parse(const char *code, fm_code_t *out)
{
    fm_code_t tmp;
    if (out == NULL) {
        out = &tmp;
    }
    out->kind = FM_KIND_NONE;
    out->id[0] = 0;
    if (code == NULL) {
        return FM_KIND_NONE;
    }
    const char *p = strstr(code, "/by-resource/");
    if (p != NULL) {
        p += strlen("/by-resource/");
        fm_kind_t k = FM_KIND_NONE;
        if (strncmp(p, "spools/", 7) == 0) {
            k = FM_KIND_SPOOL;
            p += 7;
        } else if (strncmp(p, "filaments/", 10) == 0) {
            k = FM_KIND_FILAMENT;
            p += 10;
        } else if (strncmp(p, "locations/", 10) == 0) {
            k = FM_KIND_LOCATION;
            p += 10;
        }
        if (k != FM_KIND_NONE && strlen(p) >= 36 && is_uuid(p)) {
            take_uuid(p, out);
            out->kind = k;
        }
        return out->kind;
    }
    p = strstr(code, "/qrcodes/");
    if (p == NULL) {
        p = strstr(code, "/qrcode/");
    }
    if (p != NULL) {
        const char *u = strrchr(p, '/') + 1;
        if (strlen(u) >= 36 && is_uuid(u)) {
            take_uuid(u, out);
            out->kind = FM_KIND_LABEL;
        }
    }
    return out->kind;
}

void fm_flow_init(fm_flow_t *f, uint32_t window_ms, uint32_t remind_ms, bool replace)
{
    memset(f, 0, sizeof(*f));
    f->window_ms = window_ms;
    f->remind_ms = remind_ms;
    f->replace = replace;
}

static bool expired(const fm_flow_t *f, uint32_t now)
{
    return (uint32_t)(now - f->since_ms) >= f->window_ms;
}

void fm_flow_scan(fm_flow_t *f, const char *code, uint32_t now_ms, fm_out_t *out)
{
    fm_code_t c;
    fm_parse(code, &c);
    if (c.kind == FM_KIND_LABEL) {
        memset(out, 0, sizeof(*out));
        out->act = FM_ACT_RESOLVE;
        out->item = c;
        return;
    }
    fm_flow_feed(f, &c, now_ms, out);
}

void fm_flow_feed(fm_flow_t *f, const fm_code_t *cc, uint32_t now_ms, fm_out_t *out)
{
    memset(out, 0, sizeof(*out));
    fm_code_t c = *cc;
    fm_kind_t k = c.kind;

    if (f->holding && expired(f, now_ms)) {
        f->holding = false;     /* the tick may not have run yet */
    }

    if (k == FM_KIND_NONE || k == FM_KIND_LABEL) {
        out->act = FM_ACT_WRONG_ERR;
        return;
    }
    if (k == FM_KIND_LOCATION) {
        if (!f->holding) {
            out->act = FM_ACT_ORDER_ERR;
            out->target = c;
            return;
        }
        out->act = FM_ACT_BOOK;
        out->item = f->item;
        out->target = c;
        f->holding = false;
        return;
    }
    /* a spool or a roll */
    if (f->holding && f->refill &&
        ((f->item.kind == FM_KIND_SPOOL && k == FM_KIND_FILAMENT) ||
         (f->item.kind == FM_KIND_FILAMENT && k == FM_KIND_SPOOL))) {
        /* The one held and the new one are a roll and a spool: the roll goes on
         * the spool (it is only done if the spool is empty; that is checked
         * when it is booked). */
        out->act = FM_ACT_LOAD;
        out->item = k == FM_KIND_FILAMENT ? c : f->item;
        out->target = k == FM_KIND_SPOOL ? c : f->item;
        f->holding = false;
        return;
    }
    if (f->holding && !f->replace) {
        out->act = FM_ACT_SECOND_ERR;
        out->item = f->item;
        return;
    }
    out->act = f->holding ? FM_ACT_REPLACED : FM_ACT_ITEM;
    out->item = c;
    f->item = c;
    f->holding = true;
    f->since_ms = now_ms;
    f->last_remind_ms = now_ms;
}

fm_tick_t fm_flow_tick(fm_flow_t *f, uint32_t now_ms)
{
    if (!f->holding) {
        return FM_TICK_NONE;
    }
    if (expired(f, now_ms)) {
        f->holding = false;
        return FM_TICK_EXPIRED;
    }
    if (f->remind_ms > 0 && (uint32_t)(now_ms - f->last_remind_ms) >= f->remind_ms) {
        f->last_remind_ms = now_ms;
        return FM_TICK_REMIND;
    }
    return FM_TICK_NONE;
}

bool fm_flow_waiting(const fm_flow_t *f, uint32_t now_ms, uint32_t *left_ms)
{
    if (!f->holding || expired(f, now_ms)) {
        return false;
    }
    if (left_ms != NULL) {
        *left_ms = f->window_ms - (uint32_t)(now_ms - f->since_ms);
    }
    return true;
}
