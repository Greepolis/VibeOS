/* SPDX-License-Identifier: GPL-3.0-or-later */
/* /dev/dri/card0 (phase DE0 of docs/ui-design/desktop-environments.md): Linux's
 * mode setting interface over the framebuffer the firmware left, as libdrm
 * and a compositor use it. One connector, always connected; one CRTC; one plane;
 * one mode, the size the screen has; "dumb" buffers, which are memory the program
 * maps and draws in.
 *
 * Nothing scans a program's buffer out: setting it, flipping to it and saying what
 * was drawn (DIRTYFB) copy it to the screen, as Linux's simpledrm does. So a store
 * into the buffer on the screen shows at the next of those and not before.
 *
 * The console has the screen whenever no framebuffer of a program's is on the
 * CRTC. A framebuffer goes with the descriptor that made it, so a compositor that
 * crashed gives the console back by exiting.
 *
 * Two locks. g_drm, held long and with interrupts as they were, over the objects;
 * nothing reads or writes user memory under it, because mmap comes here holding the
 * address space's lock. g_ev over the events, which a poll looks at from under
 * locks of its own. */

#include "files_internal.h"
#include "vibeos/devfs.h"
#include "vibeos/linux_layout.h"

#define DRM_CLIENTS 8u
#define DRM_BUFFERS 32u
#define DRM_FBS 32u
#define DRM_EVENTS 8u
#define DRM_PAGES_MAX 16384u          /* 64 MiB in every buffer together */
#define DRM_SIDE_MAX 4096u
#define DRM_LIST (4096u / sizeof(void *))
#define DRM_LISTS (DRM_PAGES_MAX / (4096u / 8u))
#define DRM_OFFSET_SHIFT 28           /* where mmap finds buffer N: at (N + 1) << 28 */
#define DRM_REFRESH 60u

#define ID_CRTC 31u
#define ID_ENCODER 32u
#define ID_CONNECTOR 33u
#define ID_PLANE 34u
#define ID_PROP_TYPE 35u
#define ID_PROP_DPMS 36u
#define ID_FB 64u                     /* the first framebuffer's */

_Static_assert(DRM_PAGES_MAX * 4096ull <= 1ull << DRM_OFFSET_SHIFT, "a buffer fits between two offsets");

typedef struct {
    uint8_t open, universal;
    uint32_t magic;
    linux_drm_event_vblank_t ev[DRM_EVENTS];
    uint64_t due[DRM_EVENTS];         /* when each may be read, in ticks */
    uint32_t head, count;
} drm_client_t;

typedef struct {
    uint8_t used, ready;              /* taken; and filled, so it can be named */
    uint32_t named;                   /* a bit for each client with a handle to it */
    uint32_t refs;                    /* each handle, framebuffer and descriptor of it */
    uint32_t pages, got;
    uint64_t bytes;
    void **list[DRM_LISTS];
} drm_buffer_t;

typedef struct {
    uint8_t used;
    int owner;
    uint32_t buffer, w, h, pitch, offset;
} drm_fb_t;

static vibeos_lock_t g_drm, g_ev;
/* quota: none - the device is root's and group video's, and one program at a time
 * draws on a screen; what a buffer costs is bounded by DRM_PAGES_MAX. */
static drm_client_t g_client[DRM_CLIENTS];
/* quota: none - as above. */
static drm_buffer_t g_buffer[DRM_BUFFERS];
/* quota: none - as above. */
static drm_fb_t g_fb[DRM_FBS];
static uint32_t g_pages;              /* in buffers now */
static int g_master;                  /* a client plus one; 0 nobody */
static uint32_t g_shown;              /* a framebuffer's index plus one; 0 the console */
static uint32_t g_shown_x, g_shown_y;
static uint32_t g_dpms;               /* LINUX_DRM_MODE_DPMS_*: anything but ON is a black screen */
static uint64_t g_flip_due;           /* under g_ev */
static uint32_t g_magic;

/* The one place this file judges a user range. The requests' own arguments are
 * judged by the dispatcher; these are the pointers inside them. */
static int card_user_ok(uint64_t base, uint32_t n, int write) {
    return ks_user_ok(base, n, write);
}

static int take(void *to, uint64_t from, uint32_t n) {
    return card_user_ok(from, n, 0) && vibeos_uaccess_copy(to, (const void *)(uintptr_t)from, n) == 0;
}

static int give(uint64_t to, const void *from, uint32_t n) {
    return n == 0u || (card_user_ok(to, n, 1) && vibeos_uaccess_copy((void *)(uintptr_t)to, from, n) == 0);
}

/* A list of numbers, when the caller has room for all of it, as Linux gives one. */
static int give_ids(uint64_t to, uint32_t room, const uint32_t *ids, uint32_t n) {
    return room < n || give(to, ids, n * (uint32_t)sizeof(ids[0]));
}

static uint64_t frame_ticks(void) {
    return (ks_hz() + DRM_REFRESH - 1u) / DRM_REFRESH;
}

/* ---- buffers ---- */

static void **page_at(drm_buffer_t *b, uint32_t i) {
    return &b->list[i / DRM_LIST][i % DRM_LIST];
}

/* What a buffer nobody can name any more held: called with no lock. */
static void buffer_empty(uint32_t n) {
    drm_buffer_t *b = &g_buffer[n];
    uint32_t i;

    for (i = 0; i < b->got; i++) {
        ks_page_unhold(*page_at(b, i));   /* a mapping has a hold of its own */
        if ((i & 63u) == 63u) {
            ks_breathe();
        }
    }
    for (i = 0; i < DRM_LISTS; i++) {
        if (b->list[i]) {
            ks_page_free(b->list[i], __func__);
            b->list[i] = 0;
        }
    }
    ks_lock_preemptible(&g_drm);
    g_pages -= b->pages;
    b->used = 0;
    ks_unlock_preemptible(&g_drm);
}

/* One reference less, under g_drm; 1 when buffer_empty is due after it. */
static int buffer_put(uint32_t n) {
    if (--g_buffer[n].refs != 0u) {
        return 0;
    }
    g_buffer[n].ready = 0;
    return 1;
}

/* A handle is the buffer's place plus one, and says nothing to a client that neither
 * made the buffer nor was handed it (req_import). */
static drm_buffer_t *buffer_of(int me, uint32_t handle) {
    drm_buffer_t *b = handle >= 1u && handle <= DRM_BUFFERS ? &g_buffer[handle - 1u] : 0;

    return b && b->used && b->ready && (b->named & 1u << me) != 0u ? b : 0;
}

static long buffer_make(int me, linux_drm_create_dumb_t *a) {
    const uint32_t pitch = (a->width * 4u + 63u) & ~63u;
    drm_buffer_t *b = 0;
    uint32_t n, i;

    if (a->bpp != 32u || a->flags != 0u || a->width == 0u || a->height == 0u || a->width > DRM_SIDE_MAX ||
        a->height > DRM_SIDE_MAX) {
        return -VIBEOS_EINVAL;
    }
    ks_lock_preemptible(&g_drm);
    for (n = 0; n < DRM_BUFFERS && g_buffer[n].used; n++) {
    }
    if (n < DRM_BUFFERS) {
        const uint32_t pages = (uint32_t)(((uint64_t)pitch * a->height + 4095u) / 4096u);

        if (pages <= DRM_PAGES_MAX - g_pages) {
            b = &g_buffer[n];
            b->used = 1;
            b->ready = 0;
            b->named = 1u << me;
            b->refs = 1;
            b->pages = pages;
            b->got = 0;
            b->bytes = pages * 4096ull;
            g_pages += pages;
        }
    }
    ks_unlock_preemptible(&g_drm);
    if (!b) {
        return -VIBEOS_ENOMEM;
    }
    for (i = 0; i < b->pages; i++) {
        void *page;

        if (i % DRM_LIST == 0u && !(b->list[i / DRM_LIST] = (void **)ks_page_alloc())) {
            break;
        }
        page = ks_shared_page();
        if (!page) {
            break;
        }
        *page_at(b, i) = page;
        b->got = i + 1u;
        if ((i & 63u) == 63u) {
            ks_breathe();
        }
    }
    if (i < b->pages) {
        buffer_empty(n);
        return -VIBEOS_ENOMEM;
    }
    ks_lock_preemptible(&g_drm);
    b->ready = 1;
    ks_unlock_preemptible(&g_drm);
    a->handle = n + 1u;
    a->pitch = pitch;
    a->size = b->bytes;
    return 0;
}

/* ---- the screen ---- */

/* A rectangle of framebuffer `f` to where the CRTC shows it. Under g_drm. */
static void show(const drm_fb_t *f, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2) {
    drm_buffer_t *b = &g_buffer[f->buffer];
    uint32_t w = 0, h = 0, y;

    if (g_dpms != LINUX_DRM_MODE_DPMS_ON || ks_screen_size(&w, &h) != 0) {
        return;
    }
    x1 = x1 < g_shown_x ? g_shown_x : x1;
    y1 = y1 < g_shown_y ? g_shown_y : y1;
    x2 = x2 > g_shown_x + w ? g_shown_x + w : x2;
    y2 = y2 > g_shown_y + h ? g_shown_y + h : y2;
    x2 = x2 > f->w ? f->w : x2;
    y2 = y2 > f->h ? f->h : y2;
    for (y = y1; y < y2; y++) {
        uint32_t x = x1;

        while (x < x2) {
            const uint64_t at = f->offset + (uint64_t)y * f->pitch + x * 4ull;
            const uint32_t here = (uint32_t)(4096u - at % 4096u) / 4u;
            const uint32_t n = x2 - x < here ? x2 - x : here;

            ks_screen_draw(x - g_shown_x, y - g_shown_y,
                           (const uint32_t *)(const void *)((const uint8_t *)*page_at(b, (uint32_t)(at / 4096u)) +
                                                            at % 4096u), n);
            x += n;
        }
        if ((y & 31u) == 31u) {
            ks_breathe();                  /* a whole screen is megabytes */
        }
    }
}

/* The screen asleep, or awake with what is on the CRTC. There is no signal to take
 * away from the firmware's framebuffer: asleep is black. */
static void screen_power(uint32_t dpms) {
    static const uint32_t black[64];
    uint32_t w = 0, h = 0, x, y;

    g_dpms = dpms;
    if (g_shown == 0u) {
        return;
    }
    if (dpms == LINUX_DRM_MODE_DPMS_ON) {
        show(&g_fb[g_shown - 1u], 0, 0, ~0u, ~0u);
        return;
    }
    (void)ks_screen_size(&w, &h);
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x += 64u) {
            ks_screen_draw(x, y, black, w - x < 64u ? w - x : 64u);
        }
        if ((y & 31u) == 31u) {
            ks_breathe();
        }
    }
}

/* Framebuffer `n` on the CRTC, or with ~0 none: the console's again. */
static void put_on_screen(uint32_t n, uint32_t x, uint32_t y) {
    if (n == ~0u) {
        if (g_shown != 0u) {
            g_shown = 0;
            g_dpms = LINUX_DRM_MODE_DPMS_ON;
            ks_screen_lend(0);
        }
        return;
    }
    if (g_shown == 0u) {
        ks_screen_lend(1);
    }
    g_shown = n + 1u;
    g_shown_x = x;
    g_shown_y = y;
    show(&g_fb[n], 0, 0, ~0u, ~0u);
}

static void mode_fill(linux_drm_modeinfo_t *m) {
    uint32_t w = 0, h = 0, k = 0, v[2], i;

    *m = (linux_drm_modeinfo_t){0};
    (void)ks_screen_size(&w, &h);
    m->hdisplay = m->hsync_start = m->hsync_end = m->htotal = (uint16_t)w;
    m->vdisplay = m->vsync_start = m->vsync_end = m->vtotal = (uint16_t)h;
    m->vrefresh = DRM_REFRESH;
    m->clock = w * h * DRM_REFRESH / 1000u;
    m->type = LINUX_DRM_MODE_TYPE_PREFERRED | LINUX_DRM_MODE_TYPE_DRIVER;
    v[0] = w;
    v[1] = h;
    for (i = 0; i < 2u; i++) {             /* "1280x800" */
        uint32_t d = 10000u, started = 0;

        for (; d != 0u; d /= 10u) {
            if (v[i] / d % 10u != 0u || started || d == 1u) {
                m->name[k++] = (char)('0' + v[i] / d % 10u);
                started = 1;
            }
        }
        if (i == 0u) {
            m->name[k++] = 'x';
        }
    }
}

/* ---- framebuffers ---- */

/* `id`'s place, whoever's it is; -1 for none. */
static int fb_find(uint32_t id) {
    return id >= ID_FB && id < ID_FB + DRM_FBS && g_fb[id - ID_FB].used ? (int)(id - ID_FB) : -1;
}

static long fb_make(int me, uint32_t handle, uint32_t w, uint32_t h, uint32_t pitch, uint32_t offset, uint32_t *id) {
    drm_buffer_t *b;
    uint32_t n;
    long r = 0;

    ks_lock_preemptible(&g_drm);
    b = buffer_of(me, handle);
    for (n = 0; n < DRM_FBS && g_fb[n].used; n++) {
    }
    if (!b) {
        r = -VIBEOS_ENOENT;
    } else if (w == 0u || h == 0u || w > DRM_SIDE_MAX || h > DRM_SIDE_MAX || (pitch & 3u) != 0u || pitch < w * 4u ||
               (offset & 3u) != 0u || offset + (uint64_t)(h - 1u) * pitch + w * 4ull > b->bytes) {
        r = -VIBEOS_EINVAL;
    } else if (n == DRM_FBS) {
        r = -VIBEOS_ENOMEM;
    } else {
        g_fb[n] = (drm_fb_t){.used = 1, .owner = me, .buffer = handle - 1u, .w = w, .h = h,
                             .pitch = pitch, .offset = offset};
        b->refs++;
        *id = ID_FB + n;
    }
    ks_unlock_preemptible(&g_drm);
    return r;
}

/* Framebuffer `n` gone, off the screen first. Under g_drm; its buffer's place
 * when that is to be emptied after it, or -1. */
static int fb_drop(uint32_t n) {
    if (g_shown == n + 1u) {
        put_on_screen(~0u, 0, 0);
    }
    g_fb[n].used = 0;
    return buffer_put(g_fb[n].buffer) ? (int)g_fb[n].buffer : -1;
}

/* ---- events ---- */

static long event_queue(int me, uint64_t user_data, int wanted) {
    drm_client_t *c = &g_client[me];
    const uint64_t now = ks_ticks(), frame = frame_ticks(), due = (now / frame + 1u) * frame;
    long r = 0;

    ks_lock(&g_ev, __func__);
    if (now < g_flip_due) {
        r = -VIBEOS_EBUSY;                 /* the last flip has not been shown for a frame */
    } else if (wanted && c->count == DRM_EVENTS) {
        r = -VIBEOS_ENOMEM;
    } else {
        g_flip_due = due;
        if (wanted) {
            const uint32_t at = (c->head + c->count++) % DRM_EVENTS;
            const uint64_t hz = ks_hz();

            c->due[at] = due;
            c->ev[at] = (linux_drm_event_vblank_t){
                .type = LINUX_DRM_EVENT_FLIP_COMPLETE, .length = sizeof(linux_drm_event_vblank_t),
                .user_data = user_data, .tv_sec = (uint32_t)(due / hz),
                .tv_usec = (uint32_t)(due % hz * 1000000u / hz), .sequence = (uint32_t)(due / frame),
                .crtc_id = ID_CRTC,
            };
        }
    }
    ks_unlock(&g_ev);
    return r;
}

/* The client's next event, out of its queue: 1; 0 for none that is due, and then
 * when one will be, or 0. */
static int event_next(drm_client_t *c, linux_drm_event_vblank_t *e, uint64_t *when) {
    int got = 0;

    ks_lock(&g_ev, __func__);
    *when = c->count != 0u ? c->due[c->head] : 0u;
    if (*when != 0u && *when <= ks_ticks()) {
        *e = c->ev[c->head];
        c->head = (c->head + 1u) % DRM_EVENTS;
        c->count--;
        got = 1;
    }
    ks_unlock(&g_ev);
    return got;
}

static long drm_read(vibeos_file_t *f, uint64_t buf, uint64_t len) {
    drm_client_t *c = &g_client[f->ev_index];
    linux_drm_event_vblank_t e;
    uint64_t done = 0, when = 0;

    for (;;) {
        const uint32_t mark = ks_wait_mark();

        while (len - done >= sizeof(e) && event_next(c, &e, &when)) {
            if (vibeos_uaccess_copy((void *)(uintptr_t)(buf + done), &e, sizeof(e)) != 0) {
                return done != 0u ? (long)done : -VIBEOS_EFAULT;
            }
            done += sizeof(e);
        }
        if (done != 0u || len < sizeof(e)) {
            return (long)done;             /* no room for an event is no events, as Linux reads it */
        }
        if (__atomic_load_n(&f->flags, __ATOMIC_ACQUIRE) & VIBEOS_O_NONBLOCK) {
            return -VIBEOS_EAGAIN;
        }
        if (ks_current() >= 0 && ks_signal_interrupts(ks_current())) {
            return -VIBEOS_RESTART_CALL;
        }
        ks_wait_event(mark, when);
    }
}

static uint32_t drm_ready(vibeos_file_t *f) {
    const drm_client_t *c = &g_client[f->ev_index];
    uint32_t r = 0;

    ks_lock(&g_ev, __func__);
    if (c->count != 0u && c->due[c->head] <= ks_ticks()) {
        r = VIBEOS_READY_IN;
    } else if (c->count != 0u) {
        ks_wait_no_later(c->due[c->head]);   /* nothing but the clock will say it */
    }
    ks_unlock(&g_ev);
    return r;
}

/* ---- the requests ---- */

static long req_version(uint64_t arg) {
    static const char name[] = "giano", date[] = "20261229", desc[] = "Giano OS framebuffer";
    linux_drm_version_t v;
    int ok;

    if (!take(&v, arg, sizeof(v))) {
        return -VIBEOS_EFAULT;
    }
#define TEXT(p, n, s) give(p, s, (uint32_t)((n) < sizeof(s) - 1u ? (n) : sizeof(s) - 1u))
    ok = TEXT(v.name, v.name_len, name) && TEXT(v.date, v.date_len, date) && TEXT(v.desc, v.desc_len, desc);
#undef TEXT
    v.version_major = 1;
    v.version_minor = 0;
    v.version_patchlevel = 0;
    v.name_len = sizeof(name) - 1u;
    v.date_len = sizeof(date) - 1u;
    v.desc_len = sizeof(desc) - 1u;
    return ok && give(arg, &v, sizeof(v)) ? 0 : -VIBEOS_EFAULT;
}

static long req_cap(uint64_t arg) {
    linux_drm_get_cap_t c;

    if (!take(&c, arg, sizeof(c))) {
        return -VIBEOS_EFAULT;
    }
    switch (c.capability) {
        case LINUX_DRM_CAP_DUMB_BUFFER:
        case LINUX_DRM_CAP_VBLANK_HIGH_CRTC:
        case LINUX_DRM_CAP_TIMESTAMP_MONOTONIC:
        case LINUX_DRM_CAP_CRTC_IN_VBLANK_EVENT: c.value = 1u; break;
        case LINUX_DRM_CAP_DUMB_PREFERRED_DEPTH: c.value = 24u; break;
        case LINUX_DRM_CAP_CURSOR_WIDTH:
        case LINUX_DRM_CAP_CURSOR_HEIGHT: c.value = 64u; break;
        case LINUX_DRM_CAP_PRIME: c.value = LINUX_DRM_PRIME_CAP_IMPORT | LINUX_DRM_PRIME_CAP_EXPORT; break;
        case LINUX_DRM_CAP_DUMB_PREFER_SHADOW:     /* the buffers are ordinary memory */
        case LINUX_DRM_CAP_ASYNC_PAGE_FLIP:
        case LINUX_DRM_CAP_ADDFB2_MODIFIERS:
        case LINUX_DRM_CAP_PAGE_FLIP_TARGET:
        case LINUX_DRM_CAP_SYNCOBJ:
        case LINUX_DRM_CAP_SYNCOBJ_TIMELINE:
        case LINUX_DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP: c.value = 0u; break;
        default: return -VIBEOS_EINVAL;
    }
    return give(arg, &c, sizeof(c)) ? 0 : -VIBEOS_EFAULT;
}

static long req_client_cap(int me, uint64_t arg) {
    linux_drm_set_client_cap_t c;

    if (!take(&c, arg, sizeof(c))) {
        return -VIBEOS_EFAULT;
    }
    switch (c.capability) {
        case LINUX_DRM_CLIENT_CAP_UNIVERSAL_PLANES:
            if (c.value > 1u) {
                return -VIBEOS_EINVAL;
            }
            g_client[me].universal = (uint8_t)c.value;
            return 0;
        case LINUX_DRM_CLIENT_CAP_STEREO_3D:
        case LINUX_DRM_CLIENT_CAP_ASPECT_RATIO:
            return c.value > 1u ? -VIBEOS_EINVAL : 0;     /* no mode here has either */
        case LINUX_DRM_CLIENT_CAP_ATOMIC: return -VIBEOS_EOPNOTSUPP;
        default: return -VIBEOS_EINVAL;
    }
}

static long req_master(int me, int want) {
    vibeos_procstate_t *ps = ks_current() >= 0 ? ks_ps(ks_current()) : 0;
    long r = 0;

    ks_lock_preemptible(&g_drm);
    if (!want) {
        if (g_master == me + 1) {
            g_master = 0;
        } else {
            r = -VIBEOS_EINVAL;
        }
    } else if (g_master != me + 1) {
        if (!ps || ps->cred.euid != 0u) {
            r = -VIBEOS_EACCES;
        } else if (g_master != 0) {
            r = -VIBEOS_EBUSY;
        } else {
            g_master = me + 1;
        }
    }
    ks_unlock_preemptible(&g_drm);
    return r;
}

static long req_magic(int me, uint64_t arg, int auth) {
    uint32_t m = 0;
    long r = 0;
    int i;

    if (auth && !take(&m, arg, sizeof(m))) {
        return -VIBEOS_EFAULT;
    }
    ks_lock_preemptible(&g_drm);
    if (!auth) {
        if (g_client[me].magic == 0u) {
            g_client[me].magic = ++g_magic;
        }
        m = g_client[me].magic;
    } else if (g_master != me + 1) {
        r = -VIBEOS_EACCES;
    } else {
        for (r = -VIBEOS_EINVAL, i = 0; i < (int)DRM_CLIENTS; i++) {
            if (m != 0u && g_client[i].open && g_client[i].magic == m) {
                r = 0;                     /* nothing here asks for it: every client may do what it may */
            }
        }
    }
    ks_unlock_preemptible(&g_drm);
    return auth ? r : give(arg, &m, sizeof(m)) ? 0 : -VIBEOS_EFAULT;
}

static long req_resources(int me, uint64_t arg) {
    static const uint32_t crtc = ID_CRTC, encoder = ID_ENCODER, connector = ID_CONNECTOR;
    linux_drm_card_res_t r;
    uint32_t fb[DRM_FBS], n = 0, i;
    int ok;

    if (!take(&r, arg, sizeof(r))) {
        return -VIBEOS_EFAULT;
    }
    ks_lock_preemptible(&g_drm);
    for (i = 0; i < DRM_FBS; i++) {
        if (g_fb[i].used && g_fb[i].owner == me) {
            fb[n++] = ID_FB + i;
        }
    }
    ks_unlock_preemptible(&g_drm);
    ok = give_ids(r.fb_id_ptr, r.count_fbs, fb, n) && give_ids(r.crtc_id_ptr, r.count_crtcs, &crtc, 1u) &&
         give_ids(r.connector_id_ptr, r.count_connectors, &connector, 1u) &&
         give_ids(r.encoder_id_ptr, r.count_encoders, &encoder, 1u);
    r.count_fbs = n;
    r.count_crtcs = r.count_connectors = r.count_encoders = 1u;
    r.min_width = r.min_height = 1u;
    r.max_width = r.max_height = DRM_SIDE_MAX;
    return ok && give(arg, &r, sizeof(r)) ? 0 : -VIBEOS_EFAULT;
}

static long req_get_crtc(uint64_t arg) {
    linux_drm_crtc_t c;

    if (!take(&c, arg, sizeof(c))) {
        return -VIBEOS_EFAULT;
    }
    if (c.crtc_id != ID_CRTC) {
        return -VIBEOS_ENOENT;
    }
    ks_lock_preemptible(&g_drm);
    c.fb_id = g_shown != 0u ? ID_FB + g_shown - 1u : 0u;
    c.x = g_shown != 0u ? g_shown_x : 0u;
    c.y = g_shown != 0u ? g_shown_y : 0u;
    ks_unlock_preemptible(&g_drm);
    c.gamma_size = 0;
    c.mode_valid = c.fb_id != 0u;
    c.mode = (linux_drm_modeinfo_t){0};
    if (c.mode_valid) {
        mode_fill(&c.mode);
    }
    return give(arg, &c, sizeof(c)) ? 0 : -VIBEOS_EFAULT;
}

/* Under g_drm: may framebuffer `id` go on the screen from (x, y)? Its place. */
static long fb_fits(uint32_t id, uint32_t x, uint32_t y) {
    const int n = fb_find(id);
    uint32_t w = 0, h = 0;

    if (n < 0) {
        return -VIBEOS_ENOENT;
    }
    (void)ks_screen_size(&w, &h);
    return x > g_fb[n].w || y > g_fb[n].h || g_fb[n].w - x < w || g_fb[n].h - y < h ? -VIBEOS_ENOSPC : n;
}

static long req_set_crtc(int me, uint64_t arg) {
    linux_drm_crtc_t c;
    linux_drm_modeinfo_t m;
    uint32_t connector = 0;
    long r = 0;

    if (!take(&c, arg, sizeof(c))) {
        return -VIBEOS_EFAULT;
    }
    if (c.crtc_id != ID_CRTC) {
        return -VIBEOS_ENOENT;
    }
    if (c.mode_valid) {
        mode_fill(&m);
        if (c.mode.hdisplay != m.hdisplay || c.mode.vdisplay != m.vdisplay || c.count_connectors != 1u) {
            return -VIBEOS_EINVAL;
        }
        if (!take(&connector, c.set_connectors_ptr, sizeof(connector))) {
            return -VIBEOS_EFAULT;
        }
        if (connector != ID_CONNECTOR) {
            return -VIBEOS_ENOENT;
        }
    } else if (c.count_connectors != 0u) {
        return -VIBEOS_EINVAL;
    }
    ks_lock_preemptible(&g_drm);
    if (g_master != me + 1) {
        r = -VIBEOS_EACCES;
    } else if (!c.mode_valid) {
        put_on_screen(~0u, 0, 0);
    } else {
        /* ~0 is the framebuffer that is there already. */
        r = c.fb_id == ~0u && g_shown == 0u ? -VIBEOS_EINVAL
                                            : fb_fits(c.fb_id == ~0u ? ID_FB + g_shown - 1u : c.fb_id, c.x, c.y);
        if (r >= 0) {
            g_dpms = LINUX_DRM_MODE_DPMS_ON;   /* setting a mode wakes the screen, as on Linux */
            put_on_screen((uint32_t)r, c.x, c.y);
            r = 0;
        }
    }
    ks_unlock_preemptible(&g_drm);
    return r;
}

static long req_encoder(uint64_t arg) {
    linux_drm_get_encoder_t e;

    if (!take(&e, arg, sizeof(e))) {
        return -VIBEOS_EFAULT;
    }
    if (e.encoder_id != ID_ENCODER) {
        return -VIBEOS_ENOENT;
    }
    e.encoder_type = LINUX_DRM_MODE_ENCODER_VIRTUAL;
    e.crtc_id = __atomic_load_n(&g_shown, __ATOMIC_ACQUIRE) != 0u ? ID_CRTC : 0u;
    e.possible_crtcs = 1u;
    e.possible_clones = 1u;
    return give(arg, &e, sizeof(e)) ? 0 : -VIBEOS_EFAULT;
}

static long req_connector(uint64_t arg) {
    static const uint32_t encoder = ID_ENCODER, prop = ID_PROP_DPMS;
    const uint64_t dpms = __atomic_load_n(&g_dpms, __ATOMIC_RELAXED);
    linux_drm_get_connector_t c;
    linux_drm_modeinfo_t m;
    int ok;

    if (!take(&c, arg, sizeof(c))) {
        return -VIBEOS_EFAULT;
    }
    if (c.connector_id != ID_CONNECTOR) {
        return -VIBEOS_ENOENT;
    }
    mode_fill(&m);
    ok = give_ids(c.encoders_ptr, c.count_encoders, &encoder, 1u) &&
         give_ids(c.props_ptr, c.count_props, &prop, 1u) &&
         (c.count_props < 1u || give(c.prop_values_ptr, &dpms, sizeof(dpms))) &&
         (c.count_modes < 1u || give(c.modes_ptr, &m, sizeof(m)));
    c.count_modes = c.count_encoders = c.count_props = 1u;
    c.encoder_id = __atomic_load_n(&g_shown, __ATOMIC_ACQUIRE) != 0u ? ID_ENCODER : 0u;
    c.connector_type = LINUX_DRM_MODE_CONNECTOR_VIRTUAL;
    c.connector_type_id = 1u;
    c.connection = 1u;                     /* connected */
    c.mm_width = c.mm_height = 0;          /* the firmware does not say */
    c.subpixel = 0;
    return ok && give(arg, &c, sizeof(c)) ? 0 : -VIBEOS_EFAULT;
}

static const uint32_t g_formats[] = {LINUX_DRM_FORMAT_XRGB8888, LINUX_DRM_FORMAT_ARGB8888};
#define FORMATS ((uint32_t)(sizeof(g_formats) / sizeof(g_formats[0])))

static long req_planes(int me, uint64_t arg) {
    static const uint32_t plane = ID_PLANE;
    linux_drm_get_plane_res_t p;
    uint32_t n = g_client[me].universal;   /* the primary plane is hidden from a client that did not ask */
    int ok;

    if (!take(&p, arg, sizeof(p))) {
        return -VIBEOS_EFAULT;
    }
    ok = give_ids(p.plane_id_ptr, p.count_planes, &plane, n);
    p.count_planes = n;
    return ok && give(arg, &p, sizeof(p)) ? 0 : -VIBEOS_EFAULT;
}

static long req_plane(uint64_t arg) {
    linux_drm_get_plane_t p;
    uint32_t shown = __atomic_load_n(&g_shown, __ATOMIC_ACQUIRE);
    int ok;

    if (!take(&p, arg, sizeof(p))) {
        return -VIBEOS_EFAULT;
    }
    if (p.plane_id != ID_PLANE) {
        return -VIBEOS_ENOENT;
    }
    ok = give_ids(p.format_type_ptr, p.count_format_types, g_formats, FORMATS);
    p.crtc_id = shown != 0u ? ID_CRTC : 0u;
    p.fb_id = shown != 0u ? ID_FB + shown - 1u : 0u;
    p.possible_crtcs = 1u;
    p.gamma_size = 0;
    p.count_format_types = FORMATS;
    return ok && give(arg, &p, sizeof(p)) ? 0 : -VIBEOS_EFAULT;
}

/* The two properties there are: a plane's "type", which is Primary, and the
 * connector's "DPMS". */
static long req_object_properties(uint64_t arg) {
    uint32_t prop = ID_PROP_TYPE;
    uint64_t value = 1u;
    linux_drm_obj_get_properties_t p;
    uint32_t n;
    int ok;

    if (!take(&p, arg, sizeof(p))) {
        return -VIBEOS_EFAULT;
    }
    if (p.obj_id == ID_PLANE && (p.obj_type == 0u || p.obj_type == LINUX_DRM_MODE_OBJECT_PLANE)) {
        n = 1u;
    } else if (p.obj_id == ID_CONNECTOR && (p.obj_type == 0u || p.obj_type == LINUX_DRM_MODE_OBJECT_CONNECTOR)) {
        n = 1u;
        prop = ID_PROP_DPMS;
        value = __atomic_load_n(&g_dpms, __ATOMIC_RELAXED);
    } else if (p.obj_id == ID_CRTC && (p.obj_type == 0u || p.obj_type == LINUX_DRM_MODE_OBJECT_CRTC)) {
        n = 0u;
    } else {
        return -VIBEOS_ENOENT;
    }
    ok = give_ids(p.props_ptr, p.count_props, &prop, n) &&
         (n == 0u || p.count_props < n || give(p.prop_values_ptr, &value, sizeof(value)));
    p.count_props = n;
    return ok && give(arg, &p, sizeof(p)) ? 0 : -VIBEOS_EFAULT;
}

static long req_property(uint64_t arg) {
    static const linux_drm_property_enum_t types[3] = {{0, "Overlay"}, {1, "Primary"}, {2, "Cursor"}};
    static const linux_drm_property_enum_t powers[4] = {{0, "On"}, {1, "Standby"}, {2, "Suspend"}, {3, "Off"}};
    static const uint64_t values[4] = {0, 1, 2, 3};
    static const char type[32] = "type", dpms[32] = "DPMS";
    uint32_t n, i;
    linux_drm_get_property_t p;
    int ok;

    if (!take(&p, arg, sizeof(p))) {
        return -VIBEOS_EFAULT;
    }
    if (p.prop_id != ID_PROP_TYPE && p.prop_id != ID_PROP_DPMS) {
        return -VIBEOS_ENOENT;
    }
    n = p.prop_id == ID_PROP_TYPE ? 3u : 4u;
    ok = (p.count_values < n || give(p.values_ptr, values, n * (uint32_t)sizeof(values[0]))) &&
         (p.count_enum_blobs < n || give(p.enum_blob_ptr, n == 3u ? types : powers, n * (uint32_t)sizeof(types[0])));
    p.flags = LINUX_DRM_MODE_PROP_ENUM | (n == 3u ? LINUX_DRM_MODE_PROP_IMMUTABLE : 0u);
    for (i = 0; i < sizeof(p.name); i++) {
        p.name[i] = n == 3u ? type[i] : dpms[i];
    }
    p.count_values = p.count_enum_blobs = n;
    return ok && give(arg, &p, sizeof(p)) ? 0 : -VIBEOS_EFAULT;
}

static long set_property(int me, uint32_t object, uint32_t prop, uint64_t value) {
    long r = 0;

    if (object != ID_CONNECTOR && object != ID_PLANE && object != ID_CRTC) {
        return -VIBEOS_ENOENT;
    }
    if (object != ID_CONNECTOR || prop != ID_PROP_DPMS || value > LINUX_DRM_MODE_DPMS_OFF) {
        return -VIBEOS_EINVAL;
    }
    ks_lock_preemptible(&g_drm);
    if (g_master != me + 1) {
        r = -VIBEOS_EACCES;
    } else if (g_dpms != (uint32_t)value) {
        screen_power((uint32_t)value);
    }
    ks_unlock_preemptible(&g_drm);
    return r;
}

static long req_set_property(int me, uint64_t arg) {
    linux_drm_connector_set_property_t p;

    return !take(&p, arg, sizeof(p)) ? -VIBEOS_EFAULT : set_property(me, p.connector_id, p.prop_id, p.value);
}

static long req_set_object_property(int me, uint64_t arg) {
    linux_drm_obj_set_property_t p;

    return !take(&p, arg, sizeof(p)) ? -VIBEOS_EFAULT : set_property(me, p.obj_id, p.prop_id, p.value);
}

static long req_create(int me, uint64_t arg) {
    linux_drm_create_dumb_t a;
    long r;

    if (!take(&a, arg, sizeof(a))) {
        return -VIBEOS_EFAULT;
    }
    r = buffer_make(me, &a);
    return r != 0 ? r : give(arg, &a, sizeof(a)) ? 0 : -VIBEOS_EFAULT;
}

static long req_map(int me, uint64_t arg) {
    linux_drm_map_dumb_t a;
    int there;

    if (!take(&a, arg, sizeof(a))) {
        return -VIBEOS_EFAULT;
    }
    ks_lock_preemptible(&g_drm);
    there = buffer_of(me, a.handle) != 0;
    ks_unlock_preemptible(&g_drm);
    a.offset = (uint64_t)a.handle << DRM_OFFSET_SHIFT;
    return !there ? -VIBEOS_ENOENT : give(arg, &a, sizeof(a)) ? 0 : -VIBEOS_EFAULT;
}

static long req_destroy(int me, uint64_t arg) {
    uint32_t handle;
    drm_buffer_t *b;
    int empty = 0;

    if (!take(&handle, arg, sizeof(handle))) {
        return -VIBEOS_EFAULT;
    }
    ks_lock_preemptible(&g_drm);
    b = buffer_of(me, handle);
    if (b) {
        b->named &= ~(1u << me);           /* a framebuffer or another client may still have it */
        empty = buffer_put(handle - 1u);
    }
    ks_unlock_preemptible(&g_drm);
    if (empty) {
        buffer_empty(handle - 1u);
    }
    return b ? 0 : -VIBEOS_EINVAL;
}

static long req_add_fb(int me, uint64_t arg) {
    linux_drm_fb_cmd_t a;
    long r;

    if (!take(&a, arg, sizeof(a))) {
        return -VIBEOS_EFAULT;
    }
    if (a.bpp != 32u || (a.depth != 24u && a.depth != 32u)) {
        return -VIBEOS_EINVAL;
    }
    r = fb_make(me, a.handle, a.width, a.height, a.pitch, 0, &a.fb_id);
    return r != 0 ? r : give(arg, &a, sizeof(a)) ? 0 : -VIBEOS_EFAULT;
}

static long req_add_fb2(int me, uint64_t arg) {
    linux_drm_fb_cmd2_t a;
    long r;

    if (!take(&a, arg, sizeof(a))) {
        return -VIBEOS_EFAULT;
    }
    if (a.flags != 0u || (a.pixel_format != g_formats[0] && a.pixel_format != g_formats[1])) {
        return -VIBEOS_EINVAL;
    }
    r = fb_make(me, a.handles[0], a.width, a.height, a.pitches[0], a.offsets[0], &a.fb_id);
    return r != 0 ? r : give(arg, &a, sizeof(a)) ? 0 : -VIBEOS_EFAULT;
}

static long req_rm_fb(int me, uint64_t arg) {
    uint32_t id;
    int n, empty = -1;

    if (!take(&id, arg, sizeof(id))) {
        return -VIBEOS_EFAULT;
    }
    ks_lock_preemptible(&g_drm);
    n = fb_find(id);
    if (n >= 0 && g_fb[n].owner == me) {
        empty = fb_drop((uint32_t)n);
    } else {
        n = -1;
    }
    ks_unlock_preemptible(&g_drm);
    if (empty >= 0) {
        buffer_empty((uint32_t)empty);
    }
    return n >= 0 ? 0 : -VIBEOS_ENOENT;
}

static long req_flip(int me, uint64_t arg) {
    linux_drm_page_flip_t a;
    long r;

    if (!take(&a, arg, sizeof(a))) {
        return -VIBEOS_EFAULT;
    }
    if ((a.flags & ~LINUX_DRM_MODE_PAGE_FLIP_EVENT) != 0u || a.reserved != 0u) {
        return -VIBEOS_EINVAL;
    }
    if (a.crtc_id != ID_CRTC) {
        return -VIBEOS_ENOENT;
    }
    ks_lock_preemptible(&g_drm);
    if (g_master != me + 1) {
        r = -VIBEOS_EACCES;
    } else if (g_shown == 0u) {
        r = -VIBEOS_EBUSY;                 /* Linux's answer for a CRTC with nothing on it */
    } else if ((r = fb_fits(a.fb_id, g_shown_x, g_shown_y)) >= 0) {
        const uint32_t n = (uint32_t)r;

        r = event_queue(me, a.user_data, (a.flags & LINUX_DRM_MODE_PAGE_FLIP_EVENT) != 0u);
        if (r == 0) {
            put_on_screen(n, g_shown_x, g_shown_y);
        }
    }
    ks_unlock_preemptible(&g_drm);
    if (r == 0) {
        ks_wake_waiters();                 /* there is a time to wait for now */
    }
    return r;
}

/* The hardware's cursor, of which there is none: showing or moving one is ENXIO, and a
 * compositor draws its own. Hiding it is done already. wlroots hides it with every
 * mode and frame it sets, and takes a refusal for the frame's: nothing was ever shown
 * (DE1's first run). */
static long req_cursor(int me, uint64_t arg) {
    linux_drm_mode_cursor_t c;

    if (!take(&c, arg, sizeof(c))) {
        return -VIBEOS_EFAULT;
    }
    if (__atomic_load_n(&g_master, __ATOMIC_ACQUIRE) != me + 1) {
        return -VIBEOS_EACCES;
    }
    if (c.flags == 0u || (c.flags & ~(LINUX_DRM_MODE_CURSOR_BO | LINUX_DRM_MODE_CURSOR_MOVE)) != 0u) {
        return -VIBEOS_EINVAL;
    }
    if (c.crtc_id != ID_CRTC) {
        return -VIBEOS_ENOENT;
    }
    return c.flags == LINUX_DRM_MODE_CURSOR_BO && c.handle == 0u ? 0 : -VIBEOS_ENXIO;
}

#define DRM_CLIPS 16u

static long req_dirty(int me, uint64_t arg) {
    linux_drm_dirty_cmd_t a;
    linux_drm_clip_rect_t c[DRM_CLIPS];
    uint32_t done = 0;
    long r = 0;

    if (!take(&a, arg, sizeof(a))) {
        return -VIBEOS_EFAULT;
    }
    if (a.num_clips > LINUX_DRM_MODE_FB_DIRTY_MAX_CLIPS || (a.num_clips != 0u && a.clips_ptr == 0u) || a.flags != 0u) {
        return -VIBEOS_EINVAL;
    }
    do {
        const uint32_t some = a.num_clips - done < DRM_CLIPS ? a.num_clips - done : DRM_CLIPS;
        uint32_t i;
        int n;

        if (some != 0u && !take(c, a.clips_ptr + done * sizeof(c[0]), some * (uint32_t)sizeof(c[0]))) {
            return -VIBEOS_EFAULT;
        }
        ks_lock_preemptible(&g_drm);
        n = fb_find(a.fb_id);
        r = g_master != me + 1 ? -VIBEOS_EACCES : n < 0 ? -VIBEOS_ENOENT : 0;
        if (r == 0 && g_shown == (uint32_t)n + 1u) {
            if (a.num_clips == 0u) {
                show(&g_fb[n], 0, 0, ~0u, ~0u);
            }
            for (i = 0; i < some; i++) {
                show(&g_fb[n], c[i].x1, c[i].y1, c[i].x2, c[i].y2);
            }
        }
        ks_unlock_preemptible(&g_drm);
        done += some;
    } while (r == 0 && done < a.num_clips);
    return r;
}

static long drm_ioctl(vibeos_file_t *f, uint64_t req, uint64_t arg) {
    const int me = f->ev_index;

    switch ((uint32_t)req) {
        case LINUX_DRM_IOCTL_VERSION: return req_version(arg);
        case LINUX_DRM_IOCTL_GET_CAP: return req_cap(arg);
        case LINUX_DRM_IOCTL_SET_CLIENT_CAP: return req_client_cap(me, arg);
        case LINUX_DRM_IOCTL_GET_MAGIC: return req_magic(me, arg, 0);
        case LINUX_DRM_IOCTL_AUTH_MAGIC: return req_magic(me, arg, 1);
        case LINUX_DRM_IOCTL_SET_MASTER: return req_master(me, 1);
        case LINUX_DRM_IOCTL_DROP_MASTER: return req_master(me, 0);
        case LINUX_DRM_IOCTL_MODE_GETRESOURCES: return req_resources(me, arg);
        case LINUX_DRM_IOCTL_MODE_GETCRTC: return req_get_crtc(arg);
        case LINUX_DRM_IOCTL_MODE_SETCRTC: return req_set_crtc(me, arg);
        case LINUX_DRM_IOCTL_MODE_GETENCODER: return req_encoder(arg);
        case LINUX_DRM_IOCTL_MODE_GETCONNECTOR: return req_connector(arg);
        case LINUX_DRM_IOCTL_MODE_GETPROPERTY: return req_property(arg);
        case LINUX_DRM_IOCTL_MODE_SETPROPERTY: return req_set_property(me, arg);
        case LINUX_DRM_IOCTL_MODE_OBJ_SETPROPERTY: return req_set_object_property(me, arg);
        case LINUX_DRM_IOCTL_MODE_OBJ_GETPROPERTIES: return req_object_properties(arg);
        case LINUX_DRM_IOCTL_MODE_GETPLANERESOURCES: return req_planes(me, arg);
        case LINUX_DRM_IOCTL_MODE_GETPLANE: return req_plane(arg);
        case LINUX_DRM_IOCTL_MODE_CREATE_DUMB: return req_create(me, arg);
        case LINUX_DRM_IOCTL_MODE_MAP_DUMB: return req_map(me, arg);
        case LINUX_DRM_IOCTL_GEM_CLOSE:            /* the handle first in both */
        case LINUX_DRM_IOCTL_MODE_DESTROY_DUMB: return req_destroy(me, arg);
        case LINUX_DRM_IOCTL_MODE_ADDFB: return req_add_fb(me, arg);
        case LINUX_DRM_IOCTL_MODE_ADDFB2: return req_add_fb2(me, arg);
        case LINUX_DRM_IOCTL_MODE_RMFB: return req_rm_fb(me, arg);
        case LINUX_DRM_IOCTL_MODE_PAGE_FLIP: return req_flip(me, arg);
        case LINUX_DRM_IOCTL_MODE_DIRTYFB: return req_dirty(me, arg);
        case LINUX_DRM_IOCTL_MODE_CURSOR:          /* the second is the first and where its point is */
        case LINUX_DRM_IOCTL_MODE_CURSOR2: return req_cursor(me, arg);
        default: return (((uint32_t)req >> 8) & 0xFFu) == 'd' ? -VIBEOS_EINVAL : -VIBEOS_ENOTTY;
    }
}

static int drm_share_page(vibeos_file_t *f, uint64_t off, void **page) {
    const uint64_t handle = off >> DRM_OFFSET_SHIFT;
    const uint64_t at = (off & ((1ull << DRM_OFFSET_SHIFT) - 1u)) / 4096u;
    drm_buffer_t *b;
    int r = 0;

    ks_lock_preemptible(&g_drm);
    b = handle <= DRM_BUFFERS ? buffer_of(f->ev_index, (uint32_t)handle) : 0;
    if (!b || at >= b->pages) {
        r = -VIBEOS_EINVAL;
    } else {
        *page = *page_at(b, (uint32_t)at);
        ks_page_hold(*page);
    }
    ks_unlock_preemptible(&g_drm);
    return r;
}

static int drm_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    out->mode = VIBEOS_S_IFCHR | 0660u;
    out->ino = f->node ? f->node : 2u;
    out->rdev = f->rdev;
    out->gid = VIBEOS_DEV_VIDEO_GID;
    out->nlink = 1u;
    return 0;
}

static void drm_release(vibeos_file_t *f) {
    const int me = f->ev_index;
    uint32_t empty = 0, i;                 /* a bit a buffer */

    ks_lock_preemptible(&g_drm);
    for (i = 0; i < DRM_FBS; i++) {
        if (g_fb[i].used && g_fb[i].owner == me) {
            const int b = fb_drop(i);

            empty |= b >= 0 ? 1u << b : 0u;
        }
    }
    for (i = 0; i < DRM_BUFFERS; i++) {
        if (buffer_of(me, i + 1u)) {
            g_buffer[i].named &= ~(1u << me);
            empty |= buffer_put(i) ? 1u << i : 0u;
        }
    }
    if (g_master == me + 1) {
        g_master = 0;
    }
    g_client[me].open = 0;
    ks_unlock_preemptible(&g_drm);
    for (i = 0; i < DRM_BUFFERS; i++) {
        if (empty & (1u << i)) {
            buffer_empty(i);
        }
    }
}

_Static_assert(DRM_CLIENTS <= 32u, "a bit a client in drm_buffer_t.named");
_Static_assert(DRM_BUFFERS <= 32u, "a bit a buffer in drm_release");

const vibeos_file_ops_t vibeos_fops_drm = {
    .name = "drm",
    .read = drm_read,
    .stat = drm_stat,
    .ioctl = drm_ioctl,
    .ready = drm_ready,
    .share_page = drm_share_page,
    .release = drm_release,
};

/* ---- a buffer as a file ---- */

/* PRIME: a buffer handed on as a descriptor, which holds it as a handle does and
 * maps as the buffer does. A compositor's allocator and its screen are two opens of
 * the card, and this is how a buffer goes from one to the other. The numbers in a
 * process's descriptor table are the personality's, so it installs and looks up. */

static int dmabuf_share_page(vibeos_file_t *f, uint64_t off, void **page) {
    drm_buffer_t *b = &g_buffer[f->ev_index];
    int r = -VIBEOS_EINVAL;

    ks_lock_preemptible(&g_drm);
    if (off < b->bytes) {
        *page = *page_at(b, (uint32_t)(off / 4096u));
        ks_page_hold(*page);
        r = 0;
    }
    ks_unlock_preemptible(&g_drm);
    return r;
}

static int dmabuf_stat(vibeos_file_t *f, vibeos_file_stat_t *out) {
    out->mode = 0600u;                     /* of no type, as an anonymous inode of Linux's */
    out->ino = (uint64_t)f->ev_index + 1u;
    out->size = g_buffer[f->ev_index].bytes;
    out->nlink = 1u;
    return 0;
}

/* How a program asks how large it is, and nothing else. */
static long dmabuf_seek(vibeos_file_t *f, int64_t off, int whence) {
    if (off != 0 || (whence != 0 && whence != 2)) {
        return -VIBEOS_EINVAL;
    }
    return whence == 2 ? (long)g_buffer[f->ev_index].bytes : 0;
}

static long dmabuf_ioctl(vibeos_file_t *f, uint64_t req, uint64_t arg) {
    uint64_t flags;

    (void)f;
    if ((uint32_t)req != LINUX_DMA_BUF_IOCTL_SYNC) {
        return -VIBEOS_ENOTTY;
    }
    if (!take(&flags, arg, sizeof(flags))) {
        return -VIBEOS_EFAULT;
    }
    /* Reading, writing, the end of it: memory every core sees alike. */
    return (flags & ~7ull) != 0u || (flags & 3u) == 0u ? -VIBEOS_EINVAL : 0;
}

static void dmabuf_release(vibeos_file_t *f) {
    const uint32_t n = (uint32_t)f->ev_index;
    int empty;

    ks_lock_preemptible(&g_drm);
    empty = buffer_put(n);
    ks_unlock_preemptible(&g_drm);
    if (empty) {
        buffer_empty(n);
    }
}

const vibeos_file_ops_t vibeos_fops_dmabuf = {
    .name = "dmabuf",
    .seek = dmabuf_seek,
    .stat = dmabuf_stat,
    .ioctl = dmabuf_ioctl,
    .share_page = dmabuf_share_page,
    .release = dmabuf_release,
};

vibeos_file_t *vibeos_drm_export(vibeos_file_t *card, uint32_t handle, uint32_t flags, long *err) {
    vibeos_file_t *f = vibeos_file_alloc(&vibeos_fops_chrdev, flags & VIBEOS_O_ACCMODE);
    int there;

    if (!f) {
        *err = -VIBEOS_ENFILE;
        return 0;
    }
    ks_lock_preemptible(&g_drm);
    there = buffer_of(card->ev_index, handle) != 0;
    if (there) {
        g_buffer[handle - 1u].refs++;
        f->ev_index = (int)handle - 1;
        f->ops = &vibeos_fops_dmabuf;      /* from here its release is ours */
    }
    ks_unlock_preemptible(&g_drm);
    if (!there) {
        vibeos_file_put(f);
        *err = -VIBEOS_ENOENT;
        return 0;
    }
    return f;
}

long vibeos_drm_handle_of(const vibeos_file_t *buffer) {
    return buffer->ops == &vibeos_fops_dmabuf ? (long)buffer->ev_index + 1 : -VIBEOS_EINVAL;
}

long vibeos_drm_import(vibeos_file_t *card, const vibeos_file_t *buffer) {
    drm_buffer_t *b;

    if (buffer->ops != &vibeos_fops_dmabuf) {
        return -VIBEOS_EINVAL;
    }
    b = &g_buffer[buffer->ev_index];
    ks_lock_preemptible(&g_drm);
    if ((b->named & 1u << card->ev_index) == 0u) {   /* once named, the same name again */
        b->named |= 1u << card->ev_index;
        b->refs++;
    }
    ks_unlock_preemptible(&g_drm);
    return 0;
}

int vibeos_drm_present(uint32_t n) {
    uint32_t w, h;

    return n == 0u && ks_screen_size(&w, &h) == 0;
}

uint32_t vibeos_drm_pages(void) {
    return __atomic_load_n(&g_pages, __ATOMIC_ACQUIRE);
}

vibeos_file_t *vibeos_open_drm(uint32_t rdev, uint32_t flags, long *err) {
    vibeos_file_t *f;
    uint32_t i;

    if (!vibeos_drm_present(VIBEOS_DEV_MINOR(rdev))) {
        *err = -VIBEOS_ENXIO;
        return 0;
    }
    f = vibeos_file_alloc(&vibeos_fops_chrdev, flags & ~(VIBEOS_O_CREAT | VIBEOS_O_EXCL | VIBEOS_O_TRUNC |
                                                         VIBEOS_O_DIRECTORY | VIBEOS_O_NOFOLLOW));
    if (!f) {
        *err = -VIBEOS_ENFILE;
        return 0;
    }
    ks_lock_preemptible(&g_drm);
    for (i = 0; i < DRM_CLIENTS && g_client[i].open; i++) {
    }
    if (i < DRM_CLIENTS) {
        g_client[i] = (drm_client_t){.open = 1};
        if (g_master == 0) {
            g_master = (int)i + 1;         /* the first to come is the master, as on Linux */
        }
        f->ops = &vibeos_fops_drm;         /* from here its release is ours */
        f->ev_index = (int)i;
        f->rdev = rdev;
    }
    ks_unlock_preemptible(&g_drm);
    if (i == DRM_CLIENTS) {
        vibeos_file_put(f);
        *err = -VIBEOS_ENOMEM;
        return 0;
    }
    *err = 0;
    return f;
}
