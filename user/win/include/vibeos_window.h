/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32's windows and messages (user/win/user32/window.c, docs/abi/windows.md W9):
 * the structures a program hands over, in Windows' layouts, and what the core needs
 * from whoever holds it - ntdll in user32.dll, a stand-in in the host tests. */
#ifndef VIBEOS_WINDOW_H
#define VIBEOS_WINDOW_H

#include <stddef.h>
#include <stdint.h>

typedef int32_t ubool_t;
typedef int64_t (*wndproc_t)(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);
typedef void (*timerproc_t)(uint64_t wnd, uint32_t msg, uint64_t id, uint32_t time);
typedef ubool_t (*enumproc_t)(uint64_t wnd, int64_t lp);
typedef int64_t (*hookproc_t)(int32_t code, uint64_t wp, int64_t lp);

typedef struct { int32_t left, top, right, bottom; } urect_t;
typedef struct { int32_t x, y; } upoint_t;

/* WNDCLASSEXA and WNDCLASSEXW; WNDCLASSA and W are the part from style to cls_name. */
typedef struct {
    uint32_t style;
    wndproc_t proc;
    int32_t cls_extra, wnd_extra;
    uint64_t instance, icon, cursor, brush;
    const void *menu_name, *cls_name;
} uclass_t;

typedef struct {
    uint32_t size, style;
    wndproc_t proc;
    int32_t cls_extra, wnd_extra;
    uint64_t instance, icon, cursor, brush;
    const void *menu_name, *cls_name;
    uint64_t icon_small;
} uclassex_t;

typedef struct {
    uint64_t wnd;
    uint32_t msg;
    uint64_t wp;
    int64_t lp;
    uint32_t time;
    upoint_t pt;
} umsg_t;   /* MSG */

typedef struct {
    void *param;
    uint64_t instance, menu, parent;
    int32_t cy, cx, y, x;
    uint32_t style;
    const void *name, *cls;
    uint32_t ex;
} ucreate_t;   /* CREATESTRUCT */

typedef struct {
    uint64_t wnd, after;
    int32_t x, y, cx, cy;
    uint32_t flags;
} uwinpos_t;   /* WINDOWPOS */

typedef struct {
    urect_t r[3];
    uwinpos_t *pos;
} unccalc_t;   /* NCCALCSIZE_PARAMS */

typedef struct {
    uint64_t dc;
    ubool_t erase;
    urect_t paint;
    ubool_t restore, inc_update;
    uint8_t reserved[32];
} upaint_t;   /* PAINTSTRUCT */

_Static_assert(sizeof(uclass_t) == 72 && sizeof(uclassex_t) == 80 && sizeof(umsg_t) == 48 &&
                   sizeof(ucreate_t) == 80 && sizeof(uwinpos_t) == 40 && sizeof(unccalc_t) == 56 &&
                   sizeof(upaint_t) == 72 && offsetof(umsg_t, pt) == 36 && offsetof(ucreate_t, name) == 56,
               "Windows' layouts");

#define UERR_NOT_ENOUGH_MEMORY    8u
#define UERR_INVALID_PARAMETER    87u
#define UERR_INSUFFICIENT_BUFFER  122u
#define UERR_INVALID_WINDOW       1400u
#define UERR_TLW_WITH_CHILD       1406u
#define UERR_NO_CLASS             1407u
#define UERR_OTHER_THREAD         1408u
#define UERR_CLASS_EXISTS         1410u
#define UERR_CLASS_MISSING        1411u
#define UERR_CLASS_IN_USE         1412u
#define UERR_INVALID_INDEX        1413u
#define UERR_NO_THREAD            1444u
#define UERR_TIMEOUT              1460u
#define UERR_QUOTA                1816u

#define WM_NULL              0x0000u
#define WM_CREATE            0x0001u
#define WM_DESTROY           0x0002u
#define WM_MOVE              0x0003u
#define WM_SIZE              0x0005u
#define WM_ACTIVATE          0x0006u
#define WM_SETFOCUS          0x0007u
#define WM_KILLFOCUS         0x0008u
#define WM_ENABLE            0x000Au
#define WM_SETTEXT           0x000Cu
#define WM_GETTEXT           0x000Du
#define WM_GETTEXTLENGTH     0x000Eu
#define WM_PAINT             0x000Fu
#define WM_CLOSE             0x0010u
#define WM_QUERYENDSESSION   0x0011u
#define WM_QUIT              0x0012u
#define WM_QUERYOPEN         0x0013u
#define WM_ERASEBKGND        0x0014u
#define WM_SHOWWINDOW        0x0018u
#define WM_CANCELMODE        0x001Fu
#define WM_MOUSEACTIVATE     0x0021u
#define WM_GETMINMAXINFO     0x0024u
#define WM_WINDOWPOSCHANGING 0x0046u
#define WM_WINDOWPOSCHANGED  0x0047u
#define WM_STYLECHANGING     0x007Cu
#define WM_STYLECHANGED      0x007Du
#define WM_NCCREATE          0x0081u
#define WM_NCDESTROY         0x0082u
#define WM_NCCALCSIZE        0x0083u
#define WM_NCHITTEST         0x0084u
#define WM_NCPAINT           0x0085u
#define WM_NCMOUSEMOVE       0x00A0u
#define WM_NCLBUTTONDOWN     0x00A1u
#define WM_SETCURSOR         0x0020u
#define WM_GETICON           0x007Fu
#define WM_SETICON           0x0080u
#define WM_NCACTIVATE        0x0086u
#define EM_REPLACESEL        0x00C2u
#define EM_GETLINE           0x00C4u
#define CB_GETLBTEXT         0x0148u
#define LB_GETTEXT           0x0189u
#define WM_KEYDOWN           0x0100u
#define WM_CHAR              0x0102u
#define WM_SYSKEYDOWN        0x0104u
#define WM_SYSCHAR           0x0106u
#define WM_SYSCOMMAND        0x0112u
#define WM_CONTEXTMENU       0x007Bu
#define WM_TIMER             0x0113u
#define WM_CTLCOLORMSGBOX    0x0132u
#define WM_PARENTNOTIFY      0x0210u
#define WM_CAPTURECHANGED    0x0215u
#define WM_KEYUP             0x0101u
#define WM_SYSKEYUP          0x0105u
#define WM_MOUSEMOVE         0x0200u
#define WM_LBUTTONDOWN       0x0201u
#define WM_MOUSEWHEEL        0x020Au
#define WM_MOUSEHWHEEL       0x020Eu
#define WM_MOUSEHOVER        0x02A1u
#define WM_MOUSELEAVE        0x02A3u
#define CS_DBLCLKS           0x0008u
#define WS_CLIPCHILDREN      0x02000000u
#define WM_USER              0x0400u

#define WS_POPUP       0x80000000u
#define WS_CHILD       0x40000000u
#define WS_MINIMIZE    0x20000000u
#define WS_VISIBLE     0x10000000u
#define WS_DISABLED    0x08000000u
#define WS_CLIPSIBLINGS 0x04000000u
#define WS_MAXIMIZE    0x01000000u
#define WS_CAPTION     0x00C00000u   /* border and dialogue frame together */
#define WS_BORDER      0x00800000u
#define WS_DLGFRAME    0x00400000u
#define WS_VSCROLL     0x00200000u
#define WS_HSCROLL     0x00100000u
#define WS_THICKFRAME  0x00040000u
#define WS_EX_DLGMODALFRAME  0x00000001u
#define WS_EX_NOPARENTNOTIFY 0x00000004u
#define WS_EX_TOPMOST        0x00000008u
#define WS_EX_WINDOWEDGE     0x00000100u
#define WS_EX_CLIENTEDGE     0x00000200u
#define WS_EX_STATICEDGE     0x00020000u
#define WS_EX_TOOLWINDOW     0x00000080u
#define WS_EX_NOACTIVATE     0x08000000u

#define SWP_NOSIZE       0x0001u
#define SWP_NOMOVE       0x0002u
#define SWP_NOZORDER     0x0004u
#define SWP_NOREDRAW     0x0008u
#define SWP_NOACTIVATE   0x0010u
#define SWP_FRAMECHANGED 0x0020u
#define SWP_SHOWWINDOW   0x0040u
#define SWP_HIDEWINDOW   0x0080u
#define SWP_NOSENDCHANGING 0x0400u
#define SWP_NOCLIENTSIZE 0x0800u     /* in WM_WINDOWPOSCHANGED: what did not change */
#define SWP_NOCLIENTMOVE 0x1000u

#define CW_USEDEFAULT  ((int32_t)0x80000000u)
#define HWND_MESSAGE   ((uint64_t)(int64_t)-3)
#define HWND_BROADCAST 0xFFFFull
#define PM_REMOVE      1u

#define USER_SCREEN_W 1024
#define USER_SCREEN_H 768
#define USER_DESKTOP  0x10010ull     /* slot 0x10, first use: what GetDesktopWindow gives */

/* ---- what the core stands on --------------------------------------------------------- */

void *uh_alloc(size_t n);            /* zeroed, or null */
void uh_free(void *p);
void uh_lock(void);                  /* one lock, never held while a program's code runs */
void uh_unlock(void);
uint32_t uh_tid(void);
uint32_t uh_pid(void);
uint32_t uh_now(void);               /* milliseconds, wrapping */
uint64_t uh_event(void);             /* an auto-reset event, 0 when there is none to have */
void uh_event_close(uint64_t ev);
void uh_wake(uint64_t ev);
void uh_wait(uint64_t ev, uint32_t ms);   /* until woken or ms have passed; ~0 is for ever */
/* Until one of the `n` handles is there, whose number it answers, or the event, which is `n`;
 * WAIT_TIMEOUT_ when ms have passed, WAIT_FAILED_ when one of them cannot be waited for. */
#define WAIT_TIMEOUT_ 0x102u
#define WAIT_FAILED_  0xFFFFFFFFu
uint32_t uh_wait_any(const uint64_t *h, uint32_t n, uint64_t ev, uint32_t ms);
void uh_error(uint32_t e);
int uh_thread(void (*run)(void *), void *arg);       /* 1 when it was begun */
uint32_t uh_read(uint64_t h, void *b, uint32_t n);   /* of a pipe: 0 is the end, or that it is broken */
uint32_t uh_write(uint64_t h, const void *b, uint32_t n);
void uh_close(uint64_t h);
uint64_t uh_global(size_t n);        /* kernel32's GlobalAlloc: zeroed, and the handle is the address */
size_t uh_global_size(uint64_t h);
void uh_global_free(uint64_t h);
uint64_t uh_dc(uint64_t wnd, const urect_t *only);   /* to draw there, and no further than `only` if it is one */
void uh_dc_done(uint64_t wnd, uint64_t dc);
int uh_erase(uint64_t wnd, uint64_t dc, uint64_t brush);   /* the client area, with a class's brush */
uint64_t uh_ctlcolor(uint32_t msg, uint64_t dc);   /* what DefWindowProc says of a control's colours */
void user_popup(uint64_t wnd, const urect_t *around, int right);   /* before it is shown: what it stands below, or on the right of */
void uh_caret(uint64_t wnd, int on); /* out of the way while that is painted, and back */
void uh_caret_gone(uint64_t wnd);    /* the window is going, and the caret in it */
void uh_frame(uint64_t wnd);         /* its border and its scroll bars, drawn */
void uh_track(uint64_t wnd, uint32_t hit, int64_t lp);   /* pressed on a scroll bar: until it is let go */
void uh_screen_size(int32_t w, int32_t h);
void uh_idle(void);                  /* this thread is about to wait: what it drew is to be seen */

/* ---- what is not an export ------------------------------------------------------------ */

ubool_t user_start(void);            /* the desktop window; once, before anything else */
void user_thread_gone(void);         /* the calling thread ends: its windows and its queue go */
ubool_t user_is_window(uint64_t wnd);
upoint_t user_screen(void);          /* its size */
int user_key_held(int32_t vk);       /* as the keyboard is now */
upoint_t user_cursor(void);
void user_through(uint64_t wnd, int on);   /* the mouse goes to what is under it */
uint16_t user_wide(char c);          /* of Windows-1252 */

/* Where a window's client area is in its picture and what of it can be seen: `seen`, without
 * the `n` rectangles of `hidden`, which is the caller's to free. All in the client's own
 * coordinates; `x` and `y` are where those begin in the picture. Null: nowhere. */
typedef struct {
    void *canvas;
    int32_t x, y;
    urect_t seen, *hidden;
    uint32_t n;
} uplace_t;
int user_place(uint64_t wnd, uplace_t *p, int whole);   /* whole: the window's own coordinates, with its border and bars */

/* A scroll bar: as SCROLLINFO has it, what of it is held down - 0xFF is nothing - and where
 * the thumb is meanwhile. 0 is the horizontal one, 1 the vertical; a control has one of them. */
typedef struct { int32_t min, max, page, pos, track; uint8_t held, off; } uscroll_t;
int user_bar(uint64_t wnd, int which, uscroll_t *b, int put);
/* Whose border is it? The compositor frames what has a title or can be made larger; a child's, a
 * list's that drops down, a menu's is the program's own. */
static inline int user_framed(uint32_t style) {
    return !(style & WS_CHILD) && ((style & WS_CAPTION) == WS_CAPTION || (style & WS_THICKFRAME));
}
uint64_t user_menu(uint64_t wnd, int which, int put, uint64_t h);   /* 0 its bar, 1 the one for its title */
int user_bar_at(uint64_t wnd, urect_t *r);                           /* its menu bar, in the window's coordinates */
char user_ansi(uint16_t c);
void user_tell(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);   /* posted, with the lock held */

/* clip.c, for window.c */
void uh_clip_leaves(uint64_t wnd, int ask);
void uh_clip_thread_gone(void);

/* menu.c and menuloop.c, for window.c */
uint64_t uh_menu_load(uint64_t inst, uint64_t name, int wide);
void uh_menu_gone(uint64_t h);
void uh_props_gone(uint64_t wnd);    /* system.c: with the lock held */
int32_t uh_menu_high(uint64_t h, uint64_t wnd, int32_t w);
void uh_menu_bar(uint64_t wnd, uint64_t dc, const urect_t *r);
void uh_menu_loop(uint64_t wnd, int mouse, int64_t lp);
void uh_menu_end(uint64_t wnd);                                      /* of that window, or whoever's it is */
int uh_menu_on(void);
uint32_t user_bars(uint64_t wnd, urect_t *client, urect_t bar[2]);   /* in the window's coordinates; which there are */
int user_restyle(uint64_t wnd, uint32_t bits, uint32_t on);          /* unannounced; whether that changed anything */
void user_drawn(uint64_t wnd, void *canvas, int keep);   /* show it, and give the picture back */

/* hook.c: the first of that kind asked, which asks the others; 0 when there is none. Not with
 * the lock held, but for the last. */
#define WH_MSGFILTER      (-1)
#define WH_KEYBOARD       2
#define WH_GETMESSAGE     3
#define WH_CALLWNDPROC    4
#define WH_CBT            5
#define WH_SYSMSGFILTER   6
#define WH_MOUSE          7
#define WH_CALLWNDPROCRET 12
#define HCBT_MINMAX       1
#define HCBT_CREATEWND    3
#define HCBT_DESTROYWND   4
#define HCBT_ACTIVATE     5
#define HCBT_SYSCOMMAND   8
#define HCBT_SETFOCUS     9
int64_t uh_hook(int32_t kind, int32_t code, uint64_t wp, int64_t lp);
ubool_t CallMsgFilterW(umsg_t *m, int32_t code);
void uh_hooks_gone(uint32_t tid);

/* icon.c: Windows' own cursors are this and their number. */
#define OWN_CURSOR 0x10000u
uint64_t SetCursor(uint64_t h);

#endif
