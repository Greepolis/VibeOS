/* SPDX-License-Identifier: GPL-3.0-or-later */
/* /dev/input/event0 and event1 as files (phase DE0 of
 * docs/ui-design/desktop-environments.md): Linux's evdev interface over
 * vibeos/evdev.h, as libevdev and libinput read it.
 *
 * What a device cannot do is an empty answer or Linux's errno for it: no absolute
 * axes, no lights, no force feedback. Events written to a device are refused;
 * Linux would inject them, and nothing here sends any. */

#include "files_internal.h"
#include "vibeos/devfs.h"
#include "vibeos/evdev.h"
#include "vibeos/linux_layout.h"

#define EV_BATCH 16u

static uint32_t ev_dev(const vibeos_file_t *f) {
    return VIBEOS_DEV_MINOR(f->rdev) - VIBEOS_DEV_EVENT_MINOR;
}

static long ev_read(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    const uint64_t size = sizeof(linux_input_event_t);
    vibeos_evdev_event_t e[EV_BATCH];
    linux_input_event_t out;
    uint64_t done = 0;
    int n, k;

    if (len != 0u && len < size) {
        return -VIBEOS_EINVAL;
    }
    for (;;) {
        const uint32_t mark = ks_wait_mark();

        while ((len - done) / size > 0u) {
            const uint64_t room = (len - done) / size;

            n = vibeos_evdev_read(f->ev_index, e, room < EV_BATCH ? (uint32_t)room : EV_BATCH);
            if (n < 0) {
                return -VIBEOS_ENODEV;
            }
            for (k = 0; k < n; k++) {
                const uint64_t hz = ks_hz();
                /* The clock the reader chose (EVIOCSCLOCKID), as clock_gettime tells it. */
                const uint64_t t = e[k].tick + (f->tfd_clock == LINUX_CLOCK_REALTIME ? ks_wall_base_ticks() : 0u);

                out.sec = (int64_t)(t / hz);
                out.usec = (int64_t)(t % hz * 1000000u / hz);
                out.type = e[k].type;
                out.code = e[k].code;
                out.value = e[k].value;
                if (vibeos_uaccess_copy((void *)(uintptr_t)(buf + done), &out, size) != 0) {
                    return done > 0u ? (long)done : -VIBEOS_EFAULT;
                }
                done += size;
            }
            if (n == 0) {
                break;
            }
        }
        if (done > 0u || len == 0u) {
            return (long)done;
        }
        if (__atomic_load_n(&f->flags, __ATOMIC_ACQUIRE) & VIBEOS_O_NONBLOCK) {
            return -VIBEOS_EAGAIN;
        }
        if (ks_current() >= 0 && ks_signal_interrupts(ks_current())) {
            return -VIBEOS_RESTART_CALL;
        }
        ks_wait_event(mark, 0);
    }
}

static uint32_t ev_ready(vibeos_file_t *f) {
    const int r = vibeos_evdev_ready(f->ev_index);

    return r < 0 ? VIBEOS_READY_HUP | VIBEOS_READY_ERR : r > 0 ? VIBEOS_READY_IN : 0u;
}

/* As much of an answer as the request has room for; how much that was. */
static long ev_put(uint64_t arg, const void *from, uint32_t have, uint32_t room) {
    const uint32_t n = have < room ? have : room;

    return vibeos_uaccess_copy((void *)(uintptr_t)arg, from, n) == 0 ? (long)n : -VIBEOS_EFAULT;
}

static long ev_text(uint64_t arg, const char *s, uint32_t room) {
    uint32_t n = 0;

    while (s[n]) {
        n++;
    }
    return ev_put(arg, s, n + 1u, room);
}

/* The bytes Linux's bitmap of a type's codes has, in whole longs; 0: no such type. */
static uint32_t ev_map_bytes(uint32_t type) {
    switch (type) {
        case VIBEOS_EV_KEY: return VIBEOS_EVDEV_KEY_BYTES;
        case VIBEOS_EV_SYN:
        case VIBEOS_EV_REL:
        case LINUX_EV_ABS:
        case LINUX_EV_MSC:
        case LINUX_EV_SW:
        case LINUX_EV_LED:
        case LINUX_EV_SND: return 8u;
        case LINUX_EV_FF: return 16u;
        default: return 0u;
    }
}

/* The requests whose number carries how much room the caller has. */
static long ev_sized(vibeos_file_t *f, uint32_t nr, uint32_t room, uint64_t arg) {
    const uint32_t dev = ev_dev(f);
    const int keyboard = dev == VIBEOS_EVDEV_KEYBOARD;
    uint8_t map[VIBEOS_EVDEV_KEY_BYTES] = {0};

    switch (nr) {
        case LINUX_EVIOC_NR_NAME:
            return ev_text(arg, keyboard ? "AT Translated Set 2 keyboard" : "PS/2 Generic Mouse", room);
        case LINUX_EVIOC_NR_PHYS:
            return ev_text(arg, keyboard ? "isa0060/serio0/input0" : "isa0060/serio1/input0", room);
        case LINUX_EVIOC_NR_UNIQ:
            return -VIBEOS_ENOENT;
        case LINUX_EVIOC_NR_PROP:
            map[0] = keyboard ? 0u : 1u << LINUX_INPUT_PROP_POINTER;
            return ev_put(arg, map, 8u, room);
        case LINUX_EVIOC_NR_KEY:
            vibeos_evdev_held(dev, map);
            return ev_put(arg, map, sizeof(map), room);
        case LINUX_EVIOC_NR_LED:
        case LINUX_EVIOC_NR_SND:
        case LINUX_EVIOC_NR_SW:
            return ev_put(arg, map, 8u, room);
        default:
            break;
    }
    if (nr >= LINUX_EVIOC_NR_BIT && nr <= LINUX_EVIOC_NR_BIT + VIBEOS_EV_MAX) {
        const uint32_t type = nr - LINUX_EVIOC_NR_BIT, bytes = ev_map_bytes(type);

        if (bytes == 0u) {
            return -VIBEOS_EINVAL;
        }
        vibeos_evdev_codes(dev, type, map);
        return ev_put(arg, map, bytes, room);
    }
    return -VIBEOS_EINVAL;
}

static long ev_ioctl(vibeos_file_t *f, uint64_t req, uint64_t arg) {
    const int keyboard = ev_dev(f) == VIBEOS_EVDEV_KEYBOARD;
    const uint32_t r = (uint32_t)req;

    if (vibeos_evdev_ready(f->ev_index) < 0) {
        return -VIBEOS_ENODEV;
    }
    switch (r) {
        case LINUX_EVIOCGVERSION: {
            const int32_t v = LINUX_EV_VERSION;
            return vibeos_uaccess_copy((void *)(uintptr_t)arg, &v, sizeof(v)) == 0 ? 0 : -VIBEOS_EFAULT;
        }
        case LINUX_EVIOCGID: {
            linux_input_id_t id = {LINUX_BUS_I8042, 1u, 1u, 0xAB41u};

            if (!keyboard) {
                id.vendor = 2u;
                id.version = 0u;
            }
            return vibeos_uaccess_copy((void *)(uintptr_t)arg, &id, sizeof(id)) == 0 ? 0 : -VIBEOS_EFAULT;
        }
        case LINUX_EVIOCGREP: {
            const uint32_t rep[2] = {250u, 33u};   /* milliseconds: the keyboard's own, never changed */

            if (!keyboard) {
                return -VIBEOS_ENOSYS;
            }
            return vibeos_uaccess_copy((void *)(uintptr_t)arg, rep, sizeof(rep)) == 0 ? 0 : -VIBEOS_EFAULT;
        }
        case VIBEOS_IOCTL_EVIOCGRAB: {             /* the argument is the answer, not where it is */
            const int g = vibeos_evdev_grab(f->ev_index, arg != 0u);

            return g == 0 ? 0 : g == -1 ? -VIBEOS_EBUSY : -VIBEOS_EINVAL;
        }
        case VIBEOS_IOCTL_EVIOCREVOKE:
            if (arg != 0u) {
                return -VIBEOS_EINVAL;
            }
            vibeos_evdev_revoke(f->ev_index);
            ks_wake_waiters();
            return 0;
        case LINUX_EVIOCSCLOCKID: {
            int32_t clock;

            if (vibeos_uaccess_copy(&clock, (const void *)(uintptr_t)arg, sizeof(clock)) != 0) {
                return -VIBEOS_EFAULT;
            }
            if (clock != LINUX_CLOCK_REALTIME && clock != LINUX_CLOCK_MONOTONIC && clock != LINUX_CLOCK_BOOTTIME) {
                return -VIBEOS_EINVAL;
            }
            if (clock != f->tfd_clock) {
                f->tfd_clock = clock;
                vibeos_evdev_flush(f->ev_index);   /* two clocks in one queue could not be told apart */
            }
            return 0;
        }
        default:
            break;
    }
    if ((r >> 30) == 2u && ((r >> 8) & 0xFFu) == 'E') {
        return ev_sized(f, r & 0xFFu, (r >> 16) & 0x3FFFu, arg);
    }
    return -VIBEOS_EINVAL;
}

static int ev_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    out->mode = VIBEOS_S_IFCHR | 0660u;
    out->ino = f->node ? f->node : 2u;
    out->rdev = f->rdev;
    out->gid = VIBEOS_DEV_INPUT_GID;
    out->nlink = 1u;
    return 0;
}

static void ev_release(vibeos_file_t *f) {
    vibeos_evdev_close(f->ev_index);
}

const vibeos_file_ops_t vibeos_fops_evdev = {
    .name = "evdev",
    .read = ev_read,
    .stat = ev_stat,
    .ioctl = ev_ioctl,
    .ready = ev_ready,
    .release = ev_release,
};

vibeos_file_t *vibeos_open_evdev(uint32_t rdev, uint32_t flags, long *err) {
    const uint32_t dev = VIBEOS_DEV_MINOR(rdev) - VIBEOS_DEV_EVENT_MINOR;
    vibeos_file_t *f;
    int client;

    if (!vibeos_evdev_present(dev)) {
        *err = -VIBEOS_ENXIO;
        return 0;
    }
    client = vibeos_evdev_open(dev);
    if (client < 0) {
        *err = -VIBEOS_ENOMEM;
        return 0;
    }
    f = vibeos_file_alloc(&vibeos_fops_evdev, flags & ~(VIBEOS_O_CREAT | VIBEOS_O_EXCL | VIBEOS_O_TRUNC |
                                                        VIBEOS_O_DIRECTORY | VIBEOS_O_NOFOLLOW));
    if (!f) {
        vibeos_evdev_close(client);
        *err = -VIBEOS_ENFILE;
        return 0;
    }
    f->rdev = rdev;
    f->ev_index = client;
    f->tfd_clock = LINUX_CLOCK_REALTIME;
    *err = 0;
    return f;
}
