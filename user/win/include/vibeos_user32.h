/* SPDX-License-Identifier: GPL-3.0-or-later */
/* user32's own exports as its other files call them: the controls and the dialogs are
 * written as a program's would be, on handles and messages (docs/abi/windows.md W9 step 4). */
#ifndef VIBEOS_USER32_H
#define VIBEOS_USER32_H

#include "vibeos_window.h"

typedef uint16_t wch;
typedef int64_t (*dlgproc_t)(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);

/* window.c */
int64_t SendMessageW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);
int64_t SendMessageA(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);
ubool_t PostMessageW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);
void PostQuitMessage(int32_t code);
ubool_t GetMessageW(umsg_t *m, uint64_t wnd, uint32_t lo, uint32_t hi);
ubool_t TranslateMessage(const umsg_t *m);
int64_t DispatchMessageA(const umsg_t *m);
int64_t DispatchMessageW(const umsg_t *m);
int64_t DefWindowProcW(uint64_t wnd, uint32_t msg, uint64_t wp, int64_t lp);
uint16_t RegisterClassExW(const uclassex_t *c);
uint64_t CreateWindowExA(uint32_t ex, const char *cls, const char *name, uint32_t style, int32_t x, int32_t y,
                         int32_t w, int32_t h, uint64_t parent, uint64_t menu, uint64_t inst, void *param);
uint64_t CreateWindowExW(uint32_t ex, const wch *cls, const wch *name, uint32_t style, int32_t x, int32_t y,
                         int32_t w, int32_t h, uint64_t parent, uint64_t menu, uint64_t inst, void *param);
ubool_t DestroyWindow(uint64_t wnd);
ubool_t ShowWindow(uint64_t wnd, int32_t cmd);
ubool_t SetWindowPos(uint64_t wnd, uint64_t after, int32_t x, int32_t y, int32_t cx, int32_t cy, uint32_t flags);
ubool_t IsWindow(uint64_t wnd);
ubool_t IsWindowEnabled(uint64_t wnd);
ubool_t EnableWindow(uint64_t wnd, ubool_t on);
ubool_t IsChild(uint64_t parent, uint64_t wnd);
uint64_t GetWindow(uint64_t wnd, uint32_t cmd);
uint64_t GetParent(uint64_t wnd);
uint64_t GetAncestor(uint64_t wnd, uint32_t flags);
uint64_t GetDlgItem(uint64_t wnd, int32_t id);
int32_t GetDlgCtrlID(uint64_t wnd);
uint64_t GetFocus(void);
uint64_t SetFocus(uint64_t wnd);
uint64_t GetActiveWindow(void);
uint64_t SetActiveWindow(uint64_t wnd);
uint64_t GetCapture(void);
uint64_t SetCapture(uint64_t wnd);
ubool_t ReleaseCapture(void);
int16_t GetKeyState(int32_t vk);
int64_t GetWindowLongPtrW(uint64_t wnd, int32_t index);
int64_t SetWindowLongPtrW(uint64_t wnd, int32_t index, int64_t v);
int32_t GetWindowTextW(uint64_t wnd, wch *s, int32_t cap);
int32_t GetWindowTextA(uint64_t wnd, char *s, int32_t cap);
int32_t GetWindowTextLengthW(uint64_t wnd);
ubool_t SetWindowTextW(uint64_t wnd, const wch *s);
ubool_t SetWindowTextA(uint64_t wnd, const char *s);
ubool_t GetClientRect(uint64_t wnd, urect_t *r);
ubool_t GetWindowRect(uint64_t wnd, urect_t *r);
int32_t MapWindowPoints(uint64_t from, uint64_t to, upoint_t *p, uint32_t n);
ubool_t AdjustWindowRectEx(urect_t *r, uint32_t style, ubool_t menu, uint32_t ex);
ubool_t InvalidateRect(uint64_t wnd, const urect_t *r, ubool_t erase);
ubool_t UpdateWindow(uint64_t wnd);
uint64_t BeginPaint(uint64_t wnd, upaint_t *ps);
ubool_t EndPaint(uint64_t wnd, const upaint_t *ps);

/* paint.c */
uint64_t GetDC(uint64_t wnd);
int32_t ReleaseDC(uint64_t wnd, uint64_t dc);
uint32_t GetSysColor(int32_t i);
uint64_t GetSysColorBrush(int32_t i);
int32_t FillRect(uint64_t dc, const urect_t *r, uint64_t brush);
int32_t FrameRect(uint64_t dc, const urect_t *r, uint64_t brush);
ubool_t DrawFocusRect(uint64_t dc, const urect_t *r);
int32_t DrawTextW(uint64_t dc, const wch *s, int32_t count, urect_t *r, uint32_t flags);

ubool_t InflateRect(urect_t *r, int32_t x, int32_t y);
ubool_t OffsetRect(urect_t *r, int32_t x, int32_t y);
ubool_t IntersectRect(urect_t *to, const urect_t *a, const urect_t *b);
ubool_t IsRectEmpty(const urect_t *r);
ubool_t SetRectEmpty(urect_t *r);
uint64_t GetWindowDC(uint64_t wnd);
ubool_t GetUpdateRect(uint64_t wnd, urect_t *r, ubool_t erase);
uint64_t SetTimer(uint64_t wnd, uint64_t id, uint32_t ms, timerproc_t proc);
ubool_t KillTimer(uint64_t wnd, uint64_t id);

/* scroll.c and caret.c */
typedef struct { uint32_t size, mask; int32_t min, max; uint32_t page; int32_t pos, track; } uscrollinfo_t;
_Static_assert(sizeof(uscrollinfo_t) == 28, "SCROLLINFO");
int32_t SetScrollInfo(uint64_t wnd, int32_t bar, const uscrollinfo_t *s, ubool_t draw);
ubool_t GetScrollInfo(uint64_t wnd, int32_t bar, uscrollinfo_t *s);
ubool_t CreateCaret(uint64_t wnd, uint64_t bitmap, int32_t w, int32_t h);
ubool_t DestroyCaret(void);
ubool_t SetCaretPos(int32_t x, int32_t y);
ubool_t HideCaret(uint64_t wnd);
ubool_t ShowCaret(uint64_t wnd);
ubool_t MessageBeep(uint32_t type);

/* dialog.c */
uint64_t GetNextDlgTabItem(uint64_t dlg, uint64_t ctl, ubool_t back);
uint64_t GetNextDlgGroupItem(uint64_t dlg, uint64_t ctl, ubool_t back);

/* gdi32 */
extern uint64_t CreateSolidBrush(uint32_t colour), SelectObject(uint64_t dc, uint64_t o), CreatePen(int32_t style, int32_t w, uint32_t colour);
extern uint64_t CreateFontW(int32_t h, int32_t w, int32_t esc, int32_t orient, int32_t weight, uint32_t italic, uint32_t under,
                            uint32_t strike, uint32_t set, uint32_t out, uint32_t clip, uint32_t quality, uint32_t pitch, const wch *face);
extern uint64_t GetStockObject(int32_t i), CreateCompatibleDC(uint64_t dc);
extern ubool_t DeleteObject(uint64_t o), DeleteDC(uint64_t dc), RestoreDC(uint64_t dc, int32_t n);
extern ubool_t GetTextExtentPoint32W(uint64_t dc, const wch *s, int32_t n, upoint_t *size);
extern ubool_t Ellipse(uint64_t dc, int32_t l, int32_t t, int32_t r, int32_t b);
extern ubool_t BitBlt(uint64_t dc, int32_t x, int32_t y, int32_t w, int32_t h, uint64_t from, int32_t sx, int32_t sy, uint32_t rop);
extern uint32_t SetTextColor(uint64_t dc, uint32_t colour), SetBkColor(uint64_t dc, uint32_t colour);
extern int32_t SetBkMode(uint64_t dc, int32_t mode), SaveDC(uint64_t dc), GetObjectW(uint64_t o, int32_t n, void *to);

#define WM_SETFONT        0x0030u
#define WM_GETFONT        0x0031u
#define WM_DRAWITEM       0x002Bu
#define WM_NEXTDLGCTL     0x0028u
#define WM_GETDLGCODE     0x0087u
#define WM_INITDIALOG     0x0110u
#define WM_COMMAND        0x0111u
#define WM_CTLCOLOREDIT   0x0133u
#define WM_CTLCOLORLISTBOX 0x0134u
#define WM_CTLCOLORBTN    0x0135u
#define WM_CTLCOLORDLG    0x0136u
#define WM_CTLCOLORSTATIC 0x0138u
#define WM_CTLCOLORSCROLLBAR 0x0137u
#define WM_LBUTTONUP      0x0202u
#define WM_LBUTTONDBLCLK  0x0203u

#define DLGC_WANTARROWS      0x0001u
#define DLGC_WANTTAB         0x0002u
#define DLGC_WANTMESSAGE     0x0004u
#define DLGC_HASSETSEL       0x0008u
#define DLGC_DEFPUSHBUTTON   0x0010u
#define DLGC_UNDEFPUSHBUTTON 0x0020u
#define DLGC_RADIOBUTTON     0x0040u
#define DLGC_WANTCHARS       0x0080u
#define DLGC_STATIC          0x0100u
#define DLGC_BUTTON          0x2000u

#define WS_GROUP             0x00020000u
#define WS_TABSTOP           0x00010000u
#define WS_SYSMENU           0x00080000u
#define WS_EX_CONTROLPARENT  0x00010000u
#define BM_GETCHECK 0xF0u
#define BM_SETCHECK 0xF1u
#define BM_GETSTATE 0xF2u
#define BM_SETSTATE 0xF3u
#define BM_SETSTYLE 0xF4u
#define BM_CLICK    0xF5u
#define BM_GETIMAGE 0xF6u
#define BM_SETIMAGE 0xF7u
#define GWL_STYLE   (-16)
#define GWL_EXSTYLE (-20)
#define GW_CHILD    5u
#define GW_HWNDNEXT 2u

#define DT_CENTER     0x001u
#define DT_RIGHT      0x002u
#define DT_VCENTER    0x004u
#define DT_BOTTOM     0x008u
#define DT_WORDBREAK  0x010u
#define DT_SINGLELINE 0x020u
#define DT_EXPANDTABS 0x040u
#define DT_NOCLIP     0x100u
#define DT_CALCRECT   0x400u
#define DT_NOPREFIX   0x800u

typedef struct {
    uint32_t type, id, item, action, state;
    uint64_t wnd, dc;
    urect_t r;
    uint64_t data;
} udrawitem_t;   /* DRAWITEMSTRUCT */
_Static_assert(sizeof(udrawitem_t) == 64 && offsetof(udrawitem_t, wnd) == 24, "Windows' layout");

int scroll_start(void);              /* scroll.c's class, for controls_start */
int edit_start(void);
typedef struct { uint32_t type, id, item, width, height; uint64_t data; } umeasure_t;
typedef struct { uint32_t type, id, item; uint64_t wnd, data; } udelete_t;
typedef struct { uint32_t type, id; uint64_t wnd; uint32_t item1; uint64_t data1; uint32_t item2; uint64_t data2; uint32_t locale; } ucompare_t;
_Static_assert(sizeof(umeasure_t) == 32 && sizeof(udelete_t) == 32 && sizeof(ucompare_t) == 56, "Windows' layouts");
#define EM_SETSEL   0xB1u
#define WM_MEASUREITEM 0x002Cu
#define WM_DELETEITEM  0x002Du
#define WM_COMPAREITEM 0x0039u
#define WM_INITMENU        0x0116u
#define WM_INITMENUPOPUP   0x0117u
#define WM_MENUSELECT      0x011Fu
#define WM_MENUCHAR        0x0120u
#define WM_UNINITMENUPOPUP 0x0125u
#define WM_MENUCOMMAND     0x0126u
#define WM_ENTERMENULOOP   0x0211u
#define WM_EXITMENULOOP    0x0212u
#define WM_RBUTTONDOWN     0x0204u
#define WM_RBUTTONUP       0x0205u

/* A row of a menu. Its rectangle is from the corner of what shows it, as last laid out. */
#define MFT_BITMAP     0x0004u
#define MFT_BARBREAK   0x0020u
#define MFT_BREAK      0x0040u
#define MFT_OWNERDRAW  0x0100u
#define MFT_RADIOCHECK 0x0200u
#define MFT_SEPARATOR  0x0800u
#define MFT_RIGHT      0x4000u
#define MFS_GRAYED     0x0003u
#define MFS_CHECKED    0x0008u
#define MFS_HILITE     0x0080u
#define MFS_DEFAULT    0x1000u
typedef struct {
    uint32_t type, state, id;
    uint64_t sub, checked, unchecked, bitmap, data;
    wch *text;
    urect_t r;
} mrow_t;
int user_menu_row(uint64_t h, int32_t i, mrow_t *to);   /* a copy; its text is the caller's to uh_free */
void user_menu_place(uint64_t h, int32_t i, const urect_t *r);
uint32_t user_menu_style(uint64_t h, uint64_t *brush);
uint64_t CreatePopupMenu(void);
ubool_t IsMenu(uint64_t h);
ubool_t DestroyMenu(uint64_t h);
ubool_t TrackPopupMenu(uint64_t h, uint32_t flags, int32_t x, int32_t y, int32_t zero, uint64_t wnd, const void *r);

/* The clipboard (clip.c). */
#define CF_UNICODETEXT 13u
ubool_t OpenClipboard(uint64_t wnd);
ubool_t CloseClipboard(void);
ubool_t EmptyClipboard(void);
uint64_t SetClipboardData(uint32_t fmt, uint64_t h);
uint64_t GetClipboardData(uint32_t fmt);
ubool_t IsClipboardFormatAvailable(uint32_t fmt);
ubool_t AppendMenuW(uint64_t h, uint32_t flags, uint64_t id, const wch *what);
int32_t GetMenuItemCount(uint64_t h);
uint64_t GetMenu(uint64_t wnd);
int menu_start(void);
extern ubool_t SetViewportOrgEx(uint64_t dc, int32_t x, int32_t y, upoint_t *was);
int list_start(void);
int combo_start(void);
void combo_list(uint64_t wnd, int how);   /* the mouse chose in the list (1), or pressed beside it (0) */
int combo_key(uint64_t wnd, uint32_t vk, int alt);   /* of an edit control in one: is this key the whole's? */
int combo_open(uint64_t wnd);
#define LIST_DRAWN     0x0030u       /* styles of a list: its owner draws it, fixed or each its own height */
#define LBS_HASSTRINGS 0x0040u
wch *CharUpperW(wch *s);             /* user32.c; of a character alone, too */
int controls_start(void);            /* registers the classes there are always; once, after user_start */
wch *user_text(uint64_t wnd);        /* a window's text, the caller's to uh_free; null when there is no memory */
const void *uh_resource(uint64_t inst, uint32_t type, const void *name, int wide);   /* in a program's image, or null */
const void *uh_resource_of(uint64_t inst, uint32_t type, const void *name, int wide, uint32_t *size);   /* and how long it is */
void *uh_file(const void *name, int wide, uint32_t *size);   /* all of a file, the caller's to uh_free, or null and why */
/* icon.c: Windows' own icons are this and their number. */
#define OWN_ICON   0x20000u
uint64_t LoadImageW(uint64_t inst, const wch *name, uint32_t type, int32_t w, int32_t h, uint32_t flags);
ubool_t DrawIconEx(uint64_t dc, int32_t x, int32_t y, uint64_t icon, int32_t w, int32_t h, uint32_t step, uint64_t brush, uint32_t flags);
int user_icon_size(uint64_t h, upoint_t *size);
void uh_say(const wch *title, const wch *text);   /* where there is no screen to say it on */

#endif
