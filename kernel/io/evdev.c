/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Input events for programs. See include/vibeos/evdev.h.
 *
 * One lock over everything, a driver's own (vibeos_dev_lock), which masks
 * interrupts: the drivers report from theirs. Nothing is called with it held. */

#include "vibeos/evdev.h"

typedef struct {
    uint8_t open, revoked;
    uint32_t dev;
    /* Free running; a place in the queue is one of these modulo its size. `whole`
     * is the end of the last packet: a reader never sees half of one. */
    uint32_t head, whole, tail;
    vibeos_evdev_event_t q[VIBEOS_EVDEV_QUEUE];
} evdev_client_t;

static vibeos_dev_lock_t g_lock = VIBEOS_DEV_LOCK("evdev");
/* quota: none - the devices open to root and group input alone, a compositor's, and
 * sixteen are several of those. */
static evdev_client_t g_client[VIBEOS_EVDEV_CLIENTS];
static uint8_t g_present[VIBEOS_EVDEV_DEVICES];
static int g_grab[VIBEOS_EVDEV_DEVICES];          /* a client plus one; 0 nobody */
static int g_console_off;                         /* the console hears no key */
static uint8_t g_held[VIBEOS_EVDEV_DEVICES][VIBEOS_EVDEV_KEY_BYTES];
static uint8_t g_e0, g_skip;                      /* the scan codes' prefixes */
static vibeos_evdev_stats_t g_stats;

static int bit(const uint8_t *map, uint32_t n) {
    return (map[n / 8u] >> (n % 8u)) & 1;
}

static void put_bit(uint8_t *map, uint32_t n, int on) {
    uint8_t m = (uint8_t)(1u << (n % 8u));

    map[n / 8u] = (uint8_t)(on ? map[n / 8u] | m : map[n / 8u] & (uint8_t)~m);
}

static void queue(evdev_client_t *c, uint16_t type, uint16_t code, int32_t value, uint64_t tick) {
    vibeos_evdev_event_t *e;

    if (c->head - c->tail == VIBEOS_EVDEV_QUEUE) {
        /* Linux's answer to a client that does not read: all of it goes, and
         * SYN_DROPPED says so, for the client to ask what is held now. */
        g_stats.overflowed++;
        c->tail = c->head;
        c->whole = c->head;
        e = &c->q[c->head++ % VIBEOS_EVDEV_QUEUE];
        e->tick = tick;
        e->type = VIBEOS_EV_SYN;
        e->code = VIBEOS_SYN_DROPPED;
        e->value = 0;
    }
    e = &c->q[c->head++ % VIBEOS_EVDEV_QUEUE];
    e->tick = tick;
    e->type = type;
    e->code = code;
    e->value = value;
    if (type == VIBEOS_EV_SYN) {
        c->whole = c->head;
    }
}

/* To the client that grabbed the device, or to all of its clients. */
static int report(uint32_t dev, uint32_t type, uint32_t code, int32_t value, uint64_t tick) {
    int i, told = 0;

    g_stats.events++;
    for (i = 0; i < (int)VIBEOS_EVDEV_CLIENTS; i++) {
        evdev_client_t *c = &g_client[i];

        if (c->open && !c->revoked && c->dev == dev && (g_grab[dev] == 0 || g_grab[dev] == i + 1)) {
            queue(c, (uint16_t)type, (uint16_t)code, value, tick);
            told = 1;
        }
    }
    return told;
}

/* A key or a button, as the device says it. Pressed again without having been
 * released is the keyboard repeating it. */
static int key(uint32_t dev, uint32_t code, int down, uint64_t tick) {
    int was = bit(g_held[dev], code);

    if (!down && !was) {
        return 0;
    }
    put_bit(g_held[dev], code, down);
    return report(dev, VIBEOS_EV_KEY, code, !down ? 0 : was ? 2 : 1, tick);
}

/* Set 1 numbers its keys as Linux does up to F10 and the keypad; what follows an
 * E0 has numbers of its own. 0: a code no key has. */
static uint32_t plain_key(uint32_t code) {
    return code <= 0x53u || (code >= 0x56u && code <= 0x58u) ? code : code == 0x54u ? VIBEOS_KEY_SYSRQ : 0u;
}

static uint32_t e0_key(uint32_t code) {
    static const uint8_t map[][2] = {
        {0x1C, 96}, {0x1D, 97}, {0x35, 98}, {0x37, 99}, {0x38, 100}, {0x47, 102}, {0x48, 103},
        {0x49, 104}, {0x4B, 105}, {0x4D, 106}, {0x4F, 107}, {0x50, 108}, {0x51, 109}, {0x52, 110},
        {0x53, 111}, {0x5B, 125}, {0x5C, 126}, {0x5D, 127},
    };
    uint32_t i;

    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (map[i][0] == code) {
            return map[i][1];
        }
    }
    return 0u;       /* the false Shift around Print Screen among them */
}

void vibeos_evdev_attach(uint32_t dev) {
    if (dev < VIBEOS_EVDEV_DEVICES) {
        __atomic_store_n(&g_present[dev], 1u, __ATOMIC_RELEASE);
    }
}

int vibeos_evdev_present(uint32_t dev) {
    return dev < VIBEOS_EVDEV_DEVICES && __atomic_load_n(&g_present[dev], __ATOMIC_ACQUIRE) != 0u;
}

void vibeos_evdev_console_set(int on) {
    __atomic_store_n(&g_console_off, !on, __ATOMIC_RELEASE);
}

int vibeos_evdev_console(void) {
    return !__atomic_load_n(&g_console_off, __ATOMIC_ACQUIRE);
}

int vibeos_evdev_scancode(uint8_t sc, uint64_t tick) {
    const uint32_t dev = VIBEOS_EVDEV_KEYBOARD;
    uint32_t code;
    int grabbed;

    if (vibeos_dev_lock(&g_lock) != 0) {
        return !vibeos_evdev_console();
    }
    grabbed = g_grab[dev] != 0 || !vibeos_evdev_console();
    if (g_skip > 0u) {
        g_skip--;
        code = 0u;
    } else if (sc == 0xE1u) {
        /* Pause has no release: it is pressed and released in one. */
        g_skip = 5u;
        g_e0 = 0;
        if (key(dev, VIBEOS_KEY_PAUSE, 1, tick)) {
            (void)report(dev, VIBEOS_EV_SYN, VIBEOS_SYN_REPORT, 0, tick);
        }
        sc = 0x80u;
        code = VIBEOS_KEY_PAUSE;
    } else if (sc == 0xE0u) {
        g_e0 = 1;
        code = 0u;
    } else {
        code = g_e0 ? e0_key(sc & 0x7Fu) : plain_key(sc & 0x7Fu);
        g_e0 = 0;
    }
    if (code != 0u && key(dev, code, (sc & 0x80u) == 0u, tick)) {
        (void)report(dev, VIBEOS_EV_SYN, VIBEOS_SYN_REPORT, 0, tick);
    }
    vibeos_dev_unlock(&g_lock);
    return grabbed;
}

int vibeos_evdev_pointer(int32_t dx, int32_t dy, uint32_t buttons, uint64_t tick) {
    const uint32_t dev = VIBEOS_EVDEV_MOUSE;
    uint32_t i;
    int told = 0;

    if (vibeos_dev_lock(&g_lock) != 0) {
        return 0;
    }
    for (i = 0; i < 3u; i++) {
        int down = (int)((buttons >> i) & 1u);

        if (down != bit(g_held[dev], VIBEOS_BTN_LEFT + i)) {
            told |= key(dev, VIBEOS_BTN_LEFT + i, down, tick);
        }
    }
    if (dx != 0) {
        told |= report(dev, VIBEOS_EV_REL, VIBEOS_REL_X, dx, tick);
    }
    if (dy != 0) {
        told |= report(dev, VIBEOS_EV_REL, VIBEOS_REL_Y, dy, tick);
    }
    if (told) {
        (void)report(dev, VIBEOS_EV_SYN, VIBEOS_SYN_REPORT, 0, tick);
    }
    vibeos_dev_unlock(&g_lock);
    return told;
}

/* The open client of that number, under the lock. */
static evdev_client_t *client(int i) {
    if (i < 0 || i >= (int)VIBEOS_EVDEV_CLIENTS || !g_client[i].open) {
        g_stats.bad_client++;
        return 0;
    }
    return &g_client[i];
}

int vibeos_evdev_open(uint32_t dev) {
    int i, r = -1;

    if (!vibeos_evdev_present(dev) || vibeos_dev_lock(&g_lock) != 0) {
        return -1;
    }
    for (i = 0; i < (int)VIBEOS_EVDEV_CLIENTS && r < 0; i++) {
        if (!g_client[i].open) {
            g_client[i].open = 1;
            g_client[i].revoked = 0;
            g_client[i].dev = dev;
            g_client[i].head = g_client[i].whole = g_client[i].tail = 0;
            r = i;
        }
    }
    vibeos_dev_unlock(&g_lock);
    return r;
}

static void let_go(int i) {
    if (g_grab[g_client[i].dev] == i + 1) {
        g_grab[g_client[i].dev] = 0;
    }
}

void vibeos_evdev_close(int i) {
    evdev_client_t *c;

    if (vibeos_dev_lock(&g_lock) != 0) {
        return;
    }
    c = client(i);
    if (c) {
        let_go(i);
        c->open = 0;
    }
    vibeos_dev_unlock(&g_lock);
}

int vibeos_evdev_read(int i, vibeos_evdev_event_t *out, uint32_t max) {
    evdev_client_t *c;
    int n = 0;

    if (vibeos_dev_lock(&g_lock) != 0) {
        return 0;
    }
    c = client(i);
    if (!c || c->revoked) {
        n = -1;
    }
    while (n >= 0 && (uint32_t)n < max && c->tail != c->whole) {
        out[n++] = c->q[c->tail++ % VIBEOS_EVDEV_QUEUE];
    }
    vibeos_dev_unlock(&g_lock);
    return n;
}

int vibeos_evdev_ready(int i) {
    evdev_client_t *c;
    int r;

    if (vibeos_dev_lock(&g_lock) != 0) {
        return 0;
    }
    c = client(i);
    r = !c || c->revoked ? -1 : c->tail != c->whole;
    vibeos_dev_unlock(&g_lock);
    return r;
}

int vibeos_evdev_grab(int i, int on) {
    evdev_client_t *c;
    int r = -2;

    if (vibeos_dev_lock(&g_lock) != 0) {
        return -1;
    }
    c = client(i);
    if (c && on) {
        r = g_grab[c->dev] != 0 ? -1 : 0;
        if (r == 0) {
            g_grab[c->dev] = i + 1;
        }
    } else if (c && g_grab[c->dev] == i + 1) {
        let_go(i);
        r = 0;
    }
    vibeos_dev_unlock(&g_lock);
    return r;
}

void vibeos_evdev_revoke(int i) {
    evdev_client_t *c;

    if (vibeos_dev_lock(&g_lock) != 0) {
        return;
    }
    c = client(i);
    if (c) {
        let_go(i);
        c->revoked = 1;
    }
    vibeos_dev_unlock(&g_lock);
}

void vibeos_evdev_flush(int i) {
    evdev_client_t *c;

    if (vibeos_dev_lock(&g_lock) != 0) {
        return;
    }
    c = client(i);
    if (c) {
        c->tail = c->whole;
    }
    vibeos_dev_unlock(&g_lock);
}

void vibeos_evdev_held(uint32_t dev, uint8_t out[VIBEOS_EVDEV_KEY_BYTES]) {
    uint32_t i;

    if (vibeos_dev_lock(&g_lock) != 0) {
        return;
    }
    for (i = 0; i < VIBEOS_EVDEV_KEY_BYTES; i++) {
        out[i] = g_held[dev % VIBEOS_EVDEV_DEVICES][i];
    }
    vibeos_dev_unlock(&g_lock);
}

const vibeos_evdev_ident_t *vibeos_evdev_ident(uint32_t dev) {
    static const vibeos_evdev_ident_t ident[VIBEOS_EVDEV_DEVICES] = {
        [VIBEOS_EVDEV_KEYBOARD] = { "AT Translated Set 2 keyboard", "isa0060/serio0/input0",
                                    { 0x11u, 1u, 1u, 0xAB41u }, 0 },
        [VIBEOS_EVDEV_MOUSE] = { "PS/2 Generic Mouse", "isa0060/serio1/input0",
                                 { 0x11u, 2u, 1u, 0 }, 1u },   /* it moves a pointer */
    };

    return &ident[dev == VIBEOS_EVDEV_MOUSE ? VIBEOS_EVDEV_MOUSE : VIBEOS_EVDEV_KEYBOARD];
}

void vibeos_evdev_codes(uint32_t dev, uint32_t type, uint8_t out[VIBEOS_EVDEV_KEY_BYTES]) {
    uint32_t i;

    for (i = 0; i < VIBEOS_EVDEV_KEY_BYTES; i++) {
        out[i] = 0;
    }
    if (type == VIBEOS_EV_SYN) {      /* asked of type 0: which types there are */
        put_bit(out, VIBEOS_EV_SYN, 1);
        put_bit(out, VIBEOS_EV_KEY, 1);
        put_bit(out, dev == VIBEOS_EVDEV_KEYBOARD ? VIBEOS_EV_REP : VIBEOS_EV_REL, 1);
    } else if (type == VIBEOS_EV_KEY && dev == VIBEOS_EVDEV_KEYBOARD) {
        for (i = 1; i < 0x80u; i++) {
            put_bit(out, plain_key(i) ? plain_key(i) : VIBEOS_KEY_PAUSE, 1);
            put_bit(out, e0_key(i) ? e0_key(i) : VIBEOS_KEY_PAUSE, 1);
        }
    } else if (type == VIBEOS_EV_KEY) {
        for (i = 0; i < 3u; i++) {
            put_bit(out, VIBEOS_BTN_LEFT + i, 1);
        }
    } else if (type == VIBEOS_EV_REL && dev == VIBEOS_EVDEV_MOUSE) {
        put_bit(out, VIBEOS_REL_X, 1);
        put_bit(out, VIBEOS_REL_Y, 1);
    }
}

void vibeos_evdev_stats(vibeos_evdev_stats_t *out) {
    if (vibeos_dev_lock(&g_lock) != 0) {
        return;
    }
    *out = g_stats;
    vibeos_dev_unlock(&g_lock);
}

void vibeos_evdev_report(vibeos_dev_write_fn out, void *ctx) {
    vibeos_evdev_stats_t s = {0, 0, 0};
    vibeos_devline_t l;

    vibeos_evdev_stats(&s);
    vibeos_devline_start(&l, "[EVDEV] events=");
    vibeos_devline_hex(&l, s.events);
    vibeos_devline_str(&l, " overflowed=");
    vibeos_devline_hex(&l, s.overflowed);
    vibeos_devline_str(&l, " MUSTBEZERO evdev_bad_client=");
    vibeos_devline_hex(&l, s.bad_client);
    vibeos_devline_end(&l, out, ctx);
}

void vibeos_evdev_reset(void) {
    uint32_t i, k;

    for (i = 0; i < VIBEOS_EVDEV_CLIENTS; i++) {
        g_client[i].open = 0;
    }
    for (i = 0; i < VIBEOS_EVDEV_DEVICES; i++) {
        g_present[i] = 0;
        g_grab[i] = 0;
        for (k = 0; k < VIBEOS_EVDEV_KEY_BYTES; k++) {
            g_held[i][k] = 0;
        }
    }
    g_e0 = g_skip = g_console_off = 0;
    g_stats.events = g_stats.overflowed = g_stats.bad_client = 0;
}
