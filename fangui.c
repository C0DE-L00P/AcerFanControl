/* fangui: tiny GUI for max/automatic fan control with a temperature rule. */
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <string.h>

#define IOCTL_READ  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_WRITE CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)

static HANDLE dev;

static int fail(const char *what)
{
    fprintf(stderr, "%s failed (Windows error %lu)\n", what, GetLastError());
    return 0;
}

static int ec_read(BYTE port, BYTE *value)
{
    BYTE in[8] = { port };
    DWORD n = 0;
    if (!DeviceIoControl(dev, IOCTL_READ, in, sizeof in, value, 1, &n, NULL) || n != 1)
        return fail("Port read");
    return 1;
}

static int ec_write(BYTE port, BYTE value)
{
    BYTE in[8] = { port, 0, 0, 0, value };
    DWORD n = 0;
    if (!DeviceIoControl(dev, IOCTL_WRITE, in, sizeof in, NULL, 0, &n, NULL))
        return fail("Port write");
    return 1;
}

/* Wait up to about 1 second for the controller's status bits to clear. */
static int ec_wait(BYTE mask)
{
    ULONGLONG end = GetTickCount64() + 1000;
    BYTE status;
    do {
        if (!ec_read(0x6C, &status)) return 0;
        if (!(status & mask)) return 1;
        Sleep(1);
    } while (GetTickCount64() < end);
    fprintf(stderr, "Timed out waiting for the controller (status 0x%02X)\n", status);
    return 0;
}

/* Read the data port, wait until the controller can accept input, send a command. */
static int ec_command(BYTE command)
{
    BYTE ignored;
    return ec_read(0x68, &ignored) && ec_wait(0x02) && ec_write(0x6C, command);
}

static int set_fan(BYTE value)
{
    int ok;
    if (!ec_wait(0x80)) return 0;
    ok = ec_command(0x59) && ec_wait(0x02) && ec_write(0x68, value);
    /* Always try to close the sequence, even if a step above failed. */
    if (!ec_command(0xFF)) ok = 0;
    return ok;
}

#include <pdh.h>
#include <pdhmsg.h>
#include <stdlib.h>
#include <wchar.h>
#include <dwmapi.h>
#include <shellapi.h>

enum { ID_MAX = 101, ID_RESET, ID_RULE, ID_TRAY, ID_BOOT, ID_OPEN, ID_EXIT };
#define WM_TRAYICON (WM_APP + 1)
#define WM_SHOWME   (WM_APP + 2)
enum { MODE_AUTO, MODE_MAX, MODE_RULE };

static HWND hMain, hOn, hOff, hHold;
static HFONT font, bold, big;
static HBRUSH bgBrush, editBrush;
static NOTIFYICONDATAW nid;
static int dpi = 96, keepTray, bootOn, temp = -1, lastFailed;
static UINT taskbarMsg;
static wchar_t exe[MAX_PATH];
static PDH_HQUERY query;
static PDH_HCOUNTER counter;
static int mode = MODE_AUTO, fanMax = 0, onC, offC, holdS;
static ULONGLONG maxSince, lastSent;
static wchar_t ini[MAX_PATH];

/* Hottest Windows thermal zone in Celsius, or -1 if unavailable. */
static int read_temp(void)
{
    DWORD size = 0, count = 0, i;
    int best = -1;
    PDH_FMT_COUNTERVALUE_ITEM_W *items;
    if (!query || PdhCollectQueryData(query) != ERROR_SUCCESS) return -1;
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_LONG, &size, &count, NULL) != (PDH_STATUS)PDH_MORE_DATA) return -1;
    items = malloc(size);
    if (!items) return -1;
    if (PdhGetFormattedCounterArrayW(counter, PDH_FMT_LONG, &size, &count, items) == ERROR_SUCCESS)
        for (i = 0; i < count; i++) {
            int c = (int)items[i].FmtValue.longValue - 273;
            if (c > 0 && c < 130 && c > best) best = c;
        }
    free(items);
    return best;
}


#define S(v) MulDiv((v), dpi, 96)
#define BG     RGB(24, 24, 27)
#define PANEL  RGB(39, 39, 42)
#define INK   RGB(244, 244, 245)
#define MUTED  RGB(161, 161, 170)
#define ACCENT RGB(59, 130, 246)
#define HOT    RGB(249, 115, 22)

static void save(const wchar_t *key, int value)
{
    wchar_t s[16];
    swprintf(s, 16, L"%d", value);
    WritePrivateProfileStringW(L"rule", key, s, ini);
}

static int load(const wchar_t *key, int def) { return (int)GetPrivateProfileIntW(L"rule", key, def, ini); }

static void refresh(void)
{
    swprintf(nid.szTip, 128, L"Fan Control: %d\x00B0" L"C, fan %ls", temp, fanMax ? L"MAX" : L"auto");
    if (temp < 0) swprintf(nid.szTip, 128, L"Fan Control: fan %ls", fanMax ? L"MAX" : L"auto");
    Shell_NotifyIconW(NIM_MODIFY, &nid);
    {
        RECT card = { S(20), S(20), S(441), S(145) };
        InvalidateRect(hMain, &card, FALSE);
    }
}

static void set_wanted(int max)
{
    int ok = set_fan(max ? 0x77 : 0x76);
    if (ok) {
        if (max && !fanMax) maxSince = GetTickCount64();
        fanMax = max;
    }
    lastSent = GetTickCount64();
    lastFailed = !ok;
    refresh();
}

static void set_mode(int m)
{
    mode = m;
    save(L"active", m == MODE_RULE);
}

static void tick(void)
{
    temp = read_temp();
    if (mode == MODE_RULE) {
        /* If the temperature cannot be read, stay at maximum to be safe. */
        if (temp < 0 || temp >= onC) {
            if (!fanMax) set_wanted(1);
        } else if (fanMax && temp <= offC && GetTickCount64() - maxSince >= (ULONGLONG)holdS * 1000) {
            set_wanted(0);
        }
    }
    /* Repeat the maximum command in case sleep or firmware cleared it. */
    if (fanMax && GetTickCount64() - lastSent >= 30000) set_wanted(1);
    refresh();
}

static int number(HWND box)
{
    wchar_t s[16];
    GetWindowTextW(box, s, 16);
    return _wtoi(s);
}

static int valid(int on, int off, int hold)
{
    return on >= 40 && on <= 95 && off >= 30 && off < on && hold >= 0 && hold <= 3600;
}

static void start_rule(HWND w)
{
    int on = number(hOn), off = number(hOff), hold = number(hHold);
    if (!valid(on, off, hold)) {
        MessageBoxW(w, L"Use: max at 40-95, auto below 30 or more (lower than max at), hold 0-3600 seconds.",
                    L"Check the numbers", MB_ICONWARNING);
        return;
    }
    if (read_temp() < 0) {
        MessageBoxW(w, L"Windows gives no temperature right now, so the rule cannot run.",
                    L"No temperature", MB_ICONWARNING);
        return;
    }
    onC = on; offC = off; holdS = hold;
    save(L"on", on); save(L"off", off); save(L"hold", hold);
    set_mode(MODE_RULE);
    tick();
}

/* Run a PowerShell command hidden; returns 1 if it exits with code 0. */
static int powershell(const wchar_t *script)
{
    wchar_t cmd[2048], sys[MAX_PATH];
    STARTUPINFOW si = {0};
    PROCESS_INFORMATION pi;
    DWORD code = 1;
    si.cb = sizeof si;
    GetSystemDirectoryW(sys, MAX_PATH);
    swprintf(cmd, 2048, L"\"%ls\\WindowsPowerShell\\v1.0\\powershell.exe\" -NoProfile -NonInteractive -Command \"%ls\"", sys, script);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) return 0;
    if (WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

static int boot_exists(void)
{
    return powershell(L"if (Get-ScheduledTask -TaskName FanControlGUI -ErrorAction SilentlyContinue) { exit 0 } exit 1");
}

/* A scheduled task is used because the program needs admin rights at logon.
   Battery settings are set so a laptop on battery still starts and keeps it. */
static int set_boot(int enable)
{
    wchar_t script[1500], path[2 * MAX_PATH];
    size_t i, n = 0;
    if (!enable)
        return powershell(L"Unregister-ScheduledTask -TaskName FanControlGUI -Confirm:$false -ErrorAction Stop");
    for (i = 0; exe[i]; i++) {          /* double single quotes for PowerShell */
        path[n++] = exe[i];
        if (exe[i] == L'\'') path[n++] = L'\'';
    }
    path[n] = 0;
    swprintf(script, 1500,
        L"$ErrorActionPreference='Stop';"
        L"$u=[Security.Principal.WindowsIdentity]::GetCurrent().Name;"
        L"$a=New-ScheduledTaskAction -Execute '%ls' -Argument '/tray';"
        L"$t=New-ScheduledTaskTrigger -AtLogOn -User $u;"
        L"$p=New-ScheduledTaskPrincipal -UserId $u -LogonType Interactive -RunLevel Highest;"
        L"$s=New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit 0;"
        L"Register-ScheduledTask -TaskName FanControlGUI -Action $a -Trigger $t -Principal $p -Settings $s -Force | Out-Null",
        path);
    return powershell(script);
}

static HWND add(HWND w, const wchar_t *cls, const wchar_t *text, DWORD style, int x, int y, int cx, int cy, int id)
{
    HWND c = CreateWindowW(cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(cx), S(cy), w, (HMENU)(INT_PTR)id, NULL, NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
    return c;
}

static HWND field(HWND w, const wchar_t *key, int def, int y)
{
    wchar_t s[16];
    swprintf(s, 16, L"%d", load(key, def));
    return add(w, L"EDIT", s, WS_TABSTOP | ES_NUMBER | ES_CENTER, 328, y + 3, 80, 28, 0);
}

static void box(HDC dc, int x, int y, int cx, int cy, int radius, COLORREF color)
{
    HBRUSH b = CreateSolidBrush(color);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, GetStockObject(NULL_PEN));
    RoundRect(dc, x, y, x + cx + 1, y + cy + 1, radius, radius);
    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(b);
}

static void label(HDC dc, HFONT f, COLORREF color, const wchar_t *s, int x, int y, int cx, int cy, UINT align)
{
    RECT r = { S(x), S(y), S(x + cx), S(y + cy) };
    SelectObject(dc, f);
    SetTextColor(dc, color);
    DrawTextW(dc, s, -1, &r, align | DT_VCENTER | DT_SINGLELINE);
}

static void paint(HWND w)
{
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(w, &ps);
    wchar_t s[96];
    int i;
    static const wchar_t *names[] = { L"Max fan at (\x00B0" L"C)", L"Back to auto below (\x00B0" L"C)", L"Keep max at least (sec)" };
    SetBkMode(dc, TRANSPARENT);

    box(dc, S(20), S(20), S(420), S(124), S(16), PANEL);
    if (temp < 0) wcscpy(s, L"--"); else swprintf(s, 96, L"%d\x00B0" L"C", temp);
    label(dc, big, temp >= 0 && temp >= load(L"on", 75) ? HOT : INK, s, 20, 28, 420, 70, DT_CENTER);
    swprintf(s, 96, L"%ls  \x2022  Fan %ls%ls",
             mode == MODE_MAX ? L"Manual" : mode == MODE_RULE ? L"Temperature rule" : L"Automatic",
             fanMax ? L"MAX" : L"auto", lastFailed ? L"  (command FAILED)" : L"");
    label(dc, bold, lastFailed || fanMax ? HOT : MUTED, s, 20, 102, 420, 30, DT_CENTER);

    for (i = 0; i < 3; i++) {
        label(dc, font, INK, names[i], 32, 164 + i * 46, 280, 34, DT_LEFT);
        box(dc, S(320), S(164 + i * 46), S(96), S(34), S(10), PANEL);
    }
    EndPaint(w, &ps);
}

static void draw_button(const DRAWITEMSTRUCT *d)
{
    HDC dc = d->hDC;
    int w = d->rcItem.right, h = d->rcItem.bottom, id = (int)d->CtlID;
    int down = (d->itemState & ODS_SELECTED) != 0, focus = (d->itemState & ODS_FOCUS) != 0;
    wchar_t s[64];
    RECT r = d->rcItem;
    GetWindowTextW(d->hwndItem, s, 64);
    FillRect(dc, &d->rcItem, bgBrush);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, INK);
    SelectObject(dc, bold);
    if (id == ID_TRAY || id == ID_BOOT) {       /* on/off switch */
        int on = id == ID_TRAY ? keepTray : bootOn;
        int sw = S(52), sh = S(28), sx = w - sw - S(2), sy = (h - sh) / 2, knob = sh - S(8);
        SelectObject(dc, font);
        if (focus) SetTextColor(dc, ACCENT);
        DrawTextW(dc, s, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        box(dc, sx, sy, sw, sh, sh, on ? ACCENT : RGB(82, 82, 91));
        box(dc, on ? sx + sw - knob - S(4) : sx + S(4), sy + S(4), knob, knob, knob, INK);
    } else {
        COLORREF c = id == ID_RULE ? (down ? RGB(37, 99, 235) : ACCENT)
                   : id == ID_MAX ? (down ? RGB(194, 65, 12) : RGB(234, 88, 12))
                   : (down ? RGB(82, 82, 91) : RGB(63, 63, 70));
        if (focus) { box(dc, 0, 0, w - 1, h - 1, S(12), INK); box(dc, S(2), S(2), w - S(4) - 1, h - S(4) - 1, S(10), c); }
        else box(dc, 0, 0, w - 1, h - 1, S(12), c);
        DrawTextW(dc, s, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

static void show_window(HWND w)
{
    ShowWindow(w, SW_SHOWNORMAL);
    SetForegroundWindow(w);
}

static void tray_menu(HWND w)
{
    POINT p;
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, ID_OPEN, L"Open");
    AppendMenuW(m, MF_STRING, ID_MAX, L"Max now");
    AppendMenuW(m, MF_STRING, ID_RESET, L"Reset (auto)");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");
    GetCursorPos(&p);
    SetForegroundWindow(w);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, w, NULL);
    DestroyMenu(m);
}

static LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (taskbarMsg && msg == taskbarMsg) { Shell_NotifyIconW(NIM_ADD, &nid); return 0; }
    switch (msg) {
    case WM_CREATE:
        hMain = w;
        nid.cbSize = sizeof nid;
        nid.hWnd = w;
        nid.uID = 1;
        nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        nid.uCallbackMessage = WM_TRAYICON;
        nid.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
        wcscpy(nid.szTip, L"Fan Control");
        Shell_NotifyIconW(NIM_ADD, &nid);
        hOn   = field(w, L"on", 75, 164);
        hOff  = field(w, L"off", 65, 210);
        hHold = field(w, L"hold", 30, 256);
        add(w, L"BUTTON", L"Start rule", WS_TABSTOP | BS_OWNERDRAW, 20, 312, 132, 46, ID_RULE);
        add(w, L"BUTTON", L"Max now", WS_TABSTOP | BS_OWNERDRAW, 164, 312, 132, 46, ID_MAX);
        add(w, L"BUTTON", L"Reset (auto)", WS_TABSTOP | BS_OWNERDRAW, 308, 312, 132, 46, ID_RESET);
        add(w, L"BUTTON", L"Keep running in tray when closed", WS_TABSTOP | BS_OWNERDRAW, 32, 376, 398, 36, ID_TRAY);
        add(w, L"BUTTON", L"Start with Windows", WS_TABSTOP | BS_OWNERDRAW, 32, 420, 398, 36, ID_BOOT);
        /* resume a rule that was running last time */
        onC = load(L"on", 75); offC = load(L"off", 65); holdS = load(L"hold", 30);
        if (load(L"active", 0) && valid(onC, offC, holdS)) mode = MODE_RULE;
        tick();
        SetTimer(w, 1, 2000, NULL);
        return 0;
    case WM_TIMER:
        tick();
        return 0;
    case WM_PAINT:
        paint(w);
        return 0;
    case WM_DRAWITEM:
        draw_button((const DRAWITEMSTRUCT *)lp);
        return TRUE;
    case WM_CTLCOLOREDIT:
        SetTextColor((HDC)wp, INK);
        SetBkColor((HDC)wp, PANEL);
        return (LRESULT)editBrush;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_RULE:  start_rule(w); break;
        case ID_MAX:   set_mode(MODE_MAX);  set_wanted(1); break;
        case ID_RESET: set_mode(MODE_AUTO); set_wanted(0); break;
        case ID_TRAY:
            keepTray = !keepTray;
            save(L"tray", keepTray);
            InvalidateRect((HWND)lp, NULL, FALSE);
            break;
        case ID_BOOT:
            if (set_boot(!bootOn)) bootOn = !bootOn;
            else MessageBoxW(w, L"Could not change the startup task.", L"Fan Control", MB_ICONERROR);
            InvalidateRect((HWND)lp, NULL, FALSE);
            break;
        case ID_OPEN:  show_window(w); break;
        case ID_EXIT:  DestroyWindow(w); break;
        }
        return 0;
    case WM_TRAYICON:
        if (lp == WM_LBUTTONUP) show_window(w);
        if (lp == WM_RBUTTONUP) tray_menu(w);
        return 0;
    case WM_SHOWME:
        show_window(w);
        return 0;
    case WM_CLOSE:
        if (keepTray) ShowWindow(w, SW_HIDE); else DestroyWindow(w);
        return 0;
    case WM_ENDSESSION:
        if (wp) set_fan(0x76);
        return 0;
    case WM_DESTROY:
        set_fan(0x76); /* always hand control back on exit */
        Shell_NotifyIconW(NIM_DELETE, &nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

static HFONT make_font(int px, int weight)
{
    return CreateFontW(-S(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

int WINAPI wWinMain(HINSTANCE h, HINSTANCE prev, PWSTR cmd, int show)
{
    WNDCLASSW wc = {0};
    MSG m;
    HWND w;
    HDC screen;
    RECT r;
    BOOL dark = TRUE;
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN, len;
    wchar_t *dot;
    int startHidden = wcsstr(cmd, L"/tray") != NULL;
    (void)prev;

    CreateMutexW(NULL, TRUE, L"Global\\fangui");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(L"fangui", NULL);
        if (other) PostMessageW(other, WM_SHOWME, 0, 0);
        return 0;
    }
#ifndef PREVIEW
    dev = CreateFileA("\\\\.\\LPCFilter", GENERIC_READ | GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (dev == INVALID_HANDLE_VALUE) {
        MessageBoxW(NULL, L"Cannot open the LPCFilter driver.", L"Fan Control", MB_ICONERROR);
        return 1;
    }
#endif
    len = GetModuleFileNameW(NULL, exe, MAX_PATH);
    if (!len || len >= MAX_PATH) return 1;
    wcscpy(ini, exe);
    dot = wcsrchr(ini, L'.');
    if (dot && dot + 4 < ini + MAX_PATH) wcscpy(dot, L".ini");

    if (PdhOpenQueryW(NULL, 0, &query) != ERROR_SUCCESS ||
        PdhAddEnglishCounterW(query, L"\\Thermal Zone Information(*)\\Temperature", 0, &counter) != ERROR_SUCCESS)
        query = NULL;

    SetProcessDPIAware();
    screen = GetDC(NULL);
    dpi = GetDeviceCaps(screen, LOGPIXELSY);
    ReleaseDC(NULL, screen);
    font = make_font(19, FW_NORMAL);
    bold = make_font(19, FW_SEMIBOLD);
    big  = make_font(60, FW_SEMIBOLD);
    bgBrush = CreateSolidBrush(BG);
    editBrush = CreateSolidBrush(PANEL);
    keepTray = load(L"tray", 1);
    bootOn = boot_exists();
    taskbarMsg = RegisterWindowMessageW(L"TaskbarCreated");

    wc.lpfnWndProc = proc;
    wc.hInstance = h;
    wc.lpszClassName = L"fangui";
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(NULL, (LPCWSTR)IDI_APPLICATION);
    wc.hbrBackground = bgBrush;
    RegisterClassW(&wc);
    SetRect(&r, 0, 0, S(460), S(476));
    AdjustWindowRect(&r, style, FALSE);
    w = CreateWindowW(L"fangui", L"Fan Control", style, CW_USEDEFAULT, CW_USEDEFAULT,
                      r.right - r.left, r.bottom - r.top, NULL, NULL, h, NULL);
    ChangeWindowMessageFilterEx(w, taskbarMsg, MSGFLT_ALLOW, NULL);
    DwmSetWindowAttribute(w, 20 /* dark title bar */, &dark, sizeof dark);
    if (!startHidden) ShowWindow(w, show);
    while (GetMessageW(&m, NULL, 0, 0) > 0)
        if (!IsDialogMessageW(w, &m)) { TranslateMessage(&m); DispatchMessageW(&m); }
    CloseHandle(dev);
    return 0;
}
