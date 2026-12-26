/*
 * Passive piezo buzzer, driven by LEDC PWM.
 *
 * Like the LED, the buzzer has no opinion: the backend decides when a beep is
 * warranted and what it sounds like, the device plays it. Playback runs on its
 * own task so a beep never delays a scan or a verdict.
 *
 * Sounds are the four simple patterns (short, double, triple, falling, at the
 * pitch set on the setup page) and melodies written in RTTTL, the old ring-tone
 * text format. The setup page maps events to sounds.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    SND_OFF = 0, SND_SHORT, SND_DOUBLE, SND_TRIPLE, SND_FALLING,
    SND_HAPPY, SND_SAD, SND_CHIME, SND_ALARM, SND_FANFARE, SND_CUSTOM,
    SND_COUNT
} buzzer_sound_t;

typedef enum {
    BEV_READY = 0,      /* scanner connected and broker reachable, once per boot */
    BEV_SCANNER,        /* the scanner (re)connected */
    BEV_ERROR,          /* the backend said "error", or the verdict was a rejection */
    BEV_UNDELIVERED,    /* a scan could not be delivered */
    BEV_NETLOST,        /* WiFi or broker gone for a while */
    BEV_NETBACK,        /* ...and back */
    /* Filametrics mode only */
    BEV_ITEM,           /* a spool or roll was scanned, now scan the place */
    BEV_REMIND,         /* still waiting for the place (repeats) */
    BEV_DONE,           /* the booking went through at Filametrics */
    BEV_ORDER,          /* a place scanned before any roll */
    BEV_WRONG,          /* not a Filametrics code, or an unsupported one */
    BEV_EXPIRED,        /* the time between roll and place ran out */
    BEV_QUEUED,         /* the booking is saved and waits for the network */
    BEV_APIERR,         /* Filametrics refused the booking */
    BEV_EMPTY,          /* an empty spool was read: now scan the refill roll */
    BEV_COUNT
} buzzer_event_t;

/* Sets up the pin and the playback task. A no-op when no GPIO is configured. */
void buzzer_init(void);

/*
 * Queue `count` beeps of `freq_hz`, each `on_ms` long with `off_ms` between.
 * Returns immediately. Values are clamped here as well as by the parser; a
 * request that would play for more than a few seconds is cut short. Requests
 * are played in order; if the queue is full the new one is dropped, since an
 * old error tone is more useful than a flood of new ones.
 */
void buzzer_play(uint16_t freq_hz, uint16_t on_ms, uint16_t off_ms,
                 uint8_t count);

/* Plays whatever the setup page assigned to the event. Silent when the buzzer
 * is switched off or the event is set to "off". */
void buzzer_event(int ev);

/* The "error" sound; same as buzzer_event(BEV_ERROR). */
void buzzer_play_error(void);

/* Plays a sound (buzzer_sound_t) at the saved pitch and volume. `rtttl` is
 * used for SND_CUSTOM. Silent when the buzzer is switched off. */
void buzzer_sound(int sound, const char *rtttl);

/* Same, with the pitch (Hz), volume (1..100) and maximum drive (duty percent
 * for volume 100) given, right now, saved or not, even when switched off. For
 * the "listen" buttons. */
void buzzer_preview(int sound, int freq, int vol, int max_pct, const char *rtttl);

/* Six short beeps at 8, 12, 16, 25, 33 and 50 percent duty, to find by ear
 * which is loudest on this buzzer. */
void buzzer_compare(int freq);

/* Index of a sound name ("happy", "sad", ...), or -1. */
int buzzer_sound_by_name(const char *name);

/* True if a GPIO was configured and the driver came up. */
bool buzzer_available(void);
