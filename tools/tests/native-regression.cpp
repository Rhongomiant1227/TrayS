// Exercise the current implementation with isolated windows and simulated
// mouse input. No TrayS startup, Explorer interaction, or driver loading.
#include "framework.h"
#include "TrayS.h"
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <vector>

static POINT reviewCursor{};
static UINT reviewWindowDpi = 0;
static HWND reviewShellTray = NULL;
static int reviewShellLookupCount = 0;
static UINT ReviewGetDpiForWindow(HWND)
{
    return reviewWindowDpi;
}
static HWND WINAPI ReviewFindWindow(LPCWSTR className, LPCWSTR title)
{
    if (className && wcscmp(className, L"Shell_TrayWnd") == 0 && reviewShellTray)
    {
        ++reviewShellLookupCount;
        return reviewShellTray;
    }
    return FindWindowW(className, title);
}


static HWND reviewPositionWindow = NULL;
static POINT reviewLastPosition{};
static BOOL reviewPositionObserved = FALSE;
static BOOL reviewRouteTaskbarPaintMessages = FALSE;
static SHORT WINAPI ReviewGetKeyState(int key)
{
    return key == VK_CONTROL || key == VK_LBUTTON ? (SHORT)0x8000 : 0;
}
static BOOL WINAPI ReviewGetCursorPos(LPPOINT point)
{
    *point = reviewCursor;
    return TRUE;
}
static BOOL WINAPI ReviewSetWindowPos(HWND window, HWND after, int x, int y, int width, int height, UINT flags)
{
    // Keep test windows hidden even when the product asks to show its overlay.
    if (window == reviewPositionWindow)
    {
        reviewLastPosition = { x, y };
        reviewPositionObserved = !(flags & SWP_NOMOVE);
    }
    return SetWindowPos(window, after, x, y, width, height, flags & ~SWP_SHOWWINDOW);
}

// Two simulated displays, with real HWNDs for the overlay and app geometry.
// The two app windows stay physically hidden and never steal desktop focus.
static const HMONITOR reviewLeftDisplay = reinterpret_cast<HMONITOR>(static_cast<UINT_PTR>(1));
static const HMONITOR reviewRightDisplay = reinterpret_cast<HMONITOR>(static_cast<UINT_PTR>(2));
static HWND reviewFullscreenApp = NULL;
static HWND reviewWindowedApp = NULL;
static HWND reviewForeground = NULL;
static BOOL reviewFullscreenAppVisible = TRUE;
static DWORD reviewFullscreenAppCloaked = 0;
static BOOL reviewDisplaySimulationEnabled = FALSE;

static HRESULT WINAPI ReviewDwmGetWindowAttribute(HWND window, DWORD attribute, PVOID data, DWORD size)
{
    if (window != reviewFullscreenApp || attribute != DWMWA_CLOAKED || size != sizeof(DWORD))
        return E_INVALIDARG;
    *static_cast<DWORD*>(data) = reviewFullscreenAppCloaked;
    return S_OK;
}

static HWND WINAPI ReviewGetForegroundWindow()
{
    // Every test owns its foreground state, including the default NULL state.
    // Falling back to the desktop makes layout tests depend on the user's app.
    return reviewForeground;
}

static HMONITOR WINAPI ReviewMonitorFromWindow(HWND window, DWORD flags)
{
    RECT bounds{};
    if ((reviewWindowedApp || reviewDisplaySimulationEnabled) && GetWindowRect(window, &bounds))
        return bounds.left < 0 ? reviewLeftDisplay : reviewRightDisplay;
    return MonitorFromWindow(window, flags);
}

static HMONITOR WINAPI ReviewMonitorFromPoint(POINT point, DWORD flags)
{
    if (reviewDisplaySimulationEnabled)
        return point.x < 0 ? reviewLeftDisplay : reviewRightDisplay;
    return MonitorFromPoint(point, flags);
}

static BOOL WINAPI ReviewGetMonitorInfoW(HMONITOR display, LPMONITORINFO info)
{
    if ((reviewWindowedApp || reviewDisplaySimulationEnabled) && (display == reviewLeftDisplay || display == reviewRightDisplay))
    {
        const LONG left = display == reviewLeftDisplay ? -1600 : 0;
        info->rcMonitor = { left, -400, left + 1600, 500 };
        info->rcWork = info->rcMonitor;
        info->rcWork.bottom -= 40;
        return TRUE;
    }
    return GetMonitorInfoW(display, info);
}

static BOOL WINAPI ReviewIsWindowVisible(HWND window)
{
    if (window && window == reviewFullscreenApp)
        return reviewFullscreenAppVisible;
    if (window && window == reviewWindowedApp)
        return TRUE;
    return IsWindowVisible(window);
}

static DWORD WINAPI ReviewGetWindowThreadProcessId(HWND window, LPDWORD processId)
{
    DWORD threadId = GetWindowThreadProcessId(window, processId);
    if (threadId && processId && (window == reviewFullscreenApp || window == reviewWindowedApp))
        *processId = GetCurrentProcessId() + 1;
    return threadId;
}

#define GetKeyState ReviewGetKeyState
#define pGetDpiForWindow ReviewGetDpiForWindow
#undef FindWindow
#define FindWindow ReviewFindWindow
#define GetCursorPos ReviewGetCursorPos
#define SetWindowPos ReviewSetWindowPos
#define GetForegroundWindow ReviewGetForegroundWindow
#define MonitorFromWindow ReviewMonitorFromWindow
#define MonitorFromPoint ReviewMonitorFromPoint
#define GetMonitorInfoW ReviewGetMonitorInfoW
#define IsWindowVisible ReviewIsWindowVisible
#define GetWindowThreadProcessId ReviewGetWindowThreadProcessId
#include "TrayS.cpp"
#undef GetKeyState
#undef pGetDpiForWindow
#undef FindWindow
#undef GetCursorPos
#undef SetWindowPos
#undef GetForegroundWindow
#undef MonitorFromWindow
#undef MonitorFromPoint
#undef GetMonitorInfoW
#undef IsWindowVisible
#undef GetWindowThreadProcessId

static void Check(bool condition, const char* message)
{
    if (!condition)
        throw std::runtime_error(message);
}

static LRESULT CALLBACK ReviewWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
	if (reviewRouteTaskbarPaintMessages && window == hTaskBar &&
		(message == WM_PAINT || message == WM_ERASEBKGND))
		return (LRESULT)TaskBarProc(window, message, wParam, lParam);
    if (window == hTaskBar && (message == WM_CAPTURECHANGED || message == WM_CANCELMODE || message == WM_DESTROY))
        TaskBarProc(window, message, wParam, lParam);
    return DefWindowProcW(window, message, wParam, lParam);
}

static HWND MakeWindow(DWORD style, HWND parent = NULL, int id = 0)
{
    HWND window = CreateWindowExW(0, L"TraySRegression", L"", style, 0, 0, 100, 40,
        parent, (HMENU)(INT_PTR)id, hInst, NULL);
    Check(window != NULL, "Cannot create isolated test window");
    return window;
}

static void SetupLayout(bool vertical, bool composition = false, bool fullscreen = false)
{
    TraySave.bMonitor = FALSE;
    TraySave.bMonitorFloat = FALSE;
    TraySave.bMonitorTopmost = FALSE;
    TraySave.bSecond = FALSE;
    TraySave.bNear = FALSE;
    TraySave.bMonitorLeft = TRUE;
    bFullScreen = fullscreen;
    g_borderlessFullscreenWindow = NULL;
    g_appBarFullscreenRoot = NULL;
    g_appBarFullscreenMonitor = NULL;
    reviewForeground = NULL;
    hWin11UI = composition ? hTray : NULL;
    MoveWindow(hTray, -1600, -400, vertical ? 40 : 1600, vertical ? 900 : 40, FALSE);
    // Child visibility requires a visible parent, without changing desktop focus.
    ShowWindow(hTray, SW_SHOWNA);
    MoveWindow(hTaskWnd, vertical ? 0 : 12, vertical ? 20 : 0,
        vertical ? 40 : 1200, vertical ? 750 : 40, FALSE);
    MoveWindow(hTaskListWnd, 0, 0, 600, 40, FALSE);
    mWidth = 180;
    mHeight = 100;
    wHeight = 14;
    otleft = ottop = otwidth = otheight = -99999;
    reviewPositionWindow = NULL;
    reviewPositionObserved = FALSE;
}

static void TestForegroundIsolation()
{
    struct RestoreForeground
    {
        HWND previous;
        ~RestoreForeground() { reviewForeground = previous; }
    } restore{ reviewForeground };
    reviewForeground = NULL;
    Check(ReviewGetForegroundWindow() == NULL,
        "Default foreground fixture leaked the real desktop foreground window");
    reviewForeground = hTray;
    Check(ReviewGetForegroundWindow() == hTray,
        "Foreground fixture ignored an explicitly selected window");
    reviewForeground = NULL;
    Check(ReviewGetForegroundWindow() == NULL,
        "Clearing the foreground fixture restored the real desktop foreground");
}

static void CheckRect(int x, int y, int width, int height)
{
    RECT rect{};
    Check(GetWindowRect(hTaskBar, &rect) != FALSE, "Monitor rectangle is unavailable");
    if (rect.left != x || rect.top != y || rect.right - rect.left != width || rect.bottom - rect.top != height)
    {
        std::printf("  rectangle: %ld,%ld %ldx%ld; expected %d,%d %dx%d\n",
            rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, x, y, width, height);
        RECT trayBounds{}; GetWindowRect(hTray, &trayBounds);
        std::printf("  parent=%p style=%08lx exStyle=%08lx hTray=%p[%ld,%ld,%ld,%ld] hTaskWnd=%p topmost=%d float=%d\n",
            GetParent(hTaskBar), (DWORD)GetWindowLongPtr(hTaskBar, GWL_STYLE),
            (DWORD)GetWindowLongPtr(hTaskBar, GWL_EXSTYLE), hTray, trayBounds.left, trayBounds.top, trayBounds.right, trayBounds.bottom, hTaskWnd,
            TraySave.bMonitorTopmost, TraySave.bMonitorFloat);
        Check(false, "Taskbar position/size is incorrect");
    }
}

static void TestArgbResources()
{
    const int width = 128, height = 48;
    std::vector<BYTE> pixels(width * height * 4);
    HDC source = CreateCompatibleDC(NULL);
    Check(source != NULL, "Cannot create font DC");
    RECT textRect{ 0, 0, width, height };
    BeginArgbTextRender(pixels.data(), width, height, width * 4);
    Check(g_argbTextSurface.active != FALSE, "ARGB rendering did not begin");
    Check(TryDrawShadowTextArgb(source, L"TrayS 温度", -1, &textRect, DT_LEFT, RGB(0, 0, 0), TRUE) != FALSE,
        "ARGB text did not render");
    bool haveAlpha = false;
    for (size_t index = 3; index < pixels.size(); index += 4)
        haveAlpha = haveAlpha || pixels[index] != 0;
    Check(haveAlpha, "ARGB text has no visible alpha pixels");
    EndArgbTextRender();
    const DWORD before = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    for (int iteration = 0; iteration < 2000; ++iteration)
    {
        BeginArgbTextRender(pixels.data(), width, height, width * 4);
        Check(g_argbTextSurface.active != FALSE, "Repeated ARGB allocation failed");
        TryDrawShadowTextArgb(source, L"TrayS", -1, &textRect, DT_LEFT, RGB(0, 0, 0), FALSE);
        EndArgbTextRender();
    }
    const DWORD after = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    std::printf("  GDI objects before=%lu after=%lu, 2000 render cycles\n", before, after);
    Check(after <= before, "ARGB rendering leaked GDI objects");
    BeginArgbTextRender(pixels.data(), 0, height, 0);
    Check(!g_argbTextSurface.active, "Invalid ARGB dimensions remained active");
    ZeroMemory(pixels.data(), pixels.size());
    RECT firstText{ 1, 1, width / 2, height / 2 };
    RECT secondText{ width / 2, height / 2, width - 1, height - 1 };
    SetTextColor(source, RGB(240, 120, 60));
    BeginArgbTextRender(pixels.data(), width, height, width * 4);
    Check(TryDrawShadowTextArgb(source, L"FIRST", -1, &firstText, DT_LEFT, RGB(0, 0, 0), FALSE),
        "First repeated ARGB text pass failed");
    Check(TryDrawShadowTextArgb(source, L"SECOND", -1, &secondText, DT_LEFT, RGB(0, 0, 0), FALSE),
        "Second repeated ARGB text pass failed");
    GdiFlush();
    bool firstHasColor = false, secondHasColor = false;
    for (int y = 0; y < height; ++y)
    {
        for (int x = 0; x < width; ++x)
        {
            const BYTE* pixel = pixels.data() + (static_cast<size_t>(y) * width + x) * 4;
            if (pixel[3] == 0 || pixel[2] < pixel[1] || pixel[1] < pixel[0])
                continue;
            if (x < width / 2 && y < height / 2)
                firstHasColor = true;
            if (x >= width / 2 && y >= height / 2)
                secondHasColor = true;
        }
    }
    Check(firstHasColor && secondHasColor, "Repeated ARGB text passes did not produce fresh colored glyphs");
    EndArgbTextRender();
    DeleteDC(source);
}

static void TestTaskbarPaintRendersOneFramePerInvalidation()
{
	const BOOL savedTraffic = TraySave.bMonitorTraffic;
	const BOOL savedUsage = TraySave.bMonitorUsage;
	const BOOL savedTemperature = TraySave.bMonitorTemperature;
	const BOOL savedDisk = TraySave.bMonitorDisk;
	const BOOL savedTime = TraySave.bMonitorTime;
	const BOOL savedPrice = TraySave.bMonitorPrice;
	const BOOL savedFuse = TraySave.bMonitorFuse;
	const BOOL savedFloat = TraySave.bMonitorFloat;
	const BOOL savedTrayStyle = TraySave.bTrayStyle;
	const HWND savedWin11Ui = hWin11UI;
	const BOOL savedRoutePaint = reviewRouteTaskbarPaintMessages;
	const LONG savedRasterCount = InterlockedCompareExchange(&gTaskBarRasterCount, 0, 0);
	struct RestorePaintState
	{
		BOOL traffic, usage, temperature, disk, time, price, fuse, floating, trayStyle;
		HWND win11Ui;
		BOOL routePaint;
		LONG rasterCount;
		~RestorePaintState()
		{
			TraySave.bMonitorTraffic = traffic;
			TraySave.bMonitorUsage = usage;
			TraySave.bMonitorTemperature = temperature;
			TraySave.bMonitorDisk = disk;
			TraySave.bMonitorTime = time;
			TraySave.bMonitorPrice = price;
			TraySave.bMonitorFuse = fuse;
			TraySave.bMonitorFloat = floating;
			TraySave.bTrayStyle = trayStyle;
			hWin11UI = win11Ui;
			reviewRouteTaskbarPaintMessages = routePaint;
			InterlockedExchange(&gTaskBarRasterCount, rasterCount);
			gTaskBarPaintBeginActive = FALSE;
			gTaskBarRasterizedDuringPaintBegin = FALSE;
		}
	} restore{ savedTraffic, savedUsage, savedTemperature, savedDisk, savedTime, savedPrice,
		savedFuse, savedFloat, savedTrayStyle, savedWin11Ui, savedRoutePaint, savedRasterCount };
	TraySave.bMonitorTraffic = TraySave.bMonitorUsage = TraySave.bMonitorTemperature = FALSE;
	TraySave.bMonitorDisk = TraySave.bMonitorTime = TraySave.bMonitorPrice = FALSE;
	TraySave.bMonitorFuse = TraySave.bMonitorFloat = FALSE;
	TraySave.bTrayStyle = TRUE;
	hWin11UI = NULL;
	reviewRouteTaskbarPaintMessages = TRUE;
	MoveWindow(hTaskBar, 0, 0, 180, 28, FALSE);

	LONG before = InterlockedCompareExchange(&gTaskBarRasterCount, 0, 0);
	InvalidateRect(hTaskBar, NULL, TRUE);
	TaskBarProc(hTaskBar, WM_PAINT, 0, 0);
	Check(InterlockedCompareExchange(&gTaskBarRasterCount, 0, 0) == before + 1,
		"An erase-enabled invalidation rendered the taskbar frame more than once or not at all");

	before = InterlockedCompareExchange(&gTaskBarRasterCount, 0, 0);
	InvalidateRect(hTaskBar, NULL, FALSE);
	TaskBarProc(hTaskBar, WM_PAINT, 0, 0);
	Check(InterlockedCompareExchange(&gTaskBarRasterCount, 0, 0) == before + 1,
		"A no-erase invalidation did not use the single-render fallback");
}

static void TestConfiguration()
{
    SetMonitorOffset(9999, -9999);
    Check(GetMonitorOffsetX() == 4096 && GetMonitorOffsetY() == -4096, "Offset limits are not enforced");
    SetMonitorOffset(-1523, 2048);
    TraySave.iUnit = MAKELONG(1, 1);
    WriteReg();
    Check(LOWORD(TraySave.iUnit) == 1 && HIWORD(TraySave.iUnit) == 1, "Saving lost the bits/bytes setting");
    SetMonitorOffset(0, 0);
    TraySave.iUnit = 0;
    ReadReg();
    Check(GetMonitorOffsetX() == -1523 && GetMonitorOffsetY() == 2048, "Signed offsets did not survive a config round trip");
    Check(LOWORD(TraySave.iUnit) == 1 && HIWORD(TraySave.iUnit) == 1, "Packed unit setting did not survive a config round trip");
    TraySave.iUnit = MAKELONG(65535, 65535);
    NormalizeTraySave();
    Check(TraySave.iUnit == 2, "Invalid unit settings were not normalized");
}

static void StartDrag(int x, int y)
{
    SetupLayout(false);
    SetMonitorOffset(x, y);
    reviewCursor = { -1450, -380 };
    TaskBarProc(hTaskBar, WM_LBUTTONDOWN, MK_CONTROL | MK_LBUTTON, 0);
    Check(gMonitorCalibrating && GetCapture() == hTaskBar, "Ctrl drag did not acquire capture");
}

static void TestDrag()
{
    StartDrag(125, -75);
    TaskBarProc(hTaskBar, WM_MOUSEMOVE, MK_LBUTTON, 0);
    Check(GetMonitorOffsetX() == 125 && GetMonitorOffsetY() == -75, "Ctrl drag jumped without mouse movement");
    reviewCursor.x += 37;
    reviewCursor.y -= 12;
    TaskBarProc(hTaskBar, WM_MOUSEMOVE, MK_LBUTTON, 0);
    Check(GetMonitorOffsetX() == 162 && GetMonitorOffsetY() == -87, "Ctrl drag did not follow the cursor delta");
    TaskBarProc(hTaskBar, WM_LBUTTONUP, 0, 0);
    Check(!gMonitorCalibrating && GetCapture() != hTaskBar, "Button-up left calibration active");
    SetMonitorOffset(0, 0);
    ReadReg();
    Check(GetMonitorOffsetX() == 162 && GetMonitorOffsetY() == -87, "Completed drag was not saved");
}

static void TestCaptureLoss()
{
    StartDrag(42, -61);
    ReleaseCapture();
    Check(!gMonitorCalibrating, "Losing capture left calibration active");
    StartDrag(56, 78);
    TaskBarProc(hTaskBar, WM_CANCELMODE, 0, 0);
    Check(!gMonitorCalibrating && GetCapture() != hTaskBar, "Cancel mode left calibration/capture active");
}

static void TestSliders()
{
    SetupLayout(false);
    hSetting = MakeWindow(WS_POPUP);
    HWND sliderX = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD, 0, 0, 100, 20,
        hSetting, (HMENU)IDC_SLIDER_OFFSET_X, hInst, NULL);
    HWND sliderY = CreateWindowExW(0, TRACKBAR_CLASSW, L"", WS_CHILD, 0, 20, 100, 20,
        hSetting, (HMENU)IDC_SLIDER_OFFSET_Y, hInst, NULL);
    Check(sliderX && sliderY, "Cannot create calibration sliders");
    // Use a clipped/stale control to ensure editing one axis never reads the
    // other axis back from a control that cannot represent its saved value.
    SendMessageW(sliderX, TBM_SETRANGE, TRUE, MAKELPARAM(-300, 300));
    SendMessageW(sliderY, TBM_SETRANGE, TRUE, MAKELPARAM(-300, 300));
    SetMonitorOffset(20, -1900);
    UpdateMonitorOffsetControls(hSetting);
    SendMessageW(sliderX, TBM_SETPOS, TRUE, 150);
    SettingProc(hSetting, WM_HSCROLL, TB_THUMBPOSITION, (LPARAM)sliderX);
    Check(GetMonitorOffsetX() == 150 && GetMonitorOffsetY() == -1900, "X slider changed Y calibration");
    SetMonitorOffset(-1600, 35);
    UpdateMonitorOffsetControls(hSetting);
    SendMessageW(sliderY, TBM_SETPOS, TRUE, 100);
    SettingProc(hSetting, WM_HSCROLL, TB_THUMBPOSITION, (LPARAM)sliderY);
    Check(GetMonitorOffsetX() == -1600 && GetMonitorOffsetY() == 100, "Y slider changed X calibration");
    KillTimer(hSetting, 3);
    DestroyWindow(hSetting);
    hSetting = NULL;
}

static void TestLegacyLayout()
{
    SetupLayout(false);
    SetMonitorOffset(7, 13);
    AdjustWindowPos();
    CheckRect(-1579, -381, 180, 28);
    SetupLayout(true);
    AdjustWindowPos();
    CheckRect(-1592, -365, 38, 100);
    SetMonitorOffset(23, 13);
    AdjustWindowPos();
    CheckRect(-1576, -365, 38, 100);
}

static void TestDpiChangeKeepsMonitorVisible()
{
	SetupLayout(false, false);
	TraySave.bMonitor = TRUE;
	SetMonitorOffset(0, 0);
	hMain = MakeWindow(WS_POPUP);
	AdjustWindowPos();
	Check(IsWindowVisible(hTaskBar), "Monitor overlay was not visible before DPI transition");
	HWND overlayBeforeDpiChange = hTaskBar;
	reviewWindowDpi = 144;
	const INT_PTR handled = MainProc(hMain, WM_DPICHANGED, MAKEWPARAM(144, 144), 0);
	Check(handled == TRUE, "DPI change was not handled by the main window");
	Check(hTaskBar == overlayBeforeDpiChange && IsWindow(hTaskBar),
		"DPI change destroyed the monitor overlay instead of repositioning it");
	Check(IsWindowVisible(hTaskBar), "Monitor overlay stayed hidden after a DPI transition");
	Check(iDPI == 144, "Monitor layout did not adopt the new display DPI");
	DestroyWindow(hMain);
	hMain = NULL;
	reviewWindowDpi = 0;
	TraySave.bMonitor = FALSE;
}

static void TestMissingTaskbarDescendantsKeepOverlayOnDisplay()
{
	SetupLayout(false, false);
	TraySave.bMonitor = TRUE;
	SetMonitorOffset(0, 0);
	AdjustWindowPos();
	Check(IsWindowVisible(hTaskBar), "Monitor overlay was not visible before taskbar rebuild");
	DestroyWindow(hTaskWnd);
	hTaskWnd = NULL;
	hTaskListWnd = NULL;
	MoveWindow(hTray, -1200, -300, 1200, 40, FALSE);
	AdjustWindowPos();
	Check(IsWindowVisible(hTaskBar), "Missing task-list handles hid the monitor overlay");
	CheckRect(-1200, -294, 180, 28);
	MoveWindow(hTray, -1200, -300, 40, 900, FALSE);
	AdjustWindowPos();
	Check(IsWindowVisible(hTaskBar), "Vertical taskbar rebuild hid the monitor overlay");
	CheckRect(-1199, -298, 38, 100);
	hTaskWnd = MakeWindow(WS_CHILD, hTray);
	hTaskListWnd = MakeWindow(WS_CHILD, hTaskWnd);
	TraySave.bMonitor = FALSE;
}

static void TestDisplayChangeRebindsShellTaskbar()
{
	SetupLayout(false, false);
	TraySave.bMonitor = TRUE;
	SetMonitorOffset(0, 0);
	hMain = MakeWindow(WS_POPUP);
	AdjustWindowPos();
	HWND oldTray = hTray;
	HWND replacementTray = MakeWindow(WS_POPUP);
	MoveWindow(replacementTray, -1400, -250, 1400, 40, FALSE);
	ShowWindow(replacementTray, SW_SHOWNA);
	reviewShellTray = replacementTray;
	reviewShellLookupCount = 0;
	hTaskWnd = NULL;
	hTaskListWnd = NULL;
	const INT_PTR handled = MainProc(hMain, WM_DISPLAYCHANGE, 0, 0);
	Check(handled == TRUE, "Display change was not handled by the main window");
	Check(reviewShellLookupCount > 0, "Display change did not attempt shell taskbar rediscovery");
	Check(hTray == replacementTray, "Display change did not rediscover the replacement taskbar");
	Check(IsWindowVisible(hTaskBar), "Monitor overlay stayed hidden after taskbar rediscovery");
	RECT recoveredRect{};
	Check(GetWindowRect(hTaskBar, &recoveredRect), "Recovered monitor rectangle is unavailable");
	Check(recoveredRect.left == -1400 && recoveredRect.top >= -250 &&
		recoveredRect.right > recoveredRect.left && recoveredRect.bottom > recoveredRect.top,
		"Recovered monitor overlay was not positioned on the replacement taskbar");
	reviewShellTray = NULL;
	hTaskBar = NULL;
	DestroyWindow(oldTray);
	DestroyWindow(replacementTray);
	hTray = MakeWindow(WS_POPUP);
	hTaskWnd = MakeWindow(WS_CHILD, hTray);
	hTaskListWnd = MakeWindow(WS_CHILD, hTaskWnd);
	hTaskBar = MakeWindow(WS_CHILD, hTray);
	ShowWindow(hTray, SW_SHOWNA);
	hMain = NULL;
	TraySave.bMonitor = FALSE;
}

static void TestVerticalTaskbarUsesVerticalSpacing()
{
	const RECT taskbar{ -1600, -370, -1560, 400 };
	const RECT tray{ -1600, -400, -1560, 500 };
	Check(GetTaskbarListInset(taskbar, tray, TRUE, 0, TRUE) == 100,
		"Vertical taskbar icon spacing was calculated from horizontal coordinates");
	Check(GetTaskbarListInset(taskbar, tray, FALSE, 0, TRUE) == 0,
		"Horizontal taskbar spacing unexpectedly used the vertical extent");
}

static void TestMonitorResizesWhenContentChanges()
{
	SetupLayout(false, TRUE);
	TraySave.bMonitor = TRUE;
	AdjustWindowPos();
	RECT initial{};
	Check(GetWindowRect(hTaskBar, &initial) != FALSE && initial.right - initial.left == 180 && initial.bottom - initial.top == 28,
		"Initial horizontal taskbar overlay size was incorrect");
	mWidth = 260;
	wHeight = 19;
	AdjustWindowPos();
	RECT resized{};
	Check(GetWindowRect(hTaskBar, &resized) != FALSE &&
		resized.right - resized.left == 260 && resized.bottom - resized.top == 38,
		"A horizontal taskbar overlay did not resize when width/height changed without moving");
	SetupLayout(true, TRUE);
	TraySave.bMonitor = TRUE;
	AdjustWindowPos();
	Check(GetWindowRect(hTaskBar, &initial) != FALSE && initial.right - initial.left == 38 && initial.bottom - initial.top == 100,
		"Initial vertical taskbar overlay size was incorrect");
	mHeight = 170;
	AdjustWindowPos();
	Check(GetWindowRect(hTaskBar, &resized) != FALSE &&
		resized.right - resized.left == 38 && resized.bottom - resized.top == 170,
		"A vertical taskbar overlay did not resize when its module height changed");
}

static void TestSetWHReservesPriceExtremes()
{
	const BOOL savedPrice = TraySave.bMonitorPrice;
	const BOOL savedTraffic = TraySave.bMonitorTraffic;
	const BOOL savedUsage = TraySave.bMonitorUsage;
	const BOOL savedTemperature = TraySave.bMonitorTemperature;
	const BOOL savedDisk = TraySave.bMonitorDisk;
	const BOOL savedTime = TraySave.bMonitorTime;
	const BOOL savedTwoFour = TraySave.bTwoFour;
	const int savedSimple = TraySave.iMonitorSimple;
	const int savedFontSize = TraySave.TraybarFontSize;
	const LOGFONT savedFont = TraySave.TraybarFont;
	TraySave.bMonitorPrice = TRUE;
	TraySave.bMonitorTraffic = TraySave.bMonitorUsage = FALSE;
	TraySave.bMonitorTemperature = TraySave.bMonitorDisk = TraySave.bMonitorTime = FALSE;
	TraySave.bTwoFour = FALSE;
	TraySave.iMonitorSimple = 0;
	TraySave.TraybarFontSize = -14;
	hMain = hTray;
	SetWH();
	HDC dc = GetDC(hMain);
	Check(dc != NULL && hFont != NULL, "Price layout measurement did not create a font");
	HFONT oldFont = (HFONT)SelectObject(dc, hFont);
	SIZE size{};
	Check(GetTextExtentPoint32W(dc, L"99999.99 100000%", 16, &size) != FALSE,
		"Could not measure the longest rendered price line");
	Check(wPrice >= size.cx, "Price column is too narrow for long prices or percentage changes");
	SelectObject(dc, oldFont);
	ReleaseDC(hMain, dc);
	TraySave.bMonitorPrice = savedPrice;
	TraySave.bMonitorTraffic = savedTraffic;
	TraySave.bMonitorUsage = savedUsage;
	TraySave.bMonitorTemperature = savedTemperature;
	TraySave.bMonitorDisk = savedDisk;
	TraySave.bMonitorTime = savedTime;
	TraySave.bTwoFour = savedTwoFour;
	TraySave.iMonitorSimple = savedSimple;
	TraySave.TraybarFontSize = savedFontSize;
	TraySave.TraybarFont = savedFont;
	SetWH();
}

static void TestFloatingWindowKeepsSavedMonitor()
{
    const BOOL previousSimulation = reviewDisplaySimulationEnabled;
    struct ResetDisplayFixture
    {
        BOOL previousSimulation;
        ~ResetDisplayFixture()
        {
            reviewDisplaySimulationEnabled = previousSimulation;
            TraySave.bMonitorFloat = FALSE;
            TraySave.bMonitorTopmost = FALSE;
            bFullScreen = FALSE;
            g_borderlessFullscreenWindow = NULL;
            g_appBarFullscreenRoot = NULL;
            g_appBarFullscreenMonitor = NULL;
            hWin11UI = NULL;
            reviewWindowedApp = NULL;
            reviewForeground = NULL;
            reviewPositionWindow = NULL;
            reviewPositionObserved = FALSE;
            MoveWindow(hTray, -1600, -400, 1600, 40, FALSE);
        }
    } reset{ previousSimulation };
    reviewDisplaySimulationEnabled = TRUE;
    SetupLayout(false);
    MoveWindow(hTray, 0, 0, 1600, 40, FALSE);
    TraySave.bMonitor = TRUE;
    TraySave.bMonitorFloat = TRUE;
    TraySave.bMonitorFloatVRow = FALSE;
    TraySave.dMonitorPoint = { -1500, -300 };
    MoveWindow(hTaskBar, 0, 0, 100, 40, FALSE);
    reviewWindowedApp = hTray;
    reviewForeground = hTray;
    reviewPositionWindow = hTaskBar;
    reviewPositionObserved = FALSE;
    AdjustWindowPos();
    RECT bounds{};
    Check(GetWindowRect(hTaskBar, &bounds) != FALSE, "Floating window rectangle is unavailable");
    Check(reviewPositionObserved && reviewLastPosition.x == -1500 && reviewLastPosition.y == -300,
        "A saved floating position on the secondary display jumped to the primary display");
    Check(TraySave.dMonitorPoint.x == -1500 && TraySave.dMonitorPoint.y == -300,
        "Clamping a floating window changed a valid saved position on the secondary display");
}

static void TestPopupLayout()
{
    SetupLayout(true, true);
    SetMonitorOffset(17, -19);
    AdjustWindowPos();
    CheckRect(-1582, -397, 38, 100);
    SetupLayout(true, false, true);
    ShowWindow(hTaskBar, SW_SHOWNOACTIVATE);
    AdjustWindowPos();
    Check(!IsWindowVisible(hTaskBar),
        "Fullscreen monitor overlay remained visible when topmost was disabled");
	TraySave.bMonitorFloat = TRUE;
	ShowWindow(hTaskBar, SW_SHOWNOACTIVATE);
	AdjustWindowPos();
	Check(!IsWindowVisible(hTaskBar),
		"Fullscreen monitor overlay remained visible for a floating custom-position layout");
	TraySave.bMonitorFloat = FALSE;
	TraySave.bMonitorTopmost = TRUE;
	ShowWindow(hTaskBar, SW_SHOWNOACTIVATE);
	AdjustWindowPos();
	Check(IsWindowVisible(hTaskBar),
		"Topmost preference did not keep the monitor visible during fullscreen");
	Check((GetWindowLongPtr(hTaskBar, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0,
		"Topmost preference did not promote the monitor window to the topmost band");
	TraySave.bMonitorTopmost = FALSE;
    bFullScreen = FALSE;
    g_borderlessFullscreenWindow = NULL;
    TraySave.bMonitor = TRUE;
    ShowWindow(hTray, SW_SHOWNOACTIVATE);
    hMain = hTray;
    AdjustWindowPos();
    Check(IsWindowVisible(hTaskBar), "Monitor overlay remained hidden after fullscreen ended");
    CheckRect(-1582, -397, 38, 100);
	TraySave.bMonitorTopmost = TRUE;
	AdjustWindowPos();
	Check((GetWindowLongPtr(hTaskBar, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0,
		"Topmost preference did not promote the monitor window outside fullscreen");
	CheckRect(-1582, -397, 38, 100);
	TraySave.bMonitorTopmost = FALSE;
	AdjustWindowPos();
	Check(GetParent(hTaskBar) == hTray,
		"Disabling topmost did not restore the monitor to the taskbar window");
	CheckRect(-1582, -397, 38, 100);
}

static void TestFullscreenWindowBounds()
{
	const RECT monitor{ -1920, 0, 0, 1080 };
	const RECT exactMatch{ -1920, 0, 0, 1080 };
	const RECT toleratedEdges{ -1918, 2, -2, 1078 };
	const RECT maximizedWorkArea{ -1920, 0, 0, 1040 };
	const RECT partialWindow{ -1500, 100, -200, 900 };
	Check(IsWindowRectCoveringMonitor(exactMatch, monitor),
		"A window covering the complete monitor was not recognized as fullscreen");
	Check(IsWindowRectCoveringMonitor(toleratedEdges, monitor),
		"Fullscreen bounds rejected normal two-pixel edge rounding");
	Check(!IsWindowRectCoveringMonitor(maximizedWorkArea, monitor),
		"A maximized work-area window was mistaken for fullscreen");
	Check(!IsWindowRectCoveringMonitor(partialWindow, monitor),
		"A partial-monitor window was mistaken for fullscreen");
}

static void TestStaleAppBarFullscreenRecovery()
{
	HWND tracked = reinterpret_cast<HWND>(static_cast<UINT_PTR>(1));
	HWND other = reinterpret_cast<HWND>(static_cast<UINT_PTR>(2));
	HMONITOR monitor = reinterpret_cast<HMONITOR>(static_cast<UINT_PTR>(3));
	HMONITOR otherMonitor = reinterpret_cast<HMONITOR>(static_cast<UINT_PTR>(4));
	Check(ShouldClearStaleAppBarFullscreen(TRUE, FALSE, tracked, monitor, other,
		monitor, monitor, FALSE),
		"A lost AppBar exit was not cleared after focus moved to another window");
	Check(ShouldClearStaleAppBarFullscreen(TRUE, FALSE, tracked, monitor, tracked,
		monitor, monitor, TRUE),
		"A windowed foreground transition did not clear stale AppBar state");
	Check(ShouldClearStaleAppBarFullscreen(TRUE, FALSE, tracked, otherMonitor, tracked,
		otherMonitor, monitor, FALSE),
		"Fullscreen state from another monitor was allowed to hide this overlay");
	Check(!ShouldClearStaleAppBarFullscreen(TRUE, TRUE, tracked, monitor, other,
		monitor, monitor, FALSE),
		"A current borderless fullscreen window was cleared as stale");
	Check(!ShouldClearStaleAppBarFullscreen(TRUE, FALSE, tracked, monitor, tracked,
		monitor, monitor, FALSE),
		"The notified fullscreen owner was cleared while it remained foreground");
}

static void TestCrossMonitorFullscreen()
{
    SetupLayout(false, true);
    TraySave.bMonitor = TRUE;
    AdjustWindowPos();
    Check(IsWindowVisible(hTaskBar), "Overlay was not initially visible");

    struct ResetFixture
    {
        pfnDwmGetWindowAttribute savedDwmGetWindowAttribute;

        ~ResetFixture()
        {
            DestroyWindow(reviewFullscreenApp);
            DestroyWindow(reviewWindowedApp);
            reviewFullscreenApp = reviewWindowedApp = reviewForeground = NULL;
            reviewFullscreenAppVisible = TRUE;
            reviewFullscreenAppCloaked = 0;
            pDwmGetWindowAttribute = savedDwmGetWindowAttribute;
            bFullScreen = FALSE;
            g_borderlessFullscreenWindow = NULL;
            g_appBarFullscreenRoot = NULL;
            g_appBarFullscreenMonitor = NULL;
            TraySave.bMonitorTopmost = FALSE;
        }
    } reset{ pDwmGetWindowAttribute };
    pDwmGetWindowAttribute = ReviewDwmGetWindowAttribute;
    reviewFullscreenApp = MakeWindow(WS_POPUP);
    reviewWindowedApp = MakeWindow(WS_OVERLAPPEDWINDOW);
    MoveWindow(reviewFullscreenApp, -1600, -400, 1600, 900, FALSE);
    MoveWindow(reviewWindowedApp, 100, -200, 600, 400, FALSE);

    reviewForeground = reviewFullscreenApp;
    AdjustWindowPos();
    Check(!IsWindowVisible(hTaskBar), "Fullscreen on the overlay display did not hide it");
    reviewForeground = reviewWindowedApp;
    AdjustWindowPos();
    Check(!IsWindowVisible(hTaskBar),
        "Focusing the other display showed the overlay over the original fullscreen app");

    reviewForeground = NULL;
    MainProc(hMain, MSG_APPBAR_MSGID, ABN_FULLSCREENAPP, FALSE);
    Check(!IsWindowVisible(hTaskBar), "A shell exit notification without foreground lost the fullscreen window");
    reviewForeground = reviewWindowedApp;
    AdjustWindowPos();
    Check(!IsWindowVisible(hTaskBar), "The still-fullscreen window was lost after the focus gap");
    TraySave.bMonitorTopmost = TRUE;
    AdjustWindowPos();
    Check(IsWindowVisible(hTaskBar), "Explicit topmost stopped working with focus on the other display");
    TraySave.bMonitorTopmost = FALSE;
    AdjustWindowPos();
    Check(!IsWindowVisible(hTaskBar), "Disabling topmost did not hide the overlay again");

    MoveWindow(reviewFullscreenApp, -1400, -300, 1000, 500, FALSE);
    AdjustWindowPos();
    Check(IsWindowVisible(hTaskBar), "Leaving fullscreen while unfocused did not restore the overlay");

    MoveWindow(reviewFullscreenApp, -1600, -400, 1600, 900, FALSE);
    reviewForeground = reviewFullscreenApp;
    MainProc(hMain, MSG_APPBAR_MSGID, ABN_FULLSCREENAPP, TRUE);
    Check(!IsWindowVisible(hTaskBar), "A fullscreen entry notification did not hide the overlay");
    reviewForeground = reviewWindowedApp;
    AdjustWindowPos();
    Check(!IsWindowVisible(hTaskBar), "Cross-display focus dropped fullscreen before the timer had observed it");
    reviewFullscreenAppVisible = FALSE;
    AdjustWindowPos();
    Check(IsWindowVisible(hTaskBar), "Hiding the unfocused fullscreen window did not restore the overlay");

    reviewFullscreenAppVisible = TRUE;
    reviewForeground = reviewFullscreenApp;
    AdjustWindowPos();
    reviewForeground = reviewWindowedApp;
    reviewFullscreenAppCloaked = DWM_CLOAKED_SHELL;
    AdjustWindowPos();
    Check(IsWindowVisible(hTaskBar), "A cloaked window on an inactive desktop kept the overlay hidden");

    reviewFullscreenAppCloaked = 0;
    reviewForeground = reviewFullscreenApp;
    AdjustWindowPos();
    MoveWindow(reviewWindowedApp, -1400, -300, 1000, 500, FALSE);
    reviewForeground = reviewWindowedApp;
    AdjustWindowPos();
    Check(IsWindowVisible(hTaskBar), "Alt-Tab on the same display kept a stale fullscreen hide");

    MoveWindow(reviewFullscreenApp, 0, -400, 1600, 900, FALSE);
    reviewForeground = reviewFullscreenApp;
    MainProc(hMain, MSG_APPBAR_MSGID, ABN_FULLSCREENAPP, TRUE);
    Check(IsWindowVisible(hTaskBar), "Fullscreen on the other display hid this overlay");
}

static float reviewCpuTemperature = 55.125f;
static int reviewAcpiSamples = 0;

static void ReviewGetTemperature(float* cpu, float* gpu, float* mainboard,
    float* disk, int diskIndex, float* package)
{
    if (cpu) *cpu = reviewCpuTemperature;
    if (package) *package = reviewCpuTemperature;
    if (gpu) *gpu = -1.0f;
    if (mainboard) *mainboard = -1.0f;
    if (disk) *disk = -1.0f;
}

static ULONG WINAPI ReviewCollectThermalData(PDH_HQUERY)
{
    ++reviewAcpiSamples;
    return ERROR_SUCCESS;
}

static ULONG WINAPI ReviewReadThermalCounter(PDH_HCOUNTER, DWORD, LPDWORD type,
    PPDH_FMT_COUNTERVALUE value)
{
    *type = 0;
    value->CStatus = PDH_CSTATUS_VALID_DATA;
    value->doubleValue = 303.15; // 30 C, deliberately different from the CPU.
    return ERROR_SUCCESS;
}

static void TestCpuTemperatureSources()
{
    // Inject both providers so this regression never opens hardware devices.
    // A real broker mapping may be present on the host running the harness;
    // mark this fixture as broker mode so GetCpuTemp exercises only the
    // injected managed/ACPI providers.
    BOOL previousBrokerMode = g_runningCpuSensorBroker;
    g_runningCpuSensorBroker = TRUE;
    TraySave.szDisk = L'\0';
    thermalProbeAttempted = TRUE;
    hThermalQuery = reinterpret_cast<HQUERY>(1);
    hThermalCounters[0] = reinterpret_cast<HCOUNTER>(1);
    thermalCounterCount = 1;
    thermalCounterUsesHighPrecision = FALSE;
    ThermalPdhCollectQueryData = ReviewCollectThermalData;
    ThermalPdhGetFormattedCounterValue = ReviewReadThermalCounter;
    hOHMA = reinterpret_cast<HMODULE>(1);
    GetTemperature = ReviewGetTemperature;
    reviewAcpiSamples = 0;
    reviewCpuTemperature = 55.125f;
    DWORD secondaryTemperature = 0;
    DWORD hddTemperature = 0;
    Check(GetCpuTemp(1, &secondaryTemperature, &hddTemperature) == 55,
        "CPU package sensor lost priority to the ACPI thermal zone");
    Check(HasFreshLocalCpuHardwareSample(), "A successful local CPU hardware sample was not recorded");
    Check(secondaryTemperature == 55 && hddTemperature == 0,
        "LHM secondary/disk readings were not returned to the caller");
    Check(reviewAcpiSamples == 0, "A usable CPU package unnecessarily sampled ACPI");
    reviewCpuTemperature = std::numeric_limits<float>::quiet_NaN();
    Check(GetCpuTemp(1) == 30, "Invalid hardware reading did not fall back to ACPI");
    Check(!HasFreshLocalCpuHardwareSample(), "A loaded DLL with an invalid CPU sample was reported as hardware-read");
    reviewCpuTemperature = std::numeric_limits<float>::infinity();
    Check(GetCpuTemp(1) == 30, "Infinite hardware reading did not fall back to ACPI");
    reviewCpuTemperature = -1.0f;
    Check(GetCpuTemp(1) == 30, "Missing hardware reading did not fall back to ACPI");
	Check(GetCpuTemp(1, NULL, NULL, FALSE) == 0,
		"Broker hardware-only path published an ACPI fallback as CPU temperature");
    hOHMA = NULL;
    GetTemperature = NULL;
	g_runningCpuSensorBroker = TRUE;
    Check(GetCpuTemp(1) == 30, "ACPI-only temperature became unavailable");
	Check(GetCpuTemp(1, NULL, NULL, FALSE) == 0,
		"Broker hardware-only path used ACPI when the managed monitor was unavailable");
    hThermalQuery = NULL;
    hThermalCounters[0] = NULL;
    thermalCounterCount = 0;
    ThermalPdhCollectQueryData = NULL;
    ThermalPdhGetFormattedCounterValue = NULL;
    Check(GetCpuTemp(1) == 0, "Missing providers produced a fake CPU temperature");

    hSetting = MakeWindow(WS_POPUP);
    MakeWindow(WS_CHILD, hSetting, IDC_LABEL_CPU_TEMPERATURE_STATUS);
    MakeWindow(WS_CHILD, hSetting, IDC_BUTTON_CPU_TEMPERATURE_ENABLE);
    TraySave.bMonitorTemperature = TRUE;
    g_pawnIoProbeError = ERROR_ACCESS_DENIED;
    wchar_t status[128]{};
    // A developer machine may already have the protected broker installed;
    // in that case hardware status is the correct guidance and the one-time
    // authorization text is intentionally not shown.
    BOOL brokerInstalledForFixture = IsCpuSensorBrokerTaskInstalled();
    DWORD brokerFixtureTemperature = 0;
    DWORD brokerFixtureError = ERROR_SUCCESS;
    // A broker from another architecture can expose the same per-user mapping
    // while this harness is running (the mapping layout is architecture-neutral).
    // Treat a fresh mapping sample as an already-available hardware path too;
    // otherwise the fixture would incorrectly demand the first-use guidance
    // while the status dialog is correctly showing the live broker reading.
    BOOL brokerSampleForFixture = TryReadCpuSensorBrokerState(
        &brokerFixtureTemperature, &brokerFixtureError);
    UpdateCpuTemperatureStatus(hSetting);
    GetDlgItemTextW(hSetting, IDC_LABEL_CPU_TEMPERATURE_STATUS, status, 128);
    if (!brokerInstalledForFixture && !brokerSampleForFixture)
        Check(wcsstr(status, L"一次授权") != NULL, "PawnIO access denied has no one-time broker guidance");
    if (brokerInstalledForFixture && g_cpuSensorBrokerTaskNeedsRepair)
        Check(IsWindowEnabled(GetDlgItem(hSetting, IDC_BUTTON_CPU_TEMPERATURE_ENABLE)) != FALSE,
            "A broker with a stale battery policy cannot be repaired explicitly from settings");
    g_pawnIoProbeError = ERROR_FILE_NOT_FOUND;
    UpdateCpuTemperatureStatus(hSetting);
    GetDlgItemTextW(hSetting, IDC_LABEL_CPU_TEMPERATURE_STATUS, status, 128);
	wchar_t setupButton[64]{};
	GetDlgItemTextW(hSetting, IDC_BUTTON_CPU_TEMPERATURE_ENABLE, setupButton, ARRAYSIZE(setupButton));
	Check(wcscmp(setupButton, L"下载安装") == 0 &&
		IsWindowEnabled(GetDlgItem(hSetting, IDC_BUTTON_CPU_TEMPERATURE_ENABLE)),
		"An installed broker hides/disables the missing PawnIO download action");
    if (!brokerInstalledForFixture && !brokerSampleForFixture)
        Check(wcsstr(status, L"安装 PawnIO") != NULL, "Missing PawnIO has no installation guidance");
    TraySave.bMonitorTemperature = FALSE;
    DestroyWindow(hSetting);
    hSetting = NULL;
    g_pawnIoProbeError = ERROR_SUCCESS;
    thermalProbeAttempted = FALSE;
    g_runningCpuSensorBroker = previousBrokerMode;
}

static void TestCpuTemperatureLayoutAvailability()
{
	Check(!HasCpuTemperatureDisplayRow(FALSE, FALSE, FALSE),
		"Unavailable CPU sources unexpectedly reserve a CPU temperature row");
	Check(HasCpuTemperatureDisplayRow(FALSE, FALSE, TRUE),
		"Installed CPU sensor broker does not reserve a row for its readings");
	Check(HasCpuTemperatureDisplayRow(TRUE, FALSE, FALSE),
		"ACPI CPU temperature source does not reserve a row");
	Check(HasCpuTemperatureDisplayRow(FALSE, TRUE, FALSE),
		"Local hardware monitor does not reserve a CPU temperature row");
}

static void TestCpuSensorBrokerSampleAndStatus()
{
	Check(IsCpuSensorBrokerSampleUsable(55, ERROR_SUCCESS),
		"A successful in-range CPU hardware sample was rejected");
	Check(!IsCpuSensorBrokerSampleUsable(28, ERROR_FILE_NOT_FOUND),
		"A stale ACPI fallback was accepted as a hardware sample");
	Check(!IsCpuSensorBrokerSampleUsable(55, ERROR_ACCESS_DENIED),
		"A sample carrying a broker access error was accepted");
	Check(!IsCpuSensorBrokerSampleUsable(0, ERROR_SUCCESS),
		"A missing CPU sample was accepted as a temperature");
	Check(!IsCpuSensorBrokerSampleUsable(300, ERROR_SUCCESS),
		"An out-of-range CPU sample was accepted");
	Check(wcscmp(GetCpuSensorBrokerStatusText(TRUE, TRUE, 28,
		ERROR_FILE_NOT_FOUND, TRUE), L"CPU：后台需更新") == 0,
		"A stale broker sample took priority over the required protected-binary repair");
	Check(wcscmp(GetCpuSensorBrokerStatusText(TRUE, TRUE, 28,
		ERROR_FILE_NOT_FOUND, FALSE), L"CPU：需安装 PawnIO") == 0,
		"A current broker reporting missing PawnIO did not show the installation prerequisite");
	Check(wcscmp(GetCpuSensorBrokerStatusText(TRUE, TRUE, 55,
		ERROR_SUCCESS, FALSE), L"CPU：硬件已读") == 0,
		"A valid CPU hardware sample was not reported as read");
	Check(wcscmp(GetCpuSensorBrokerStatusText(TRUE, FALSE, 0,
		ERROR_SUCCESS, TRUE), L"CPU：后台需更新") == 0,
		"A version-mismatched broker was not identified for repair");
	Check(GetCpuSensorBrokerStatusText(FALSE, FALSE, 0, ERROR_SUCCESS, FALSE) == NULL,
		"An absent broker unexpectedly supplied broker status");
	Check(AreCpuSensorBrokerVersionsEqual(0x00010007, 0x00080000,
		0x00010007, 0x00080000), "Matching broker and tray versions were rejected");
	Check(!AreCpuSensorBrokerVersionsEqual(0x00010007, 0x00080000,
		0x00010007, 0x00060000), "An outdated protected broker was treated as current");
}

static void TestTemperatureSamplePublication()
{
	TRAYDATA sample{};
	TrayData = &sample;
	PublishTemperatureSample(76, 32, 41);
	Check(sample.iTemperature1 == 76 && sample.iTemperature2 == 32 && sample.iHddTemperature == 41,
		"Completed CPU/GPU/disk temperature sample was not published");
	PublishTemperatureSample(0, 0, 0);
	Check(sample.iTemperature1 == 76 && sample.iTemperature2 == 0 && sample.iHddTemperature == 0,
		"Transient broker restart discarded the last valid CPU sample");
	TrayData = NULL;
}

static void TestSecondaryDisplayDoesNotOverwriteGpuSample()
{
	TRAYDATA sample{};
	sample.iTemperature2 = 32;
	sample.disktime = 87;
	Check(GetSecondaryMonitorDisplayValue(&sample, FALSE) == 32,
		"GPU temperature display did not use its own sensor sample");
	Check(GetSecondaryMonitorDisplayValue(&sample, TRUE) == 87,
		"Disk activity fallback did not use the disk activity sample");
	Check(sample.iTemperature2 == 32,
		"Rendering the disk activity fallback overwrote the shared GPU temperature sample");
	Check(GetSecondaryMonitorDisplayValue(NULL, TRUE) == 0,
		"A missing display sample was not handled safely");
}

static void TestCpuSensorAuthorizationRequestConditions()
{
	Check(ShouldAutoLaunchCpuSensorBrokerSetup(TRUE, ERROR_ACCESS_DENIED, FALSE, FALSE, FALSE),
		"Enabled monitoring did not request authorization after PawnIO denied access");
	Check(!ShouldAutoLaunchCpuSensorBrokerSetup(FALSE, ERROR_ACCESS_DENIED, FALSE, FALSE, FALSE),
		"Authorization was requested while temperature monitoring is disabled");
	Check(!ShouldAutoLaunchCpuSensorBrokerSetup(TRUE, ERROR_ACCESS_DENIED, TRUE, FALSE, FALSE),
		"Authorization was requested despite an installed broker task");
	Check(!ShouldAutoLaunchCpuSensorBrokerSetup(TRUE, ERROR_ACCESS_DENIED, FALSE, TRUE, FALSE),
		"A concurrent authorization request was not suppressed");
	Check(!ShouldAutoLaunchCpuSensorBrokerSetup(TRUE, ERROR_ACCESS_DENIED, FALSE, FALSE, TRUE),
		"A declined one-time authorization was requested again automatically");
	Check(!ShouldAutoLaunchCpuSensorBrokerSetup(TRUE, ERROR_FILE_NOT_FOUND, FALSE, FALSE, FALSE),
		"Missing PawnIO incorrectly triggered an administrator prompt");
}

static void TestPawnIoSetupOfferAndLifetime()
{
	Check(ShouldOfferPawnIoSetup(TRUE, ERROR_FILE_NOT_FOUND, FALSE, FALSE),
		"Missing PawnIO did not offer the in-app installation");
	Check(ShouldOfferPawnIoSetup(TRUE, ERROR_PATH_NOT_FOUND, FALSE, FALSE),
		"A missing device path did not offer installation");
	Check(!ShouldOfferPawnIoSetup(FALSE, ERROR_FILE_NOT_FOUND, FALSE, FALSE),
		"A driver was offered while temperature monitoring was disabled");
	Check(!ShouldOfferPawnIoSetup(TRUE, ERROR_ACCESS_DENIED, FALSE, FALSE),
		"An installed driver with restricted access was treated as missing");
	Check(!ShouldOfferPawnIoSetup(TRUE, ERROR_FILE_NOT_FOUND, TRUE, FALSE),
		"An in-progress installation allowed a duplicate prompt");
	Check(!ShouldOfferPawnIoSetup(TRUE, ERROR_FILE_NOT_FOUND, FALSE, TRUE),
		"A declined/failed offer was repeated automatically");
	Check(IsPawnIoSetupArchitectureSupported(PROCESSOR_ARCHITECTURE_AMD64) &&
		!IsPawnIoSetupArchitectureSupported(PROCESSOR_ARCHITECTURE_INTEL) &&
		!IsPawnIoSetupArchitectureSupported(PROCESSOR_ARCHITECTURE_ARM64),
		"The x64 installer can be selected on an unsupported native architecture");
	g_pawnIoSetupThread = CreateEventW(NULL, TRUE, FALSE, NULL);
	g_pawnIoSetupCancelEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	Check(g_pawnIoSetupThread && g_pawnIoSetupCancelEvent, "Cannot create setup lifetime fixtures");
	ReapPawnIoSetupWorker();
	Check(g_pawnIoSetupThread && g_pawnIoSetupCancelEvent,
		"An unfinished setup lost its cancellation or worker handle");
	SetEvent(g_pawnIoSetupThread);
	ReapPawnIoSetupWorker();
	Check(!g_pawnIoSetupThread && !g_pawnIoSetupCancelEvent,
		"Finished PawnIO setup leaked its worker or cancellation handle");
}

static void TestCpuSensorAuthorizationIsSerialized()
{
	HANDLE inFlightSetup = CreateEventW(NULL, TRUE, FALSE, NULL);
	Check(inFlightSetup != NULL, "Cannot create authorization state fixture");
	g_cpuSensorBrokerSetupProcess = inFlightSetup;
	g_cpuSensorBrokerSetupInProgress = TRUE;
	Check(LaunchCpuSensorBrokerSetup(NULL), "An already-running setup was treated as a failure");
	Check(g_cpuSensorBrokerSetupProcess == inFlightSetup && g_cpuSensorBrokerSetupInProgress,
		"A second authorization request replaced the in-flight setup process");
	RefreshCpuSensorBrokerSetupState(TRUE);
	Check(g_cpuSensorBrokerSetupProcess == inFlightSetup && g_cpuSensorBrokerSetupInProgress,
		"The existing task caused an in-progress broker repair to be treated as finished");
	SetEvent(inFlightSetup);
	RefreshCpuSensorBrokerSetupState(TRUE);
	Check(!g_cpuSensorBrokerSetupProcess && !g_cpuSensorBrokerSetupInProgress,
		"Completed broker repair did not release its process handle and reset setup state");
}

int main()
{
    hInst = GetModuleHandleW(NULL);
    WNDCLASSW windowClass{};
    windowClass.hInstance = hInst;
    windowClass.lpfnWndProc = ReviewWindowProc;
    windowClass.lpszClassName = L"TraySRegression";
    Check(RegisterClassW(&windowClass) != 0, "Cannot register regression window class");
    INITCOMMONCONTROLSEX controls{ sizeof(controls), ICC_BAR_CLASSES };
    Check(InitCommonControlsEx(&controls) != FALSE, "Cannot initialize trackbars");
    hTray = MakeWindow(WS_POPUP);
    hTaskWnd = MakeWindow(WS_CHILD, hTray);
    hTaskListWnd = MakeWindow(WS_CHILD, hTaskWnd);
    hTaskBar = MakeWindow(WS_CHILD, hTray);
    int failures = 0;
    struct Test { const char* name; void (*run)(); };
    const Test tests[] = {
        { "Foreground fixtures are isolated from the desktop", TestForegroundIsolation },
        { "ARGB text and GDI lifetime", TestArgbResources },
        { "Configuration bounds and round trip", TestConfiguration },
        { "Ctrl drag cursor deltas and save", TestDrag },
        { "Calibration capture loss/cancel", TestCaptureLoss },
        { "Independent calibration sliders", TestSliders },
        { "Legacy taskbar on negative monitor origin", TestLegacyLayout },
		{ "Mixed-DPI transition preserves monitor overlay", TestDpiChangeKeepsMonitorVisible },
		{ "Taskbar child rebuild preserves monitor overlay", TestMissingTaskbarDescendantsKeepOverlayOnDisplay },
		{ "Display change rebinds replacement taskbar", TestDisplayChangeRebindsShellTaskbar },

        { "Vertical taskbar icon spacing uses top and bottom edges", TestVerticalTaskbarUsesVerticalSpacing },
        { "Taskbar overlay resizes when content dimensions change", TestMonitorResizesWhenContentChanges },
        { "Price layout reserves worst-case values", TestSetWHReservesPriceExtremes },
        { "Floating monitor restores its saved display", TestFloatingWindowKeepsSavedMonitor },
        { "Composition and fullscreen vertical offsets", TestPopupLayout },
		{ "Borderless fullscreen monitor bounds", TestFullscreenWindowBounds },
		{ "Stale AppBar fullscreen state recovery", TestStaleAppBarFullscreenRecovery },
        { "Fullscreen stays isolated across display focus changes", TestCrossMonitorFullscreen },
        { "CPU package priority, ACPI fallback and permission guidance", TestCpuTemperatureSources },
        { "CPU sensor broker keeps the temperature row visible", TestCpuTemperatureLayoutAvailability },
		{ "CPU sensor broker validates sample errors and version status", TestCpuSensorBrokerSampleAndStatus },
        { "Temperature samples publish after providers finish", TestTemperatureSamplePublication },
        { "Disk activity display preserves the GPU sample", TestSecondaryDisplayDoesNotOverwriteGpuSample },
        { "CPU sensor authorization prompt is automatic and one-time", TestCpuSensorAuthorizationRequestConditions },
		{ "PawnIO download offer, architecture and worker lifetime", TestPawnIoSetupOfferAndLifetime },
        { "CPU sensor authorization cannot spawn duplicate prompts", TestCpuSensorAuthorizationIsSerialized },
        { "Taskbar paint renders once per invalidation", TestTaskbarPaintRendersOneFramePerInvalidation }
    };
    for (const auto& test : tests)
    {
        try { test.run(); std::printf("PASS: %s\n", test.name); }
        catch (const std::exception& error) { ++failures; std::printf("FAIL: %s: %s\n", test.name, error.what()); }
        if (GetCapture()) ReleaseCapture();
        gMonitorCalibrating = FALSE;
    }
    DestroyWindow(hTaskBar);
    hTaskBar = NULL;
    DestroyWindow(hTray);
    if (IsWindow(hSetting)) DestroyWindow(hSetting);
    std::printf("Native regression: %d failed out of %zu groups\n", failures, sizeof(tests) / sizeof(tests[0]));
    return failures ? 1 : 0;
}
