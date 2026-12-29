/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The boot-control record (include/vibeos/bootctl.h). Pure: the loader and the
 * system each read and write the copies their own way. */

#include "vibeos/bootctl.h"
#include "vibeos/partition.h"

/* Bytes 0-7 the magic, 8 the version, 9 the active slot, 10-13 state and tries of
 * each slot, 16-19 the sequence, 508-511 the CRC-32 of all before it; the rest is
 * zero. Little endian. */
static const uint8_t g_magic[8] = {'G', 'I', 'A', 'N', 'O', 'B', 'C', 0};
#define VERSION 1u
#define CRC_AT (VIBEOS_BOOTCTL_SIZE - 4u)

static void put32(uint8_t *p, uint32_t v) {
    uint32_t i;

    for (i = 0; i < 4u; i++) {
        p[i] = (uint8_t)(v >> (8u * i));
    }
}

static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

void vibeos_bootctl_encode(const vibeos_bootctl_t *r, uint8_t out[VIBEOS_BOOTCTL_SIZE]) {
    uint32_t i;

    for (i = 0; i < VIBEOS_BOOTCTL_SIZE; i++) {
        out[i] = i < sizeof(g_magic) ? g_magic[i] : 0u;
    }
    out[8] = VERSION;
    out[9] = r->active;
    for (i = 0; i < VIBEOS_BOOTCTL_SLOTS; i++) {
        out[10u + 2u * i] = r->state[i];
        out[11u + 2u * i] = r->tries[i];
    }
    put32(out + 16, r->seq);
    put32(out + CRC_AT, vibeos_partition_crc32(out, CRC_AT));
}

int vibeos_bootctl_decode(const uint8_t in[VIBEOS_BOOTCTL_SIZE], vibeos_bootctl_t *r) {
    uint32_t i;

    for (i = 0; i < sizeof(g_magic); i++) {
        if (in[i] != g_magic[i]) {
            return -1;
        }
    }
    if (in[8] != VERSION || get32(in + CRC_AT) != vibeos_partition_crc32(in, CRC_AT) ||
        in[9] >= VIBEOS_BOOTCTL_SLOTS) {
        return -1;
    }
    for (i = 0; i < VIBEOS_BOOTCTL_SLOTS; i++) {
        if (in[10u + 2u * i] > (uint8_t)VIBEOS_SLOT_BAD) {
            return -1;
        }
    }
    r->active = in[9];
    for (i = 0; i < VIBEOS_BOOTCTL_SLOTS; i++) {
        r->state[i] = in[10u + 2u * i];
        r->tries[i] = in[11u + 2u * i];
    }
    r->seq = get32(in + 16);
    return 0;
}

int vibeos_bootctl_pick(const uint8_t *a, const uint8_t *b, vibeos_bootctl_t *r, uint32_t *spare) {
    vibeos_bootctl_t ra, rb;
    int have_a = a && vibeos_bootctl_decode(a, &ra) == 0;
    int have_b = b && vibeos_bootctl_decode(b, &rb) == 0;

    if (!have_a && !have_b) {
        return -1;
    }
    /* Newer by the difference, so that the sequence may wrap. */
    if (have_a && (!have_b || (int32_t)(ra.seq - rb.seq) >= 0)) {
        *r = ra;
        *spare = 1u;
    } else {
        *r = rb;
        *spare = 0u;
    }
    return 0;
}

int vibeos_bootctl_choose(vibeos_bootctl_t *r, int *changed) {
    uint32_t turn;

    *changed = 0;
    for (turn = 0; turn < VIBEOS_BOOTCTL_SLOTS; turn++) {
        uint32_t s = r->active;

        if (r->state[s] == (uint8_t)VIBEOS_SLOT_GOOD) {
            break;
        }
        if (r->state[s] == (uint8_t)VIBEOS_SLOT_TRIAL) {
            if (r->tries[s] > 0u) {
                r->tries[s]--;
                *changed = 1;
                break;
            }
            r->state[s] = (uint8_t)VIBEOS_SLOT_BAD;
        }
        r->active = (uint8_t)(1u - s);
        *changed = 1;
    }
    if (turn == VIBEOS_BOOTCTL_SLOTS) {
        return -1;
    }
    r->seq += *changed ? 1u : 0u;
    return (int)r->active;
}

int vibeos_bootctl_good(vibeos_bootctl_t *r, uint32_t running) {
    /* Only a system on trial has anything to say: one started by hand, past the
     * record, must not become the one that starts. */
    if (running >= VIBEOS_BOOTCTL_SLOTS || running != r->active ||
        r->state[running] != (uint8_t)VIBEOS_SLOT_TRIAL) {
        return -1;
    }
    r->state[running] = (uint8_t)VIBEOS_SLOT_GOOD;
    r->tries[running] = 0;
    r->seq++;
    return 0;
}

int vibeos_bootctl_begin(vibeos_bootctl_t *r, uint32_t running) {
    /* The system that is to be fallen back on has to be one that works. */
    if (running >= VIBEOS_BOOTCTL_SLOTS || running != r->active ||
        r->state[running] != (uint8_t)VIBEOS_SLOT_GOOD) {
        return -1;
    }
    r->state[1u - running] = (uint8_t)VIBEOS_SLOT_EMPTY;
    r->tries[1u - running] = 0;
    r->seq++;
    return 0;
}

int vibeos_bootctl_try(vibeos_bootctl_t *r, uint32_t running) {
    if (running >= VIBEOS_BOOTCTL_SLOTS || running != r->active ||
        r->state[running] != (uint8_t)VIBEOS_SLOT_GOOD ||
        r->state[1u - running] != (uint8_t)VIBEOS_SLOT_EMPTY) {
        return -1;
    }
    r->active = (uint8_t)(1u - running);
    r->state[r->active] = (uint8_t)VIBEOS_SLOT_TRIAL;
    r->tries[r->active] = VIBEOS_BOOTCTL_TRIES;
    r->seq++;
    return 0;
}

int vibeos_bootctl_back(vibeos_bootctl_t *r, uint32_t running) {
    if (running >= VIBEOS_BOOTCTL_SLOTS || running != r->active ||
        r->state[1u - running] != (uint8_t)VIBEOS_SLOT_GOOD) {
        return -1;
    }
    r->active = (uint8_t)(1u - running);
    r->seq++;
    return 0;
}
