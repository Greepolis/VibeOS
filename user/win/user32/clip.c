/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The clipboard (docs/abi/windows.md W9 step 4).
 *
 * What a program puts there stays in its own memory, every format of it, and the desktop is
 * told that there is something and whether it is text: whoever pastes it asks for it then,
 * through a pipe. So between programs goes text, and the other formats go no further than
 * the program that made them (WO-131). What somebody else has there is listed as text, and
 * fetched when it is asked for.
 *
 * A change made by somebody else while this program has the clipboard open waits until it is
 * closed: the program holds pointers into what was there. */

#include "vibeos_screen.h"
#include "vibeos_window.h"

typedef uint16_t wch;

#define CF_TEXT        1u
#define CF_OEMTEXT     7u
#define CF_UNICODETEXT 13u
#define CF_LOCALE      16u

#define ERROR_ACCESS_DENIED 5u
#define ERROR_NOT_OPEN      1418u    /* ERROR_CLIPBOARD_NOT_OPEN */

#define WM_RENDERFORMAT     0x0305u
#define WM_RENDERALLFORMATS 0x0306u
#define WM_DESTROYCLIPBOARD 0x0307u
#define WM_DRAWCLIPBOARD    0x0308u
#define WM_CHANGECBCHAIN    0x030Du
#define WM_CLIPBOARDUPDATE  0x031Du

#define LISTENERS  32u
#define FETCH_MOST (64u << 20)
#define FETCH_MS   3000u             /* without a byte: whoever has it says nothing any more */

int64_t SendMessageW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);

/* One format. Without memory it is still to be made: by its owner, or from the text in
 * another form when `made` is set. */
typedef struct item {
    struct item *next;
    uint64_t h;
    uint32_t fmt, made;
} item_t;

enum { NEWS_NONE, NEWS_EMPTY, NEWS_TEXT };

static item_t *g_items;
static uint64_t g_open_wnd, g_owner, g_viewer, g_listen[LISTENERS];
static uint32_t g_open_tid, g_seq = 1;
static int g_open, g_changed, g_theirs, g_news;

/* ---- what is there. All of it with the lock held ---------------------------------------------- */

static item_t *find(uint32_t fmt) {
    item_t *i = g_items;

    while (i && i->fmt != fmt) {
        i = i->next;
    }
    return i;
}

static item_t *add(uint32_t fmt, uint64_t h, uint32_t made) {
    item_t *i = uh_alloc(sizeof(*i)), **at = &g_items;

    if (i) {
        i->fmt = fmt;
        i->h = h;
        i->made = made;
        while (*at) {
            at = &(*at)->next;
        }
        *at = i;
    }
    return i;
}

/* Bitmaps, palettes and what a program numbers for itself are no memory of ours to free. */
static int is_memory(uint32_t fmt) { return fmt != 2u && fmt != 9u && fmt != 14u && !(fmt >= 0x80u && fmt < 0x400u); }

static void forget_if(int made_only) {
    item_t **at = &g_items, *i;

    while ((i = *at) != NULL) {
        if (made_only && !i->made) {
            at = &i->next;
            continue;
        }
        *at = i->next;
        if (i->h && is_memory(i->fmt)) {
            uh_global_free(i->h);
        }
        uh_free(i);
    }
}

/* Text in one form is there in all of them, as Windows has it. */
static void add_made(void) {
    static const uint32_t all[] = {CF_UNICODETEXT, CF_TEXT, CF_OEMTEXT, CF_LOCALE};

    for (uint32_t k = 0; k < 4u; k++) {
        if (!find(all[k])) {
            (void)add(all[k], 0, 1);
        }
    }
}

static int has_text(void) { return find(CF_UNICODETEXT) || find(CF_TEXT) || find(CF_OEMTEXT); }

static void told(void) {
    if (g_viewer) {
        user_tell(g_viewer, WM_DRAWCLIPBOARD, g_owner, 0);
    }
    for (uint32_t k = 0; k < LISTENERS; k++) {
        if (g_listen[k]) {
            user_tell(g_listen[k], WM_CLIPBOARDUPDATE, 0, 0);
        }
    }
}

static void catch_up(void) {
    const int news = g_news;

    if (g_open || news == NEWS_NONE) {
        return;
    }
    g_news = NEWS_NONE;
    if (news == NEWS_EMPTY && !g_items) {
        return;
    }
    if (g_owner) {
        user_tell(g_owner, WM_DESTROYCLIPBOARD, 0, 0);
    }
    g_owner = 0;
    forget_if(0);
    g_theirs = news == NEWS_TEXT;
    if (g_theirs) {
        add_made();
    }
    g_seq++;
    told();
}

void user_clip_theirs(int text) {
    g_news = text ? NEWS_TEXT : NEWS_EMPTY;
    catch_up();
}

static int mine(void) {
    if (g_open && g_open_tid == uh_tid()) {
        return 1;
    }
    uh_error(ERROR_NOT_OPEN);
    return 0;
}

/* ---- text in its forms ------------------------------------------------------------------------- */

/* Code page 437's upper half, which is what GetOEMCP says. */
static const wch k_oem[128] = {
    0xC7, 0xFC, 0xE9, 0xE2, 0xE4, 0xE0, 0xE5, 0xE7, 0xEA, 0xEB, 0xE8, 0xEF, 0xEE, 0xEC, 0xC4, 0xC5,
    0xC9, 0xE6, 0xC6, 0xF4, 0xF6, 0xF2, 0xFB, 0xF9, 0xFF, 0xD6, 0xDC, 0xA2, 0xA3, 0xA5, 0x20A7, 0x192,
    0xE1, 0xED, 0xF3, 0xFA, 0xF1, 0xD1, 0xAA, 0xBA, 0xBF, 0x2310, 0xAC, 0xBD, 0xBC, 0xA1, 0xAB, 0xBB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x3B1, 0xDF, 0x393, 0x3C0, 0x3A3, 0x3C3, 0xB5, 0x3C4, 0x3A6, 0x398, 0x3A9, 0x3B4, 0x221E, 0x3C6, 0x3B5, 0x2229,
    0x2261, 0xB1, 0x2265, 0x2264, 0x2320, 0x2321, 0xF7, 0x2248, 0xB0, 0x2219, 0xB7, 0x221A, 0x207F, 0xB2, 0x25A0, 0xA0};

static wch from_narrow(uint32_t fmt, uint8_t c) {
    return fmt == CF_OEMTEXT ? (c < 0x80u ? c : k_oem[c - 0x80u]) : user_wide((char)c);
}

static char to_narrow(uint32_t fmt, wch c) {
    if (fmt == CF_OEMTEXT && c >= 0x80u) {
        for (uint32_t k = 0; k < 128u; k++) {
            if (k_oem[k] == c) {
                return (char)(0x80u + k);
            }
        }
        return '?';
    }
    return user_ansi(c);
}

/* Up to its zero, or to the end of the memory when a program forgot that. */
static size_t length(uint64_t h, uint32_t fmt) {
    const size_t most = uh_global_size(h) / (fmt == CF_UNICODETEXT ? 2u : 1u);
    size_t n = 0;

    while (n < most && (fmt == CF_UNICODETEXT ? ((const wch *)(uintptr_t)h)[n] : ((const uint8_t *)(uintptr_t)h)[n])) {
        n++;
    }
    return n;
}

static uint64_t convert(uint64_t from, uint32_t was, uint32_t to) {
    const size_t n = length(from, was);
    const uint64_t h = uh_global((n + 1u) * (to == CF_UNICODETEXT ? 2u : 1u));

    for (size_t k = 0; h && k < n; k++) {
        const wch c = was == CF_UNICODETEXT ? ((const wch *)(uintptr_t)from)[k] : from_narrow(was, ((const uint8_t *)(uintptr_t)from)[k]);

        if (to == CF_UNICODETEXT) {
            ((wch *)(uintptr_t)h)[k] = c;
        } else {
            ((char *)(uintptr_t)h)[k] = to_narrow(to, c);
        }
    }
    return h;
}

/* A character has one length it is written in, and half of a pair of UTF-16's is none. */
static int in_its_length(uint32_t v, uint32_t more) {
    if (more == 2u) {
        return v >= 0x800u && (v < 0xD800u || v >= 0xE000u);
    }
    return more != 3u || (v >= 0x10000u && v <= 0x10FFFFu);
}

/* The desktop's text into Windows': UTF-16, and a line ends in two characters. */
static uint64_t from_utf8(const uint8_t *s, uint32_t n) {
    const uint64_t h = uh_global(((size_t)n * 2u + 1u) * 2u);
    wch *to = (wch *)(uintptr_t)h;
    uint32_t at = 0, k = 0;

    while (h && at < n && s[at]) {
        uint32_t c = s[at], more = c < 0x80u ? 0u : c >= 0xC2u && c < 0xE0u ? 1u : (c & 0xF0u) == 0xE0u ? 2u : c >= 0xF0u && c < 0xF5u ? 3u : 9u;
        uint32_t v = more == 0u ? c : more == 1u ? c & 0x1Fu : more == 2u ? c & 0xFu : c & 7u, got = 0;

        at++;
        while (more != 9u && got < more && at < n && (s[at] & 0xC0u) == 0x80u) {
            v = v << 6 | (s[at++] & 0x3Fu);
            got++;
        }
        if (more == 9u || got < more || !in_its_length(v, more)) {
            v = 0xFFFDu;
        }
        if (v == '\n' && !(k && to[k - 1u] == '\r')) {
            to[k++] = '\r';
        }
        if (v >= 0x10000u) {
            to[k++] = (wch)(0xD7C0u + (v >> 10));
            v = 0xDC00u | (v & 0x3FFu);
        }
        to[k++] = (wch)v;
    }
    return h;
}

/* And back: the bytes, for the caller to free, without a zero after them. */
static uint8_t *to_utf8(uint64_t h, uint32_t fmt, size_t *bytes) {
    const size_t n = length(h, fmt);
    uint8_t *to = uh_alloc(n * 3u + 4u);
    size_t k = 0, at = 0;

    while (to && at < n) {
        uint32_t c, next;

        if (fmt != CF_UNICODETEXT) {
            c = from_narrow(fmt, ((const uint8_t *)(uintptr_t)h)[at++]);
            next = at < n ? ((const uint8_t *)(uintptr_t)h)[at] : 0u;
        } else {
            c = ((const wch *)(uintptr_t)h)[at++];
            next = at < n ? ((const wch *)(uintptr_t)h)[at] : 0u;
            if (c >= 0xD800u && c < 0xE000u) {
                if (c < 0xDC00u && next >= 0xDC00u && next < 0xE000u) {
                    c = 0x10000u + ((c - 0xD800u) << 10) + (next - 0xDC00u);
                    at++;
                } else {
                    c = 0xFFFDu;
                }
            }
        }
        if (c != '\r' || next != '\n') {
            k += us_utf8(c, (char *)to + k);
        }
    }
    *bytes = k;
    return to;
}

/* ---- to and from the desktop ---------------------------------------------------------------------- */

/* Reading goes on in a thread of its own: whoever has the text may never give it, and the
 * program that waits for it is not to wait for ever. Either of the two may be done first. */
typedef struct {
    uint64_t pipe, ready;
    uint8_t *b;
    uint32_t n, cap, refs;
    int over;
} fetch_t;

static void fetch_put(fetch_t *f) {
    if (--f->refs == 0u) {
        uh_event_close(f->ready);
        uh_free(f->b);
        uh_free(f);
    }
}

static int fetch_add(fetch_t *f, const uint8_t *b, uint32_t n) {
    if (f->cap - f->n < n) {
        const uint32_t cap = f->cap ? f->cap * 2u : 8192u;
        uint8_t *bigger = cap <= FETCH_MOST ? uh_alloc(cap) : NULL;

        if (!bigger) {
            return 0;
        }
        for (uint32_t k = 0; k < f->n; k++) {
            bigger[k] = f->b[k];
        }
        uh_free(f->b);
        f->b = bigger;
        f->cap = cap;
    }
    for (uint32_t k = 0; k < n; k++) {
        f->b[f->n + k] = b[k];
    }
    f->n += n;
    return 1;
}

static void fetching(void *arg) {
    fetch_t *f = arg;
    uint8_t b[2048];
    int going = 1;

    while (going) {
        const uint32_t n = uh_read(f->pipe, b, sizeof(b));

        uh_lock();
        going = n && f->refs > 1u && fetch_add(f, b, n);
        f->over = !going;
        uh_wake(f->ready);
        uh_unlock();
    }
    uh_close(f->pipe);
    uh_lock();
    fetch_put(f);
    uh_unlock();
}

static uint64_t fetch(void) {
    fetch_t *f = uh_alloc(sizeof(*f));
    uint32_t n = 0, last = uh_now();
    uint64_t h = 0;

    if (!f) {
        return 0;
    }
    f->refs = 2;
    f->ready = uh_event();
    uh_lock();
    f->pipe = f->ready ? us_clip_ask() : 0u;
    if (!f->pipe || !uh_thread(fetching, f)) {
        if (f->pipe) {
            uh_close(f->pipe);
        }
        if (f->ready) {
            uh_event_close(f->ready);
        }
        uh_unlock();
        uh_free(f);
        return 0;
    }
    while (!f->over && uh_now() - last < FETCH_MS) {
        uh_unlock();
        uh_wait(f->ready, 100);
        uh_lock();
        if (f->n != n) {
            n = f->n;
            last = uh_now();
        }
    }
    if (f->over) {
        h = from_utf8(f->b, f->n);
    }
    fetch_put(f);
    uh_unlock();
    return h;
}

/* The text in the form the program left it in, made now if it put that off. The lock is
 * held, and let go of meanwhile. */
static item_t *original(void) {
    static const uint32_t all[] = {CF_UNICODETEXT, CF_TEXT, CF_OEMTEXT};
    item_t *i = NULL;

    for (uint32_t k = 0; k < 3u && (!i || i->made); k++) {
        i = find(all[k]);
    }
    if (i && !i->made && !i->h && g_owner) {
        const uint64_t owner = g_owner;
        const uint32_t fmt = i->fmt;

        uh_unlock();
        (void)SendMessageW(owner, WM_RENDERFORMAT, fmt, 0);
        uh_lock();
        i = find(fmt);
    }
    return i && !i->made && i->h ? i : NULL;
}

/* Somebody pastes what is ours. In a thread of its own too: they may be slow to read. */
static void giving(void *arg) {
    const uint64_t pipe = (uint64_t)(uintptr_t)arg;
    const item_t *i;
    uint8_t *s = NULL;
    size_t n = 0, at = 0;

    uh_lock();
    i = original();
    if (i) {
        s = to_utf8(i->h, i->fmt, &n);
    }
    uh_unlock();
    while (s && at < n) {
        const uint32_t k = uh_write(pipe, s + at, n - at > 32768u ? 32768u : (uint32_t)(n - at));

        if (!k) {
            break;
        }
        at += k;
    }
    uh_close(pipe);
    uh_free(s);
    user_thread_gone();              /* asking the owner may have made it one with a queue */
}

void user_clip_wanted(uint64_t pipe) {
    if (!uh_thread(giving, (void *)(uintptr_t)pipe)) {
        uh_close(pipe);
    }
}

/* ---- the exports ------------------------------------------------------------------------------------- */

ubool_t OpenClipboard(uint64_t wnd) {
    int ok;

    if (wnd && !user_is_window(wnd)) {
        uh_error(UERR_INVALID_WINDOW);
        return 0;
    }
    uh_lock();
    catch_up();
    ok = !g_open || g_open_wnd == wnd;
    if (ok) {
        if (!g_open) {
            g_changed = 0;
        }
        g_open = 1;
        g_open_wnd = wnd;
        g_open_tid = uh_tid();
    } else {
        uh_error(ERROR_ACCESS_DENIED);
    }
    uh_unlock();
    return ok;
}

/* Under the lock: what was put there is announced. */
static void closed(void) {
    g_open = 0;
    g_open_wnd = 0;
    g_open_tid = 0;
    if (g_changed) {
        g_news = NEWS_NONE;          /* whatever somebody else did meanwhile is over */
        g_changed = 0;
        if (has_text()) {
            add_made();
        }
        us_clip_set(!g_items ? US_CLIP_EMPTY : has_text() ? US_CLIP_TEXT : US_CLIP_OTHER);
        told();
    }
    catch_up();
}

ubool_t CloseClipboard(void) {
    int ok;

    uh_lock();
    ok = mine();
    if (ok) {
        closed();
    }
    uh_unlock();
    return ok;
}

ubool_t EmptyClipboard(void) {
    uint64_t was;
    int ok;

    uh_lock();
    ok = mine();
    was = g_owner;
    uh_unlock();
    if (!ok) {
        return 0;
    }
    if (was) {
        (void)SendMessageW(was, WM_DESTROYCLIPBOARD, 0, 0);
    }
    uh_lock();
    forget_if(0);
    g_owner = g_open_wnd;
    g_theirs = 0;
    g_changed = 1;
    g_seq++;
    uh_unlock();
    return 1;
}

uint64_t SetClipboardData(uint32_t fmt, uint64_t h) {
    item_t *i;
    int late;

    uh_lock();
    i = find(fmt);
    /* An owner asked for what it put off gives it without opening anything, and what it
     * gives is no change: it was listed all along. */
    late = i && !i->made && !i->h && h && g_owner;
    if (!late && !mine()) {
        h = 0;
    } else if (fmt == 0u) {
        uh_error(UERR_INVALID_PARAMETER);
        h = 0;
    } else if (!i && !(i = add(fmt, h, 0))) {
        uh_error(UERR_NOT_ENOUGH_MEMORY);
        h = 0;
    } else {
        if (i->h && i->h != h && is_memory(fmt)) {
            uh_global_free(i->h);
        }
        i->h = h;
        i->made = 0;
        if (!late) {
            forget_if(1);            /* made from what was there before */
            g_theirs = 0;
            g_changed = 1;
            g_seq++;
        }
    }
    uh_unlock();
    return h;
}

/* One that is made from another. The lock is held, and let go of meanwhile. */
static uint64_t make(uint32_t fmt) {
    const item_t *from;
    item_t *i;
    uint64_t h = 0;

    if (fmt == CF_LOCALE) {
        h = uh_global(4);
        if (h) {
            *(uint32_t *)(uintptr_t)h = 0x409u;
        }
    } else if (g_theirs && fmt == CF_UNICODETEXT) {
        uh_unlock();
        h = fetch();
        uh_lock();
    } else {
        from = g_theirs ? NULL : original();
        if (g_theirs && (i = find(CF_UNICODETEXT)) != NULL) {
            i->h = i->h ? i->h : make(CF_UNICODETEXT);
            from = i->h ? i : NULL;
        }
        h = from ? convert(from->h, from->fmt, fmt) : 0u;
    }
    return h;
}

uint64_t GetClipboardData(uint32_t fmt) {
    uint64_t h = 0;
    item_t *i;

    uh_lock();
    i = mine() ? find(fmt) : NULL;
    if (i && !i->h && i->made) {
        h = make(fmt);
        i = find(fmt);
        if (i) {
            i->h = h;
        }
    } else if (i && !i->h && g_owner) {
        const uint64_t owner = g_owner;

        uh_unlock();
        (void)SendMessageW(owner, WM_RENDERFORMAT, fmt, 0);
        uh_lock();
        i = find(fmt);
    }
    h = i ? i->h : 0u;
    uh_unlock();
    return h;
}

ubool_t IsClipboardFormatAvailable(uint32_t fmt) {
    int is;

    uh_lock();
    catch_up();
    is = find(fmt) != NULL;
    uh_unlock();
    return is;
}

int32_t CountClipboardFormats(void) {
    int32_t n = 0;

    uh_lock();
    catch_up();
    for (const item_t *i = g_items; i; i = i->next) {
        n++;
    }
    uh_unlock();
    return n;
}

uint32_t EnumClipboardFormats(uint32_t after) {
    const item_t *i;
    uint32_t fmt = 0;

    uh_lock();
    if (mine()) {
        i = after ? find(after) : g_items;
        i = after && i ? i->next : i;
        fmt = i ? i->fmt : 0u;
        uh_error(0);                 /* no more of them is no failure */
    }
    uh_unlock();
    return fmt;
}

int32_t GetPriorityClipboardFormat(const uint32_t *list, int32_t n) {
    int32_t found = -1;

    uh_lock();
    catch_up();
    if (!g_items) {
        found = 0;
    }
    for (int32_t k = 0; k < n && found == -1; k++) {
        if (find(list[k])) {
            found = (int32_t)list[k];
        }
    }
    uh_unlock();
    return found;
}

ubool_t GetUpdatedClipboardFormats(uint32_t *list, uint32_t cap, uint32_t *n) {
    uint32_t k = 0;

    uh_lock();
    catch_up();
    for (const item_t *i = g_items; i; i = i->next, k++) {
        if (list && k < cap) {
            list[k] = i->fmt;
        }
    }
    uh_unlock();
    *n = k;
    if (k > cap) {
        uh_error(UERR_INSUFFICIENT_BUFFER);
    }
    return k <= cap;
}

uint32_t GetClipboardSequenceNumber(void) {
    uint32_t n;

    uh_lock();
    catch_up();
    n = g_seq;
    uh_unlock();
    return n;
}

static uint64_t read_wnd(const uint64_t *which) {
    uint64_t w;

    uh_lock();
    catch_up();
    w = *which;
    uh_unlock();
    return w;
}

uint64_t GetClipboardOwner(void) { return read_wnd(&g_owner); }
uint64_t GetOpenClipboardWindow(void) { return read_wnd(&g_open_wnd); }
uint64_t GetClipboardViewer(void) { return read_wnd(&g_viewer); }

/* The older way of hearing of changes: each viewer passes them on to the next. */
uint64_t SetClipboardViewer(uint64_t wnd) {
    uint64_t was;

    if (wnd && !user_is_window(wnd)) {
        uh_error(UERR_INVALID_WINDOW);
        return 0;
    }
    uh_lock();
    was = g_viewer;
    g_viewer = wnd;
    uh_unlock();
    if (wnd) {
        (void)SendMessageW(wnd, WM_DRAWCLIPBOARD, GetClipboardOwner(), 0);
    }
    return was;
}

ubool_t ChangeClipboardChain(uint64_t gone, uint64_t next) {
    uint64_t first;
    int was;

    uh_lock();
    was = g_viewer == gone;
    if (was) {
        g_viewer = next;
    }
    first = g_viewer;
    uh_unlock();
    if (!was && first) {
        (void)SendMessageW(first, WM_CHANGECBCHAIN, gone, (int64_t)next);
    }
    return was;
}

static ubool_t listen(uint64_t from, uint64_t to, uint32_t error) {
    int done = 0;

    uh_lock();
    for (uint32_t k = 0; k < LISTENERS && !done; k++) {
        if (g_listen[k] == from) {
            g_listen[k] = to;
            done = 1;
        }
    }
    uh_unlock();
    if (!done) {
        uh_error(error);
    }
    return done;
}

ubool_t AddClipboardFormatListener(uint64_t wnd) {
    if (!user_is_window(wnd)) {
        uh_error(UERR_INVALID_WINDOW);
        return 0;
    }
    if (listen(wnd, wnd, UERR_INVALID_PARAMETER)) {
        uh_error(UERR_INVALID_PARAMETER);   /* once is enough */
        return 0;
    }
    return listen(0, wnd, UERR_NOT_ENOUGH_MEMORY);
}

ubool_t RemoveClipboardFormatListener(uint64_t wnd) {
    return wnd ? listen(wnd, 0, UERR_INVALID_PARAMETER) : 0;
}

/* ---- for window.c ------------------------------------------------------------------------------------ */

/* A window is about to go, while it can still be asked: what it put off it makes now, or
 * nobody ever will. Not `ask`: its thread ends, and runs nothing of its own any more. */
void uh_clip_leaves(uint64_t wnd, int ask) {
    item_t **at, *i;
    int late = 0;

    uh_lock();
    for (i = g_owner == wnd ? g_items : NULL; i; i = i->next) {
        late |= ask && !i->h && !i->made;
    }
    uh_unlock();
    if (late) {
        (void)SendMessageW(wnd, WM_RENDERALLFORMATS, 0, 0);
    }
    uh_lock();
    if (g_owner == wnd) {
        g_owner = 0;
        for (at = &g_items; (i = *at) != NULL;) {
            if (!i->h && !i->made) {
                *at = i->next;
                uh_free(i);
            } else {
                at = &i->next;
            }
        }
        if (!has_text()) {
            forget_if(1);
        }
    }
    if (g_open && g_open_wnd == wnd) {
        closed();
    }
    g_viewer = g_viewer == wnd ? 0u : g_viewer;
    for (uint32_t k = 0; k < LISTENERS; k++) {
        g_listen[k] = g_listen[k] == wnd ? 0u : g_listen[k];
    }
    uh_unlock();
}

/* A thread has ended, and nobody else can close what it opened. */
void uh_clip_thread_gone(void) {
    uh_lock();
    if (g_open && g_open_tid == uh_tid()) {
        closed();
    }
    uh_unlock();
}
