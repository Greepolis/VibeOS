/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What a program asks of the machine it is on, and keeps on a window (docs/abi/windows.md W9
 * step 5): SystemParametersInfo, the monitor and its mode, dots an inch, properties.
 *
 * The values are those of a new Windows 10, without the moving pictures, which nothing here
 * draws. One that is set is set for the program that set it: there is nobody yet to tell the
 * others, nor a place where it would be found again. */
#include "vibeos_user32.h"
#include "vibeos_screen.h"

#define ERROR_INVALID_SPI_VALUE      1439u
#define ERROR_INVALID_MONITOR_HANDLE 1461u
#define MONITOR 0x10001u             /* the one there is */
#define DPI     96u

int32_t GetSystemMetrics(int32_t index);
extern int32_t GetObjectA(uint64_t o, int32_t n, void *to);
extern int32_t GetClipBox(uint64_t dc, urect_t *r);

static void fill(void *to, uint8_t with, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        ((uint8_t *)to)[i] = with;
    }
}

static void put16(uint8_t *to, uint32_t v) {
    to[0] = (uint8_t)v;
    to[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *to, uint32_t v) {
    put16(to, v);
    put16(to + 2, v >> 16);
}

/* Names here are all of plain letters. */
static uint32_t put_name(uint8_t *to, const char *s, int wide) {
    uint32_t n = 0;

    do {
        if (wide) {
            put16(to + 2u * n, (uint8_t)s[n]);
        } else {
            to[n] = (uint8_t)s[n];
        }
    } while (s[n++]);
    return n;
}

static int is_name(const void *s, const char *name, int wide) {
    for (uint32_t i = 0;; i++) {
        const uint32_t c = wide ? ((const wch *)s)[i] : (uint8_t)((const char *)s)[i];

        if (c != (uint8_t)name[i]) {
            return 0;
        }
        if (!c) {
            return 1;
        }
    }
}

/* ---- SystemParametersInfo ------------------------------------------------------------------ */

/* Those that are a number, by what asks for them; what sets them is the next one. */
static struct { uint16_t get; int32_t v; } g_number[] = {
    {0x0001, 1}, {0x0005, 1}, {0x000A, 31}, {0x000E, 600}, {0x0010, 0}, {0x0016, 1}, {0x0019, 1}, {0x001B, 0}, {0x0026, 1}, {0x0044, 0},
    {0x0046, 0}, {0x004A, 0}, {0x0053, 0}, {0x0054, 0}, {0x005E, 0}, {0x005F, 0}, {0x0062, 4}, {0x0064, 4}, {0x0066, 400}, {0x0068, 3}, {0x006A, 400},
    {0x006C, 3}, {0x006E, 0}, {0x0070, 10}, {0x0072, 0}, {0x1000, 0}, {0x1002, 0}, {0x1004, 0}, {0x1006, 0}, {0x1008, 0}, {0x100A, 1},
    {0x100C, 0}, {0x100E, 0}, {0x1012, 0}, {0x1014, 0}, {0x1016, 0}, {0x1018, 0}, {0x101A, 0}, {0x101C, 0}, {0x101E, 0}, {0x1020, 0},
    {0x1022, 1}, {0x1024, 0}, {0x1026, 0}, {0x103E, 0}, {0x1042, 0}, {0x1044, 0}, {0x2000, 0}, {0x2002, 0}, {0x2004, 3}, {0x2006, 1},
    {0x200A, 1}, {0x200C, 1400}, {0x200E, 1}, {0x2010, 1}, {0x2012, 1}, {0x2016, 5}};
#define NUMBERS (sizeof(g_number) / sizeof(g_number[0]))

/* A few are set out of the order: what sets one is not its number and one. */
static uint32_t asks_for(uint32_t set) {
    static const uint16_t odd[][2] = {{0x0002, 0x0001}, {0x0006, 0x0005}, {0x000B, 0x000A}, {0x000F, 0x000E}, {0x0011, 0x0010},
                                      {0x0017, 0x0016}, {0x001A, 0x0019}, {0x001C, 0x001B}, {0x0025, 0x0026}, {0x0045, 0x0044},
                                      {0x0047, 0x0046}, {0x004B, 0x004A}, {0x0055, 0x0053}, {0x0056, 0x0054}, {0x005D, 0x005E}, {0x0060, 0x005F}, {0x0071, 0x0070}};

    for (uint32_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
        if (odd[i][0] == set) {
            return odd[i][1];
        }
    }
    return (set & 1u) && set > 0x60u ? set - 1u : 0u;
}

static int32_t *number(uint32_t get) {
    for (uint32_t i = 0; get && i < NUMBERS; i++) {
        if (g_number[i].get == get) {
            return &g_number[i].v;
        }
    }
    return NULL;
}

static uint32_t font(uint8_t *to, int wide) {
    return (uint32_t)(wide ? GetObjectW(GetStockObject(17), 92, to) : GetObjectA(GetStockObject(17), 60, to));   /* DEFAULT_GUI_FONT */
}

/* NONCLIENTMETRICS: sizes, and the five fonts between them. */
static ubool_t metrics(uint8_t *to, int wide) {
    static const uint8_t sizes[3][2] = {{30, 31}, {52, 53}, {54, 55}};   /* a title, a small one, a menu */
    const uint32_t one = wide ? 92u : 60u, all = 24u + 5u * one + 16u;
    uint32_t size, n = 16;

    size = to ? *(const uint32_t *)(const void *)to : 0u;
    if (size != all && size != all + 4u) {
        uh_error(UERR_INVALID_PARAMETER);
        return 0;
    }
    fill(to + 4, 0, size - 4u);
    put32(to + 4, 1);                /* a border, and the scroll bars */
    put32(to + 8, (uint32_t)GetSystemMetrics(2));
    put32(to + 12, (uint32_t)GetSystemMetrics(3));
    for (uint32_t i = 0; i < 3u; i++) {
        put32(to + n, (uint32_t)GetSystemMetrics(sizes[i][0]));
        put32(to + n + 4u, (uint32_t)GetSystemMetrics(sizes[i][1]));
        n += 8u + font(to + n + 8u, wide);
    }
    n += font(to + n, wide);         /* the status line's, and a message's */
    (void)font(to + n, wide);
    if (size == all + 4u) {
        put32(to + all, (uint32_t)GetSystemMetrics(92));
    }
    return 1;
}

static ubool_t parameter(uint32_t what, uint32_t arg, void *to, int wide) {
    const uint32_t get = asks_for(what);
    uint8_t *b = to;
    int32_t *v;

    uh_lock();
    v = number(what);
    if (v && to) {
        *(int32_t *)to = *v;
    } else if (!v && (v = number(get)) != NULL) {   /* the newer ones are given in the place of a pointer */
        *v = get >= 0x1000u || get == 0x0070u ? (int32_t)(intptr_t)to : (int32_t)arg;
        to = v;
    }
    uh_unlock();
    if (v) {
        return to != NULL;
    }
    switch (what) {
    case 0x0003:                     /* SPI_GETMOUSE: two thresholds and how fast */
        for (uint32_t i = 0; b && i < 3u; i++) {
            put32(b + 4u * i, i == 0u ? 6u : i == 1u ? 10u : 1u);
        }
        return b != NULL;
    case 0x001F:                     /* SPI_GETICONTITLELOGFONT */
        return b && font(b, wide);
    case 0x0029:                     /* SPI_GETNONCLIENTMETRICS */
        return metrics(b, wide);
    case 0x0030: {                   /* SPI_GETWORKAREA */
        upoint_t all;

        (void)us_start();
        all = user_screen();
        if (b) {
            *(urect_t *)to = (urect_t){0, 0, all.x, all.y};
        }
        return b != NULL;
    }
    case 0x0042:                     /* SPI_GETHIGHCONTRAST: there is such a thing, and it is off */
        if (b) {
            put32(b + 4, 2);
            *(uint64_t *)(void *)(b + 8) = 0;
        }
        return b != NULL;
    case 0x0073:                     /* SPI_GETDESKWALLPAPER: none */
        if (b && arg) {
            b[0] = 0;
            b[wide ? 1 : 0] = 0;
        }
        return b != NULL;
    default:
        uh_error(ERROR_INVALID_SPI_VALUE);
        return 0;
    }
}

ubool_t SystemParametersInfoA(uint32_t what, uint32_t arg, void *to, uint32_t how) { (void)how; return parameter(what, arg, to, 0); }
ubool_t SystemParametersInfoW(uint32_t what, uint32_t arg, void *to, uint32_t how) { (void)how; return parameter(what, arg, to, 1); }

/* ---- dots an inch: 96, whatever a program says it can do --------------------------------------- */

uint32_t GetDpiForSystem(void) { return DPI; }
uint32_t GetDpiForWindow(uint64_t wnd) { return IsWindow(wnd) ? DPI : 0u; }
ubool_t SetProcessDPIAware(void) { return 1; }
ubool_t IsProcessDPIAware(void) { return 1; }
ubool_t SetProcessDpiAwarenessContext(int64_t what) { return what != 0; }
int64_t GetThreadDpiAwarenessContext(void) { return -4; }   /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */
int64_t SetThreadDpiAwarenessContext(int64_t what) { return what ? -4 : 0; }
int32_t GetSystemMetricsForDpi(int32_t index, uint32_t dpi) { return (int32_t)((int64_t)GetSystemMetrics(index) * (dpi ? dpi : DPI) / DPI); }
ubool_t SystemParametersInfoForDpi(uint32_t what, uint32_t arg, void *to, uint32_t how, uint32_t dpi) {
    (void)dpi;
    return SystemParametersInfoW(what, arg, to, how);
}
ubool_t AdjustWindowRectExForDpi(urect_t *r, uint32_t style, ubool_t menu, uint32_t ex, uint32_t dpi) {
    (void)dpi;
    return AdjustWindowRectEx(r, style, menu, ex);
}

/* ---- the monitor ------------------------------------------------------------------------------- */

static urect_t screen(void) {
    upoint_t all;

    (void)us_start();
    all = user_screen();
    return (urect_t){0, 0, all.x, all.y};
}

uint64_t MonitorFromRect(const urect_t *r, uint32_t flags) {
    const urect_t all = screen();
    urect_t both;

    return r && ((flags & 3u) || IntersectRect(&both, r, &all)) ? MONITOR : 0u;
}

uint64_t MonitorFromPoint(upoint_t p, uint32_t flags) {
    const urect_t at = {p.x, p.y, p.x + 1, p.y + 1};

    return MonitorFromRect(&at, flags);
}

uint64_t MonitorFromWindow(uint64_t wnd, uint32_t flags) {
    urect_t r = {0, 0, 0, 0};

    return GetWindowRect(wnd, &r) || (flags & 3u) ? MonitorFromRect(&r, flags) : 0u;
}

typedef struct { uint32_t size; urect_t all, work; uint32_t flags; uint8_t name[]; } monitor_t;
_Static_assert(sizeof(monitor_t) == 40, "MONITORINFO");

static ubool_t monitor(uint64_t h, monitor_t *to, int wide) {
    const uint32_t named = wide ? 104u : 72u;

    if (h != MONITOR || !to || (to->size != 40u && to->size != named)) {
        uh_error(h != MONITOR ? ERROR_INVALID_MONITOR_HANDLE : UERR_INVALID_PARAMETER);
        return 0;
    }
    to->all = to->work = screen();
    to->flags = 1;                   /* MONITORINFOF_PRIMARY */
    if (to->size == named) {
        fill(to->name, 0, named - 40u);
        (void)put_name(to->name, "\\\\.\\DISPLAY1", wide);
    }
    return 1;
}

ubool_t GetMonitorInfoA(uint64_t h, void *to) { return monitor(h, to, 0); }
ubool_t GetMonitorInfoW(uint64_t h, void *to) { return monitor(h, to, 1); }

typedef ubool_t (*monitorproc_t)(uint64_t monitor, uint64_t dc, urect_t *r, int64_t data);

/* With a context it is the part of it to paint that is told, and only if there is any. */
ubool_t EnumDisplayMonitors(uint64_t dc, const urect_t *only, monitorproc_t proc, int64_t data) {
    urect_t r = screen(), part;

    if (!proc || (dc && !GetClipBox(dc, &r))) {
        return 0;
    }
    if (only) {
        if (!IntersectRect(&part, &r, only)) {
            return 1;
        }
        r = dc ? part : r;
    }
    return !IsRectEmpty(&r) ? proc(MONITOR, dc, &r, data) : 1;
}

/* DISPLAY_DEVICE: the card, and with its name what hangs on it. */
static ubool_t device(const void *of, uint32_t i, uint8_t *to, int wide) {
    const uint32_t k = wide ? 2u : 1u, size = to ? *(const uint32_t *)(const void *)to : 0u;

    if (i != 0u || size < 8u + 160u * k || (of && !is_name(of, "\\\\.\\DISPLAY1", wide))) {
        return 0;
    }
    fill(to + 4, 0, (size < 8u + 416u * k ? size : 8u + 416u * k) - 4u);
    (void)put_name(to + 4, of ? "\\\\.\\DISPLAY1\\Monitor0" : "\\\\.\\DISPLAY1", wide);
    (void)put_name(to + 4u + 32u * k, of ? "Generic PnP Monitor" : "Giano Display", wide);
    put32(to + 4u + 160u * k, of ? 3u : 5u);   /* attached and active; attached and the first */
    return 1;
}

ubool_t EnumDisplayDevicesA(const char *of, uint32_t i, void *to, uint32_t flags) { (void)flags; return device(of, i, to, 0); }
ubool_t EnumDisplayDevicesW(const wch *of, uint32_t i, void *to, uint32_t flags) { (void)flags; return device(of, i, to, 1); }

/* DEVMODE: of a display's only its size, colours and rate are true. The one mode there is, is
 * the first and the one it is in. */
static ubool_t mode(const void *of, uint32_t i, uint8_t *to, int wide) {
    const uint32_t size = wide ? 220u : 156u, a = wide ? 64u : 32u, b = wide ? 166u : 102u;
    const urect_t all = screen();

    if (!to || (i != 0u && i < 0xFFFFFFFEu) || (of && !is_name(of, "\\\\.\\DISPLAY1", wide))) {
        return 0;
    }
    fill(to, 0, size);
    (void)put_name(to, "Giano Display", wide);
    put16(to + a, 0x0401);           /* dmSpecVersion, dmDriverVersion */
    put16(to + a + 2u, 1);
    put16(to + a + 4u, size);
    put32(to + a + 8u, 0x007C0020u);   /* what is told: place, colours, size, flags, rate */
    put16(to + b, DPI);
    put32(to + b + 2u, 32);
    put32(to + b + 6u, (uint32_t)all.right);
    put32(to + b + 10u, (uint32_t)all.bottom);
    put32(to + b + 18u, 60);
    return 1;
}

ubool_t EnumDisplaySettingsExA(const char *of, uint32_t i, void *to, uint32_t flags) { (void)flags; return mode(of, i, to, 0); }
ubool_t EnumDisplaySettingsExW(const wch *of, uint32_t i, void *to, uint32_t flags) { (void)flags; return mode(of, i, to, 1); }
ubool_t EnumDisplaySettingsA(const char *of, uint32_t i, void *to) { return mode(of, i, to, 0); }
ubool_t EnumDisplaySettingsW(const wch *of, uint32_t i, void *to) { return mode(of, i, to, 1); }

/* The screen's size is its user's to choose: another is a mode there is not. */
static int32_t change(const uint8_t *to, int wide) {
    const uint32_t b = wide ? 166u : 102u;
    const urect_t all = screen();

    if (!to) {
        return 0;
    }
    return *(const int32_t *)(const void *)(to + b + 6u) == all.right && *(const int32_t *)(const void *)(to + b + 10u) == all.bottom ? 0 : -2;
}

int32_t ChangeDisplaySettingsA(const void *to, uint32_t flags) { (void)flags; return change(to, 0); }
int32_t ChangeDisplaySettingsW(const void *to, uint32_t flags) { (void)flags; return change(to, 1); }
int32_t ChangeDisplaySettingsExA(const char *of, const void *to, uint64_t wnd, uint32_t flags, void *arg) { (void)of, (void)wnd, (void)flags, (void)arg; return change(to, 0); }
int32_t ChangeDisplaySettingsExW(const wch *of, const void *to, uint64_t wnd, uint32_t flags, void *arg) { (void)of, (void)wnd, (void)flags, (void)arg; return change(to, 1); }

/* ---- properties ---------------------------------------------------------------------------------- */

/* A name of letters, or the number of one: both as the program gave it, so that a property by
 * number is not found by a name that was never made one. */
typedef struct prop {
    struct prop *next;
    uint64_t wnd, value;
    uint32_t number;
    wch name[];
} prop_t;
static prop_t *g_props;              /* under the lock */

static wch letter(const void *s, int wide, uint32_t i) { return wide ? ((const wch *)s)[i] : (wch)(uint8_t)((const char *)s)[i]; }
static wch lower(wch c) { return c >= 'A' && c <= 'Z' ? (wch)(c + 32) : c; }

static prop_t **find(uint64_t wnd, const void *name, int wide) {
    const uintptr_t n = (uintptr_t)name;
    prop_t **at = &g_props;

    for (; *at; at = &(*at)->next) {
        uint32_t i = 0;

        if ((*at)->wnd != wnd || (*at)->number != (n <= 0xFFFFu ? n : 0u)) {
            continue;
        }
        while (n > 0xFFFFu && letter(name, wide, i) && lower(letter(name, wide, i)) == lower((*at)->name[i])) {
            i++;
        }
        if (n <= 0xFFFFu || (!letter(name, wide, i) && !(*at)->name[i])) {
            return at;
        }
    }
    return at;
}

static ubool_t set_prop(uint64_t wnd, const void *name, uint64_t v, int wide) {
    const uintptr_t k = (uintptr_t)name;
    uint32_t n = 0;
    prop_t *p, **at;

    if (!name || !IsWindow(wnd)) {
        uh_error(name ? UERR_INVALID_WINDOW : UERR_INVALID_PARAMETER);
        return 0;
    }
    while (k > 0xFFFFu && letter(name, wide, n)) {
        n++;
    }
    p = uh_alloc(sizeof(*p) + (n + 1u) * sizeof(wch));
    if (!p) {
        uh_error(UERR_NOT_ENOUGH_MEMORY);
        return 0;
    }
    p->wnd = wnd;
    p->value = v;
    p->number = k <= 0xFFFFu ? (uint32_t)k : 0u;
    for (uint32_t i = 0; i < n; i++) {
        p->name[i] = letter(name, wide, i);
    }
    uh_lock();
    at = find(wnd, name, wide);
    if (*at) {
        (*at)->value = v;
    } else {
        *at = p;                     /* the last */
        p = NULL;
    }
    uh_unlock();
    uh_free(p);
    return 1;
}

static uint64_t get_prop(uint64_t wnd, const void *name, int wide, int take) {
    prop_t *p, **at;
    uint64_t v = 0;

    if (!name) {
        return 0;
    }
    uh_lock();
    at = find(wnd, name, wide);
    p = *at;
    if (p) {
        v = p->value;
        if (take) {
            *at = p->next;
            uh_free(p);
        }
    }
    uh_unlock();
    return v;
}

ubool_t SetPropA(uint64_t wnd, const char *name, uint64_t v) { return set_prop(wnd, name, v, 0); }
ubool_t SetPropW(uint64_t wnd, const wch *name, uint64_t v) { return set_prop(wnd, name, v, 1); }
uint64_t GetPropA(uint64_t wnd, const char *name) { return get_prop(wnd, name, 0, 0); }
uint64_t GetPropW(uint64_t wnd, const wch *name) { return get_prop(wnd, name, 1, 0); }
uint64_t RemovePropA(uint64_t wnd, const char *name) { return get_prop(wnd, name, 0, 1); }
uint64_t RemovePropW(uint64_t wnd, const wch *name) { return get_prop(wnd, name, 1, 1); }

typedef ubool_t (*propproc_t)(uint64_t wnd, const void *name, uint64_t v, uint64_t data);

/* Each is copied before it is told of, as the program may take away the one it is told of,
 * and then the place in the list is counted anew. */
static int32_t each_prop(uint64_t wnd, propproc_t proc, uint64_t data, int wide) {
    int32_t got = -1;

    if (!proc) {
        return -1;
    }
    for (uint32_t k = 0;;) {
        prop_t *p, *copy = NULL;
        uint32_t i = 0, n = 0, had = 0, has = 0;

        uh_lock();
        for (p = g_props; p; p = p->next) {
            had += p->wnd == wnd;
            if (p->wnd == wnd && i++ == k) {
                while (p->name[n]) {
                    n++;
                }
                copy = uh_alloc(sizeof(*copy) + (n + 1u) * sizeof(wch));
                for (uint32_t j = 0; copy && j < n; j++) {
                    copy->name[j] = p->name[j];
                }
                if (copy) {
                    copy->value = p->value;
                    copy->number = p->number;
                }
            }
        }
        uh_unlock();
        if (!copy) {
            return got;
        }
        for (uint32_t j = 0; !wide && j < n; j++) {
            ((char *)copy->name)[j] = (char)copy->name[j];
            ((char *)copy->name)[j + 1u] = 0;
        }
        got = proc(wnd, copy->number ? (const void *)(uintptr_t)copy->number : copy->name, copy->value, data);
        uh_free(copy);
        if (!got) {
            return 0;
        }
        uh_lock();
        for (p = g_props; p; p = p->next) {
            has += p->wnd == wnd;
        }
        uh_unlock();
        k += has < had ? 0u : 1u;
    }
}

int32_t EnumPropsExA(uint64_t wnd, propproc_t proc, uint64_t data) { return each_prop(wnd, proc, data, 0); }
int32_t EnumPropsExW(uint64_t wnd, propproc_t proc, uint64_t data) { return each_prop(wnd, proc, data, 1); }
int32_t EnumPropsA(uint64_t wnd, propproc_t proc) { return each_prop(wnd, proc, 0, 0); }   /* who takes three is not hurt by a fourth */
int32_t EnumPropsW(uint64_t wnd, propproc_t proc) { return each_prop(wnd, proc, 0, 1); }

/* With the lock held: the window is no more. */
void uh_props_gone(uint64_t wnd) {
    for (prop_t **at = &g_props; *at;) {
        prop_t *p = *at;

        if (p->wnd == wnd) {
            *at = p->next;
            uh_free(p);
        } else {
            at = &p->next;
        }
    }
}
