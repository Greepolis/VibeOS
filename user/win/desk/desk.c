/* SPDX-License-Identifier: GPL-3.0-or-later */
/* A Windows program with a window (docs/abi/windows.md W9 step 3), as one is written for
 * Windows: a class, a window with a child, a loop of messages, GDI in WM_PAINT. What
 * scripts/dev/compositor-test.py starts under labwc: it looks for the picture on the
 * screen, types, clicks and closes it, and reads what the program says it was told. */

#include <windows.h>

static char g_typed[32];
static int g_shown;

static void say(const char *format, int a, int b) {
    char line[80];
    DWORD n = (DWORD)wsprintfA(line, format, a, b);

    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), line, n, &n, NULL);
}

static LRESULT CALLBACK button(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    static int over;
    PAINTSTRUCT ps;
    RECT r;

    switch (msg) {
    case WM_PAINT:
        BeginPaint(w, &ps);
        GetClientRect(w, &r);
        FrameRect(ps.hdc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
        SetBkMode(ps.hdc, TRANSPARENT);
        DrawTextA(ps.hdc, "Click me", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        EndPaint(w, &ps);
        return 0;
    case WM_MOUSEMOVE:
        if (!over++) {
            say("WIN_OVER %d\n", GetDlgCtrlID(w), 0);
            say("WIN_CURSOR %d\n", GetCursor() == (HCURSOR)GetClassLongPtrA(w, GCLP_HCURSOR), 0);
        }
        return 0;
    case WM_LBUTTONDOWN:
        say("WIN_CLICK %d\n", GetDlgCtrlID(w), 0);
        SetFocus(GetDlgItem(GetParent(w), 6));    /* what is typed from here on goes there */
        return 0;
    default:
        return DefWindowProcA(w, msg, wp, lp);
    }
}

static int CALLBACK one_more(const LOGFONTA *l, const TEXTMETRICA *m, DWORD type, LPARAM n) {
    (void)l;
    (void)m;
    *(int *)n += type == TRUETYPE_FONTTYPE;
    return 1;
}

/* A name every program knows, which here is a font of the machine's that stands in for it. */
static int g_font;
static void font_says(HDC dc) {
    HFONT f = CreateFontA(-28, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, 0, 0, "Arial");
    HGDIOBJ old = SelectObject(dc, f);
    LOGFONTA all = {0};
    TEXTMETRICA m;
    SIZE narrow, wide;
    int good, n = 0;

    all.lfCharSet = DEFAULT_CHARSET;
    TextOutA(dc, 110, 66, "TrueType: Arial", 15);
    good = GetTextMetricsA(dc, &m) && (m.tmPitchAndFamily & TMPF_TRUETYPE) && m.tmHeight > 28;
    good |= (GetTextExtentPoint32A(dc, "i", 1, &narrow) && GetTextExtentPoint32A(dc, "W", 1, &wide) && 2 * narrow.cx < wide.cx) << 1;
    EnumFontFamiliesExA(dc, &all, one_more, (LPARAM)&n, 0);
    good |= (n > 0) << 2;
    g_font = good;
    SelectObject(dc, old);
    DeleteObject(f);
}

/* A hook, as MFC makes its windows through, and a wait for a handle or a message. */
static int g_born;
static LRESULT CALLBACK born(int code, WPARAM wp, LPARAM lp) {
    g_born += code == HCBT_CREATEWND;
    return CallNextHookEx(NULL, code, wp, lp);
}

static int waits_say(HWND w) {
    HHOOK h = SetWindowsHookExA(WH_CBT, born, NULL, GetCurrentThreadId());
    HWND c = CreateWindowA("STATIC", "", WS_CHILD, 0, 0, 1, 1, w, NULL, NULL, NULL);
    HANDLE ev = CreateEventA(NULL, FALSE, TRUE, NULL);
    int good = h && c && g_born == 1 && UnhookWindowsHookEx(h);

    DestroyWindow(c);
    good |= (MsgWaitForMultipleObjects(1, &ev, FALSE, 5000, QS_TIMER) == WAIT_OBJECT_0) << 1;
    good |= (MsgWaitForMultipleObjects(1, &ev, FALSE, 20, QS_HOTKEY) == WAIT_TIMEOUT) << 2;
    SetTimer(w, 9, 30, NULL);
    good |= (MsgWaitForMultipleObjects(1, &ev, FALSE, 5000, QS_TIMER) == WAIT_OBJECT_0 + 1) << 3;
    KillTimer(w, 9);
    CloseHandle(ev);
    return good;
}

static void paint(HWND w) {
    static const COLORREF colours[4] = {RGB(255, 0, 0), RGB(0, 255, 0), RGB(0, 0, 255), RGB(255, 255, 0)};
    PAINTSTRUCT ps;
    RECT r, q;

    BeginPaint(w, &ps);
    GetClientRect(w, &r);
    for (int i = 0; i < 4; i++) {
        HBRUSH b = CreateSolidBrush(colours[i]);

        q.left = i % 2 ? r.right / 2 : 0;
        q.right = i % 2 ? r.right : r.right / 2;
        q.top = i / 2 ? r.bottom / 2 : 0;
        q.bottom = i / 2 ? r.bottom : r.bottom / 2;
        FillRect(ps.hdc, &q, b);
        DeleteObject(b);
    }
    TextOutA(ps.hdc, 20, 20, "Windows on Giano OS", 19);
    TextOutA(ps.hdc, 20, 40, g_typed, lstrlenA(g_typed));
    DrawIcon(ps.hdc, 20, 70, LoadIconA(NULL, (LPCSTR)IDI_EXCLAMATION));
    DrawIcon(ps.hdc, 60, 70, LoadIconA(NULL, (LPCSTR)IDI_ASTERISK));
    font_says(ps.hdc);
    EndPaint(w, &ps);
}

static int g_row;
static HWND g_had;

static void row(HWND c) {
    const int now = (int)SendMessageA(c, CB_GETCURSEL, 0, 0);

    if (now != g_row) {
        say("WIN_ROW %d\n", g_row = now, 0);
    }
}

static void combo(HWND c, int what) {
    if (what == CBN_DROPDOWN) {
        g_row = (int)SendMessageA(c, CB_GETCURSEL, 0, 0);
        say("WIN_DROP\n", 0, 0);
        SetTimer(GetParent(c), 3, 100, NULL);
    } else if (what == CBN_CLOSEUP) {
        KillTimer(GetParent(c), 3);
        say("WIN_PICK %d\n", (int)SendMessageA(c, CB_GETCURSEL, 0, 0), 0);
    }
}

/* A bar of two words, the first with another menu in it. */
static HMENU bar(void) {
    HMENU all = CreateMenu(), file = CreatePopupMenu(), more = CreatePopupMenu(), help = CreatePopupMenu();

    AppendMenuA(more, MF_STRING, 21, "Deeper &one");
    AppendMenuA(more, MF_STRING | MF_CHECKED, 22, "Deeper &two");
    AppendMenuA(file, MF_STRING, 11, "&Open a thing\tCtrl+O");
    AppendMenuA(file, MF_STRING | MF_GRAYED, 12, "&Not now");
    AppendMenuA(file, MF_SEPARATOR, 0, NULL);
    AppendMenuA(file, MF_POPUP, (UINT_PTR)more, "&More of them");
    AppendMenuA(help, MF_STRING, 31, "&About");
    AppendMenuA(all, MF_POPUP, (UINT_PTR)file, "&File");
    AppendMenuA(all, MF_POPUP, (UINT_PTR)help, "&Help");
    return all;
}

static void context(HWND w, int x, int y) {
    HMENU h = CreatePopupMenu();

    AppendMenuA(h, MF_STRING, 41, "Row one");
    AppendMenuA(h, MF_STRING, 42, "Row two");
    say("WIN_ASKED\n", 0, 0);
    say("WIN_TOOK %d\n", TrackPopupMenu(h, TPM_RETURNCMD, x, y, 0, w, NULL), 0);
    DestroyMenu(h);
}

/* Another program, for what goes between two of them: this one again, with one word. */
static void second(void) {
    STARTUPINFOA s;
    PROCESS_INFORMATION p;
    char line[MAX_PATH + 16];
    DWORD n = GetModuleFileNameA(NULL, line, MAX_PATH);

    lstrcpyA(line + n, " paste");
    SecureZeroMemory(&s, sizeof(s));
    s.cb = sizeof(s);
    if (CreateProcessA(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &s, &p)) {
        CloseHandle(p.hThread);
        CloseHandle(p.hProcess);
    } else {
        say("WIN_ALONE %d\n", (int)GetLastError(), 0);
    }
}

/* One control to write in, and F3 to be out of the way. */
static LRESULT CALLBACK proc2(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    char s[20];
    int n;

    if (msg == WM_SETFOCUS) {
        SetFocus(GetDlgItem(w, 6));
    } else if (msg == WM_TIMER) {
        KillTimer(w, wp);
        say("WIN2_SHOWN\n", 0, 0);
    } else if (msg == WM_COMMAND && HIWORD(wp) == EN_CHANGE) {
        n = GetWindowTextA((HWND)lp, s, sizeof(s));
        say("WIN2_EDIT %d %c\n", n, n ? s[n - 1] : '-');
    }
    return DefWindowProcA(w, msg, wp, lp);
}

static void desk_second(void) {
    WNDCLASSA c;
    HWND w;
    MSG m;

    SecureZeroMemory(&c, sizeof(c));
    c.hInstance = GetModuleHandleA(NULL);
    c.lpfnWndProc = proc2;
    c.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    c.lpszClassName = "GianoSecond";
    RegisterClassA(&c);
    w = CreateWindowExA(0, "GianoSecond", "Giano Two", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 300, 120, NULL, NULL, c.hInstance, NULL);
    CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 20, 20, 200, 24, w, (HMENU)6, c.hInstance, NULL);
    ShowWindow(w, SW_SHOWDEFAULT);
    SetTimer(w, 1, 1500, NULL);
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_KEYDOWN && m.wParam == VK_F3) {
            ShowWindow(w, SW_MINIMIZE);
        }
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
    ExitProcess(0);
}

/* What the machine says of itself, in the structures as Windows' own header lays them out. */
static int system_says(HWND w) {
    NONCLIENTMETRICSW n;
    MONITORINFOEXA m;
    DEVMODEW d;
    int good;

    n.cbSize = sizeof(n);
    m.cbSize = sizeof(m);
    SecureZeroMemory(&d, sizeof(d));
    d.dmSize = sizeof(d);
    good = SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(n), &n, 0) && n.iMenuHeight == GetSystemMetrics(SM_CYMENUSIZE) &&
           n.lfMessageFont.lfHeight && n.lfMessageFont.lfHeight == n.lfCaptionFont.lfHeight && n.lfMenuFont.lfWeight == FW_NORMAL;
    good |= (GetMonitorInfoA(MonitorFromWindow(w, MONITOR_DEFAULTTONULL), (MONITORINFO *)&m) && !lstrcmpA(m.szDevice, "\\\\.\\DISPLAY1") &&
             m.rcMonitor.right == GetSystemMetrics(SM_CXSCREEN)) << 1;
    good |= (EnumDisplaySettingsW(NULL, ENUM_CURRENT_SETTINGS, &d) && (int)d.dmPelsWidth == GetSystemMetrics(SM_CXSCREEN) && d.dmBitsPerPel == 32 &&
             (int)d.dmPelsHeight == GetSystemMetrics(SM_CYSCREEN) && d.dmDisplayFrequency == 60 && d.dmSize == sizeof(d)) << 2;
    good |= (SetPropA(w, "Giano", (HANDLE)7) && RemovePropW(w, L"giano") == (HANDLE)7 && !GetPropA(w, "Giano")) << 3;
    return good;
}

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    int n = lstrlenA(g_typed);

    switch (msg) {
    case WM_PAINT:
        paint(w);
        if (!g_shown++) {
            SetTimer(w, 1, 1500, NULL);       /* the compositor shows it a moment later */
        }
        return 0;
    case WM_TIMER:
        if (wp == 3) {                        /* the list is open: which row is the mouse over? */
            row(GetDlgItem(w, 7));
            return 0;
        }
        KillTimer(w, wp);
        if (wp == 2) {
            say("WIN_ASKS\n", 0, 0);
            return 0;
        }
        say("WIN_SHOWN %d by %d\n", GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
        say("WIN_SYSTEM %d\n", system_says(w), 0);
        say("WIN_FONT %d\n", g_font, 0);
        say("WIN_WAITS %d\n", waits_say(w), 0);
        return 0;
    case WM_SIZE:
        say("WIN_SIZE %d by %d\n", LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_ACTIVATE:
        say("WIN_ACTIVE %d\n", LOWORD(wp) != 0, 0);
        if (!LOWORD(wp)) {
            g_had = GetFocus();               /* as a program does that has more than one control */
            return DefWindowProcA(w, msg, wp, lp);
        }
        DefWindowProcA(w, msg, wp, lp);
        if (IsWindow(g_had)) {
            SetFocus(g_had);
        }
        return 0;
    case WM_CHAR:
        if (wp >= ' ' && n < (int)sizeof(g_typed) - 1) {
            g_typed[n] = (char)wp;
            InvalidateRect(w, NULL, FALSE);
            say("WIN_CHAR %c\n", (int)wp, 0);
        }
        return 0;
    case WM_CONTEXTMENU:
        context(w, (short)LOWORD(lp), (short)HIWORD(lp));
        return 0;
    case WM_MENUSELECT:
        say("WIN_MARK %d\n", LOWORD(wp), 0);
        return 0;
    case WM_COMMAND:
        if (!lp) {                            /* a menu's, or a key's */
            say("WIN_MENU %d %d\n", LOWORD(wp), HIWORD(wp));
            if (LOWORD(wp) == 13) {
                second();
            }
            return 0;
        }
        if (LOWORD(wp) == 6 && HIWORD(wp) == EN_CHANGE) {
            char s[20];

            n = GetWindowTextA((HWND)lp, s, sizeof(s));
            say("WIN_EDIT %d %c\n", n, n ? s[n - 1] : '-');
        }
        if (LOWORD(wp) == 7) {
            combo((HWND)lp, HIWORD(wp));
        }
        return 0;
    case WM_LBUTTONDOWN:
        say("WIN_DOWN %d,%d\n", (short)LOWORD(lp), (short)HIWORD(lp));
        return 0;
    case WM_CLOSE:
        say("WIN_CLOSE\n", 0, 0);
        SetTimer(w, 2, 1500, NULL);           /* the box is on the screen by then */
        n = MessageBoxA(w, "Close this window?", "Giano asks", MB_YESNO | MB_ICONQUESTION);
        KillTimer(w, 2);
        say("WIN_ANSWER %d\n", n, 0);
        if (n == IDYES) {
            DestroyWindow(w);
        }
        return 0;
    case WM_DESTROY:
        PostQuitMessage(7);
        return 0;
    default:
        return DefWindowProcA(w, msg, wp, lp);
    }
}

/* A cross of our own for the button: the compositor is given a picture, where the other
 * windows' pointers are shapes it has. */
static HCURSOR cross(HINSTANCE inst) {
    BYTE and_[32], xor_[32];

    for (int i = 0; i < 32; i++) {
        const int row = i / 2;
        const BYTE line = (BYTE)(row == 7 || row == 8 ? 0xFF : i & 1 ? 0x80 : 0x01);

        and_[i] = (BYTE)~line;
        xor_[i] = 0;
    }
    return CreateCursor(inst, 7, 7, 16, 16, and_, xor_);
}

void desk_start(void) {
    WNDCLASSA c;
    RECT r = {0, 0, 640, 480};
    ACCEL all[2] = {{FVIRTKEY | FCONTROL, 'O', 11}, {FVIRTKEY | FCONTROL, 'N', 13}};
    HACCEL keys = CreateAcceleratorTableA(all, 2);
    HWND w, c_box;
    MSG m;
    const char *line = GetCommandLineA();

    if (lstrlenA(line) > 6 && !lstrcmpA(line + lstrlenA(line) - 6, " paste")) {
        desk_second();
    }
    SecureZeroMemory(&c, sizeof(c));
    c.hInstance = GetModuleHandleA(NULL);
    c.hCursor = cross(c.hInstance);
    c.hIcon = LoadIconA(NULL, (LPCSTR)IDI_APPLICATION);
    c.lpfnWndProc = button;
    c.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    c.lpszClassName = "GianoButton";
    RegisterClassA(&c);
    c.hCursor = LoadCursorA(NULL, (LPCSTR)IDC_ARROW);
    c.lpfnWndProc = proc;
    c.hbrBackground = NULL;
    c.lpszClassName = "GianoDesk";
    if (!c.hCursor || !c.hIcon || !RegisterClassA(&c)) {
        ExitProcess(1);
    }
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, TRUE);
    w = CreateWindowExA(0, "GianoDesk", "Giano Win", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                        r.right - r.left, r.bottom - r.top, NULL, bar(), c.hInstance, NULL);
    CreateWindowExA(0, "GianoButton", "", WS_CHILD | WS_VISIBLE, 220, 200, 200, 80, w, (HMENU)5, c.hInstance, NULL);
    CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", "", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 220, 290, 200, 24, w, (HMENU)6, c.hInstance, NULL);
    c_box = CreateWindowExA(0, "COMBOBOX", "", WS_CHILD | WS_VISIBLE | WS_VSCROLL | CBS_DROPDOWNLIST, 220, 320, 200, 120, w, (HMENU)7, c.hInstance, NULL);
    SendMessageA(c_box, CB_ADDSTRING, 0, (LPARAM)"The first row");
    SendMessageA(c_box, CB_ADDSTRING, 0, (LPARAM)"The second row");
    SendMessageA(c_box, CB_ADDSTRING, 0, (LPARAM)"The third row");
    ShowWindow(w, SW_SHOWDEFAULT);
    UpdateWindow(w);
    while (GetMessageA(&m, NULL, 0, 0) > 0) {
        if (m.message == WM_KEYDOWN && m.wParam == VK_F2) {
            SetFocus(c_box);
        }
        if (!TranslateAcceleratorA(w, keys, &m)) {
            TranslateMessage(&m);
            DispatchMessageA(&m);
        }
    }
    ExitProcess((UINT)m.wParam);
}
