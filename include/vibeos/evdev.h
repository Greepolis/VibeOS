/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef VIBEOS_EVDEV_H
#define VIBEOS_EVDEV_H

/* What the keyboard and the mouse did, for programs (kernel/io/evdev.c; phase DE0 of
 * docs/ui-design/desktop-environments.md): Linux's /dev/input/event*, which every
 * Wayland compositor reads.
 *
 * The drivers report from their interrupts; each open description is a client with
 * a queue of its own. The console goes on taking its characters from the
 * keyboard's driver, beside this and not through it, unless a client has grabbed
 * the keyboard.
 *
 * Types and codes are Linux's (linux/input-event-codes.h), compared with the
 * host's by linux_layout_tests.c. */

#include <stdint.h>

#include "vibeos/device.h"

#define VIBEOS_EVDEV_KEYBOARD 0u
#define VIBEOS_EVDEV_MOUSE    1u
#define VIBEOS_EVDEV_DEVICES  2u
#define VIBEOS_EVDEV_CLIENTS  16u
#define VIBEOS_EVDEV_QUEUE    256u   /* events a client may leave unread */

#define VIBEOS_EV_SYN 0x00u
#define VIBEOS_EV_KEY 0x01u
#define VIBEOS_EV_REL 0x02u
#define VIBEOS_EV_REP 0x14u
#define VIBEOS_EV_MAX 0x1Fu
#define VIBEOS_KEY_MAX 0x2FFu
#define VIBEOS_KEY_SYSRQ 99u
#define VIBEOS_KEY_PAUSE 119u
#define VIBEOS_BTN_LEFT 0x110u
#define VIBEOS_BTN_RIGHT 0x111u
#define VIBEOS_BTN_MIDDLE 0x112u
#define VIBEOS_REL_X 0x00u
#define VIBEOS_REL_Y 0x01u
#define VIBEOS_SYN_REPORT 0u
#define VIBEOS_SYN_DROPPED 3u

#define VIBEOS_EVDEV_KEY_BYTES 96u   /* a bit for each code up to VIBEOS_KEY_MAX */

typedef struct {
    uint64_t tick;       /* ks_ticks' clock */
    uint16_t type, code;
    int32_t value;       /* a key: 1 down, 0 up, 2 held; a movement: how far */
} vibeos_evdev_event_t;

/* What a device says it is, in Linux's words for the same hardware: a program knows
 * a keyboard by them. Asked of the file and read under /sys. */
typedef struct {
    const char *name, *phys;
    uint16_t id[4];        /* the bus, the vendor, the product, the version */
    uint8_t properties;    /* a bit for each INPUT_PROP_* */
} vibeos_evdev_ident_t;

typedef struct {
    uint64_t events;       /* reported by the drivers */
    uint64_t overflowed;   /* times a client's queue filled and it was told so */
    uint64_t bad_client;   /* MUST BE ZERO: a client number that is not open */
} vibeos_evdev_stats_t;

/* ---- the drivers' side, from an interrupt ---- */

void vibeos_evdev_attach(uint32_t dev);
int vibeos_evdev_present(uint32_t dev);
const vibeos_evdev_ident_t *vibeos_evdev_ident(uint32_t dev);   /* never null */
/* A byte of the keyboard's scan code set 1. Whether the console is to leave it
 * alone: a client has the keyboard to itself, or the console was told to. */
int vibeos_evdev_scancode(uint8_t sc, uint64_t tick);
/* Whether a key is the console's too (KDSKBMODE): not while a graphic session is on it. */
void vibeos_evdev_console_set(int on);
int vibeos_evdev_console(void);
/* A mouse's packet: movement, down the screen positive, and the buttons held, left,
 * right and middle from bit 0. Whether a client was told. */
int vibeos_evdev_pointer(int32_t dx, int32_t dy, uint32_t buttons, uint64_t tick);

/* ---- a program's side ---- */

int vibeos_evdev_open(uint32_t dev);     /* a client, or -1: no such device, no room */
void vibeos_evdev_close(int client);
/* Whole packets only: how many events, 0 for none yet, -1 once revoked. */
int vibeos_evdev_read(int client, vibeos_evdev_event_t *out, uint32_t max);
int vibeos_evdev_ready(int client);      /* 1, 0, or -1 once revoked */
int vibeos_evdev_grab(int client, int on);   /* 0; -1 somebody has it; -2 it is not yours */
void vibeos_evdev_revoke(int client);
void vibeos_evdev_flush(int client);
/* The keys held now, and the codes of `type` the device can report. */
void vibeos_evdev_held(uint32_t dev, uint8_t out[VIBEOS_EVDEV_KEY_BYTES]);
void vibeos_evdev_codes(uint32_t dev, uint32_t type, uint8_t out[VIBEOS_EVDEV_KEY_BYTES]);

void vibeos_evdev_stats(vibeos_evdev_stats_t *out);
void vibeos_evdev_report(vibeos_dev_write_fn out, void *ctx);
void vibeos_evdev_reset(void);   /* for tests */

#endif
