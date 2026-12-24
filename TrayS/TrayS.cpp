// TrayS.cpp : 定义应用程序的入口点。
//
#ifdef _WIN64
#pragma comment(linker,"/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='amd64' publicKeyToken='6595b64144ccf1df' language='*'\"")
#else
#pragma comment(linker,"/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='x86' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif

#include "framework.h"
#include "TrayS.h"
#include "PawnIoSetup.h"
#include <intrin.h>
#include <limits.h>
#include <psapi.h>
#include <cmath>
#include <stdarg.h>
#include <wchar.h>
#include <sddl.h>
#include <string>
#include <vector>
#include <new>
#include <winver.h>
#include <taskschd.h>
#include <shellapi.h>
#pragma comment(lib, "Version.lib")
extern int otleft, ottop, otwidth, otheight;
static void ClearNetworkSnapshotUnlocked();
static void ClearProcessSnapshotUnlocked();
static BOOL TryReadCpuSensorBrokerState(DWORD* temperatureC, DWORD* lastError);
static BOOL IsCpuSensorBrokerTaskInstalled();
static BOOL StartCpuSensorBrokerTaskIfInstalled();
static void MaybeRestartCpuSensorBroker();
static BOOL LaunchCpuSensorBrokerSetup(HWND owner);
static BOOL QueryCpuSensorTaskBatteryPolicy(const std::wstring& taskName, BOOL* needsRepair);
static BOOL ConfigureCpuSensorTaskPowerSettings(const std::wstring& taskName);
static BOOL LaunchPawnIoSetup(HWND owner);
static void ReapPawnIoSetupWorker();

struct CpuSensorBrokerSharedState
{
	volatile LONG ready;
	volatile LONG temperatureC;
	volatile LONG lastError;
	volatile LONG sampleTick;
};

static LONG ReadCpuSensorStateAcquire(volatile LONG const* source)
{
	LONG value = *source;
#if defined(_MSC_VER)
	MemoryBarrier();
#else
	__sync_synchronize();
#endif
	return value;
}

static LONG ReadCpuSensorStateRelaxed(volatile LONG const* source)
{
	return *source;
}

static BOOL g_runningCpuSensorBroker = FALSE;
static BOOL g_cpuSensorBrokerSetupInProgress = FALSE;
static HANDLE g_cpuSensorBrokerSetupProcess = NULL;
static BOOL g_cpuSensorBrokerAutoPromptAttempted = FALSE;
static BOOL g_cpuSensorBrokerTaskNeedsRepair = FALSE;
// Cached by the bounded Task Scheduler probe. Once a broker task is
// installed, the unelevated tray must wait for its hardware-only mapping
// instead of silently falling back to an ACPI ambient/chassis value.
static BOOL g_cpuSensorBrokerTaskInstalled = FALSE;
static LONG g_cpuSensorBrokerTraceTick = 0;
static LONG g_cpuSensorBrokerRestartTick = 0;
static volatile LONG g_localCpuHardwareSampleTick = 0;
static volatile LONG g_pawnIoSetupPhase = PAWNIO_SETUP_IDLE;
static volatile LONG g_pawnIoSetupError = ERROR_SUCCESS;
static HANDLE g_pawnIoSetupThread = NULL;
static HANDLE g_pawnIoSetupCancelEvent = NULL;

static BOOL IsPawnIoSetupInProgress()
{
	LONG phase = InterlockedCompareExchange(&g_pawnIoSetupPhase, 0, 0);
	return phase >= PAWNIO_SETUP_DOWNLOADING && phase <= PAWNIO_SETUP_INSTALLING;
}

static BOOL HasFreshLocalCpuHardwareSample()
{
	LONG tick = InterlockedCompareExchange(&g_localCpuHardwareSampleTick, 0, 0);
	return tick != 0 && GetTickCount() - static_cast<DWORD>(tick) <= 5000;
}

static BOOL IsCpuSensorBrokerSampleUsable(DWORD temperatureC, DWORD lastError)
{
	return lastError == ERROR_SUCCESS && temperatureC > 0 && temperatureC <= 255;
}

static BOOL AreCpuSensorBrokerVersionsEqual(DWORD appVersionMs, DWORD appVersionLs,
	DWORD brokerVersionMs, DWORD brokerVersionLs)
{
	return appVersionMs == brokerVersionMs && appVersionLs == brokerVersionLs;
}

// Network providers are normally trusted Windows components, but adapter
// enumeration is an externally supplied, variable-sized data boundary. Keep
// a corrupt size/count from turning into an unbounded heap allocation or loop.
static const SIZE_T kMaxAdapterAddressBytes = 4u * 1024u * 1024u;
static const SIZE_T kMaxIfTableBytes = 4u * 1024u * 1024u;
static const DWORD kMaxIfTableEntries = 4096;

static BOOL IsReasonableNetworkBufferSize(ULONG bytes, SIZE_T maximum)
{
	return bytes != 0 && (SIZE_T)bytes <= maximum;
}

static ULONG64 SaturatingAddUlong64(ULONG64 left, ULONG64 right)
{
	const ULONG64 maxValue = ~(ULONG64)0;
	return left > maxValue - right ? maxValue : left + right;
}

static ULONG64 SaturatingMultiplyUlong64(ULONG64 value, ULONG64 multiplier)
{
	const ULONG64 maxValue = ~(ULONG64)0;
	if (multiplier == 0 || value == 0)
		return 0;
	return value > maxValue / multiplier ? maxValue : value * multiplier;
}

static int TrafficDisplayInt(ULONG64 value)
{
	// GetTrafficStr ultimately targets the legacy wsprintf %d format.  Keep
	// every argument inside int's range instead of allowing a large 64-bit
	// counter to be truncated by the varargs ABI.
	return value > (ULONG64)INT_MAX ? INT_MAX : (int)value;
}

static LONG ScaleRectFill(LONG left, LONG right, UINT64 numerator, UINT64 denominator)
{
	if (right <= left || denominator == 0 || numerator == 0)
		return left;
	if (numerator > denominator)
		numerator = denominator;
	long double width = (long double)(right - left);
	long double scaled = width * (long double)numerator / (long double)denominator;
	long double maximum = (long double)LONG_MAX - (long double)left;
	if (scaled >= maximum)
		return LONG_MAX;
	return left + (LONG)scaled;
}

static BOOL IsValidIfTableBuffer(PMIB_IFTABLE table, ULONG bytes)
{
	if (!table || bytes < FIELD_OFFSET(MIB_IFTABLE, table))
		return FALSE;
	ULONG count = table->dwNumEntries;
	SIZE_T required = FIELD_OFFSET(MIB_IFTABLE, table);
	if ((SIZE_T)count > ((SIZE_T)-1 / sizeof(MIB_IFROW)))
		return FALSE;
	required += (SIZE_T)count * sizeof(MIB_IFROW);
	return required <= bytes;
}

static BOOL ComputeDibImageSize(int width, int height, DWORD* imageSize)
{
	if (!imageSize || width <= 0 || height <= 0)
		return FALSE;
	SIZE_T w = (SIZE_T)(unsigned int)width;
	SIZE_T h = (SIZE_T)(unsigned int)height;
	SIZE_T maxSize = (SIZE_T)-1;
	if (w > maxSize / h)
		return FALSE;
	SIZE_T pixels = w * h;
	if (pixels > maxSize / 4u)
		return FALSE;
	SIZE_T bytes = pixels * 4u;
	if (bytes == 0 || bytes > MAXDWORD)
		return FALSE;
	*imageSize = (DWORD)bytes;
	return TRUE;
}

static void SanitizeProcessDisplayDataUnlocked()
{
	// The worker and the paint handler share these pointer-sorted arrays.  Keep
	// a transient allocation or an interrupted refresh from turning a null
	// entry, unterminated name, or non-finite percentage into a GDI/formatting
	// fault in the UI thread.
	for (int i = 0; i < 6; ++i)
	{
		BOOL validCpuPointer = FALSE;
		BOOL validMemoryPointer = FALSE;
		for (int j = 0; j < 6; ++j)
		{
			if (ppcu[i] == &pcu[j])
				validCpuPointer = TRUE;
			if (ppmu[i] == &pmu[j])
				validMemoryPointer = TRUE;
		}
		if (!validCpuPointer)
			ppcu[i] = &pcu[i];
		if (!validMemoryPointer)
			ppmu[i] = &pmu[i];
		ppcu[i]->szExe[ARRAYSIZE(ppcu[i]->szExe) - 1] = L'\0';
		ppmu[i]->szExe[ARRAYSIZE(ppmu[i]->szExe) - 1] = L'\0';
		if (!std::isfinite(ppcu[i]->fCpuUsage) || ppcu[i]->fCpuUsage < 0.0f || ppcu[i]->fCpuUsage > 100.0f)
			ppcu[i]->fCpuUsage = 0.0f;
	}
}
COLORREF oPixelColor;
HDC hDesktopDC=NULL;
// The tips panel is rendered from the user-selected font, but at high-DPI
// settings the full network/process panel can otherwise exceed the work area.
// This temporary height keeps the panel usable without changing the saved
// preference or the main taskbar monitor font.
static int gTipsDrawFontHeight = 0;
static POINT gMonitorDragStartCursor = {};
static BOOL gMonitorCalibrating = FALSE;
static int gMonitorDragStartOffsetX = 0;
static int gMonitorDragStartOffsetY = 0;
static const int kMonitorOffsetLimit = 4096;
static const UINT kMenuSettingCommand = 32801;
static const UINT WM_APP_TRAYS_MONITOR_REFRESH = WM_APP + 0x41;
static const UINT WM_APP_TRAYS_THEME_CHANGED = WM_APP + 0x42;
static void TraySRuntimeLogFormat(const wchar_t* format, ...);

// ABN_FULLSCREENAPP is not delivered consistently by borderless DXGI games
// and some composition-based fullscreen surfaces. Keep a second, conservative
// detector so the monitor overlay is hidden even when Explorer does not send the
// AppBar notification. This state is refreshed from AdjustWindowPos(), which
// already runs on the UI timer while the overlay is active.
static HWND g_borderlessFullscreenWindow = NULL;
// ABN_FULLSCREENAPP carries only a boolean, so remember which foreground root
// window and monitor caused the notification. This lets the timer discard a
// stale TRUE if focus has moved to a different, non-fullscreen window and the
// matching FALSE notification was lost.
static HWND g_appBarFullscreenRoot = NULL;
static HMONITOR g_appBarFullscreenMonitor = NULL;

static BOOL IsShellFullscreenExcludedWindow(HWND window)
{
	if (!IsWindow(window))
		return TRUE;
	if (window == hMain || window == hTaskBar || window == hSetting ||
		window == hTray || window == hTaskWnd || window == hTaskListWnd ||
		window == hStartWnd || window == hReBarWnd || window == hTrayNotifyWnd)
		return TRUE;
	DWORD processId = 0;
	GetWindowThreadProcessId(window, &processId);
	if (processId == GetCurrentProcessId())
		return TRUE;
	wchar_t className[128] = {};
	if (!GetClassNameW(window, className, ARRAYSIZE(className)))
		return TRUE;
	// Desktop and Explorer taskbar surfaces can cover the monitor without being
	// an application fullscreen window. Do not let those shell windows suppress
	// the monitor after Explorer restarts or while the desktop is active.
	return lstrcmpiW(className, L"Shell_TrayWnd") == 0 ||
		lstrcmpiW(className, L"Shell_SecondaryTrayWnd") == 0 ||
		lstrcmpiW(className, L"WorkerW") == 0 ||
		lstrcmpiW(className, L"Progman") == 0 ||
		lstrcmpiW(className, L"XamlExplorerHostIslandWindow") == 0;
}

static BOOL IsWindowRectCoveringMonitor(const RECT& windowRect, const RECT& monitorRect)
{
	// A two-pixel tolerance covers normal border rounding/DPI differences while
	// rejecting maximized windows that leave a visible strip around the work area.
	const LONG tolerance = 2;
	return windowRect.left <= monitorRect.left + tolerance &&
		windowRect.top <= monitorRect.top + tolerance &&
		windowRect.right >= monitorRect.right - tolerance &&
		windowRect.bottom >= monitorRect.bottom - tolerance;
}

static HMONITOR GetMonitorOverlayDisplay()
{
	HWND window = IsWindow(hTaskBar) ? hTaskBar : hTray;
	return IsWindow(window) ? MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST) : NULL;
}

static HWND FindBorderlessFullscreenWindow()
{
	HMONITOR overlayDisplay = GetMonitorOverlayDisplay();
	if (!overlayDisplay)
		return NULL;
	HWND foreground = GetForegroundWindow();
	HMONITOR focusDisplay = IsWindow(foreground) ?
		MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST) : NULL;

	// Focus can move to a different display while the last fullscreen window
	// still covers ours. Windows can also report no foreground during the switch.
	const bool focusOnOverlayDisplay = focusDisplay == overlayDisplay;
	HWND candidate = focusOnOverlayDisplay ? foreground : g_borderlessFullscreenWindow;
	if (IsShellFullscreenExcludedWindow(candidate) || !IsWindowVisible(candidate) || IsIconic(candidate))
		return NULL;
	LONG_PTR style = GetWindowLongPtr(candidate, GWL_STYLE);
	if (IsZoomed(candidate) && (style & (WS_CAPTION | WS_THICKFRAME)))
		return NULL;
	MONITORINFO monitorInfo{};
	monitorInfo.cbSize = sizeof(monitorInfo);
	RECT bounds{};
	if (!GetMonitorInfoW(overlayDisplay, &monitorInfo) || !GetWindowRect(candidate, &bounds) ||
		!IsWindowRectCoveringMonitor(bounds, monitorInfo.rcMonitor))
		return NULL;
	if (!focusOnOverlayDisplay && pDwmGetWindowAttribute)
	{
		// A window on an inactive virtual desktop can still have WS_VISIBLE.
		DWORD cloaked = 0;
		if (SUCCEEDED(pDwmGetWindowAttribute(candidate, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
			return NULL;
	}
	return candidate;
}

static BOOL ShouldClearStaleAppBarFullscreen(BOOL appBarFullscreen, BOOL borderlessFullscreen,
	HWND trackedRoot, HMONITOR trackedMonitor, HWND foregroundRoot,
	HMONITOR foregroundMonitor, HMONITOR monitorOverlay, BOOL foregroundClearlyWindowed)
{
	if (!appBarFullscreen || borderlessFullscreen || !trackedRoot || !trackedMonitor || !monitorOverlay)
		return FALSE;
	// AppBar state is global, while the monitor overlay belongs to one display.
	// A fullscreen window on another display must not hide this monitor.
	if (trackedMonitor != monitorOverlay)
		return TRUE;
	// Treat a foreground transition away from the notified fullscreen app as an
	// implicit exit only when the new foreground is not itself borderless-fullscreen.
	if (foregroundRoot != trackedRoot)
		return TRUE;
	if (foregroundMonitor && foregroundMonitor != trackedMonitor)
		return TRUE;
	if (foregroundClearlyWindowed)
		return TRUE;
	return FALSE;
}

static BOOL ShouldHideMonitorForFullscreen()
{
	// Query the foreground bounds as part of the guard as well as on the normal
	// positioning timer. Theme/shell callbacks can arrive between timer ticks;
	// they must not be allowed to raise the overlay over a borderless game.
	// The topmost preference is an explicit opt-in to keep the monitor above a
	// fullscreen application. Floating/custom positioning is independent of this
	// choice and must never disable the normal fullscreen hiding rule.
	return !TraySave.bMonitorTopmost &&
		(bFullScreen || g_borderlessFullscreenWindow || FindBorderlessFullscreenWindow());
}

static BOOL ShouldEmbedMonitorInLegacyTaskbar()
{
	return !TraySave.bMonitorFloat && !TraySave.bMonitorTopmost &&
		!bFullScreen && !g_borderlessFullscreenWindow && hWin11UI == NULL;
}

static void RefreshBorderlessFullscreenState()
{
	HWND detected = FindBorderlessFullscreenWindow();
	if (detected != g_borderlessFullscreenWindow)
	{
		g_borderlessFullscreenWindow = detected;
		TraySRuntimeLogFormat(L"fullscreen borderless=%d appbar=%d", detected != NULL, bFullScreen);
	}
	if (bFullScreen && !detected)
	{
		HWND foreground = GetForegroundWindow();
		HWND foregroundRoot = IsWindow(foreground) ? GetAncestor(foreground, GA_ROOTOWNER) : NULL;
		HMONITOR foregroundMonitor = IsWindow(foreground) ?
			MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST) : NULL;
		BOOL foregroundClearlyWindowed = !IsWindow(foreground) ||
			!IsWindowVisible(foreground) || IsIconic(foreground);
		if (!foregroundClearlyWindowed)
		{
			LONG_PTR style = GetWindowLongPtr(foreground, GWL_STYLE);
			foregroundClearlyWindowed = (style & (WS_CAPTION | WS_THICKFRAME)) != 0;
		}
		HMONITOR monitorOverlay = GetMonitorOverlayDisplay();
		if (ShouldClearStaleAppBarFullscreen(bFullScreen, detected != NULL,
			g_appBarFullscreenRoot, g_appBarFullscreenMonitor, foregroundRoot,
			foregroundMonitor, monitorOverlay, foregroundClearlyWindowed))
		{
			TraySRuntimeLogFormat(L"fullscreen appbar stale-reset root=%p foreground=%p monitor=%p target=%p",
				g_appBarFullscreenRoot, foregroundRoot, g_appBarFullscreenMonitor, monitorOverlay);
			bFullScreen = FALSE;
			g_appBarFullscreenRoot = NULL;
			g_appBarFullscreenMonitor = NULL;
		}
	}
}

// Portable diagnostic trail for modeless-window failures.
static void TraySRuntimeLog(const wchar_t* message)
{
    wchar_t modulePath[MAX_PATH] = {};
    if (!GetModuleFileNameW(NULL, modulePath, ARRAYSIZE(modulePath))) return;
    wchar_t* slash = wcsrchr(modulePath, L'\\');
    if (!slash) return;
    lstrcpyW(slash + 1, L"TrayS-runtime.log");
    HANDLE file = CreateFileW(modulePath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t stamped[900] = {};
    wchar_t prefix[64] = {};
    wsprintfW(prefix, L"%02u:%02u:%02u.%03u ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    lstrcpyW(stamped, prefix);
    lstrcatW(stamped, message ? message : L"");
    lstrcatW(stamped, L"\r\n");
    int length = lstrlenW(stamped);
    DWORD written = 0;
    if (length > 0) WriteFile(file, stamped, (DWORD)(length * sizeof(wchar_t)), &written, NULL);
    CloseHandle(file);
}

static void TraySRuntimeLogFormat(const wchar_t* format, ...)
{
	if (!format)
		return;
	wchar_t message[768] = {};
	va_list args;
	va_start(args, format);
	vswprintf(message, ARRAYSIZE(message), format, args);
	va_end(args);
	TraySRuntimeLog(message);
}

// WM_ERASEBKGND is not a reliable paint notification for a modeless,
// layered dialog.  Keep a small diagnostic counter so a build can prove that
// the real WM_PAINT path is running and that the ARGB surface contains pixels.
static volatile LONG gTaskBarPaintCount = 0;
static volatile LONG gTaskBarRasterCount = 0;
static BOOL gTaskBarPaintBeginActive = FALSE;
static BOOL gTaskBarRasterizedDuringPaintBegin = FALSE;
static BOOL gTaskBarColorKeyed = FALSE;

static void ApplyTaskBarColorKey(COLORREF colorKey)
{
	if (!IsWindow(hTaskBar))
		return;
	SetLayeredWindowAttributes(hTaskBar, colorKey, 0, LWA_COLORKEY);
	gTaskBarColorKeyed = TRUE;
}

static void ResetTaskBarLayeredSurfaceForArgb(BOOL force = FALSE)
{
	if (!IsWindow(hTaskBar) || (!gTaskBarColorKeyed && !force))
		return;
	LONG_PTR exStyle = GetWindowLongPtr(hTaskBar, GWL_EXSTYLE);
	if (exStyle & WS_EX_LAYERED)
	{
		SetWindowLongPtr(hTaskBar, GWL_EXSTYLE, exStyle & ~WS_EX_LAYERED);
		SetWindowPos(hTaskBar, NULL, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER | SWP_FRAMECHANGED);
		SetWindowLongPtr(hTaskBar, GWL_EXSTYLE, exStyle | WS_EX_LAYERED);
		if (!ShouldHideMonitorForFullscreen())
			SetWindowPos(hTaskBar, HWND_TOPMOST, 0, 0, 0, 0,
				SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	}
	gTaskBarColorKeyed = FALSE;
}

// GDI's color-keyed layered windows blend antialiased glyph edges with the
// key color before the key is removed.  On a light/translucent Win11 taskbar
// those intermediate pixels are visible as a thin dark outline.  The
// composition path therefore renders glyph coverage into a grayscale mask and
// composites the requested text color into a premultiplied ARGB DIB.  The
// legacy taskbar path never enables this state and keeps its existing pixels.
struct ArgbTextSurfaceState
{
	BYTE* bits = NULL;
	int width = 0;
	int height = 0;
	int stride = 0;
	HDC maskDC = NULL;
	HBITMAP maskBitmap = NULL;
	HBITMAP maskOldBitmap = NULL;
	BYTE* maskBits = NULL;
	int maskStride = 0;
	BOOL active = FALSE;
};
static ArgbTextSurfaceState g_argbTextSurface;

static void EndArgbTextRender()
{
	g_argbTextSurface.active = FALSE;
	// A GDI bitmap must be deselected before it can be deleted reliably.
	if (g_argbTextSurface.maskDC && g_argbTextSurface.maskOldBitmap)
		SelectObject(g_argbTextSurface.maskDC, g_argbTextSurface.maskOldBitmap);
	if (g_argbTextSurface.maskBitmap)
		DeleteObject(g_argbTextSurface.maskBitmap);
	if (g_argbTextSurface.maskDC)
		DeleteDC(g_argbTextSurface.maskDC);
	g_argbTextSurface = ArgbTextSurfaceState{};
}

static void BeginArgbTextRender(BYTE* bits, int width, int height, int stride)
{
	EndArgbTextRender();
	if (!bits || width <= 0 || height <= 0 || stride < width * 4)
		return;
	BITMAPINFO info{};
	info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	info.bmiHeader.biWidth = width;
	info.bmiHeader.biHeight = -height;
	info.bmiHeader.biPlanes = 1;
	info.bmiHeader.biBitCount = 32;
	info.bmiHeader.biCompression = BI_RGB;
	HDC maskDC = CreateCompatibleDC(NULL);
	if (!maskDC)
		return;
	BYTE* maskBits = NULL;
	HBITMAP maskBitmap = CreateDIBSection(maskDC, &info, DIB_RGB_COLORS, (void**)&maskBits, NULL, 0);
	if (!maskBitmap || !maskBits)
	{
		if (maskBitmap)
			DeleteObject(maskBitmap);
		DeleteDC(maskDC);
		return;
	}
	HBITMAP maskOldBitmap = (HBITMAP)SelectObject(maskDC, maskBitmap);
	if (!maskOldBitmap || maskOldBitmap == (HBITMAP)HGDI_ERROR)
	{
		DeleteObject(maskBitmap);
		DeleteDC(maskDC);
		return;
	}
	g_argbTextSurface.bits = bits;
	g_argbTextSurface.width = width;
	g_argbTextSurface.height = height;
	g_argbTextSurface.stride = stride;
	g_argbTextSurface.maskDC = maskDC;
	g_argbTextSurface.maskBitmap = maskBitmap;
	g_argbTextSurface.maskOldBitmap = maskOldBitmap;
	g_argbTextSurface.maskBits = maskBits;
	g_argbTextSurface.maskStride = width * 4;
	g_argbTextSurface.active = TRUE;
}

static void BlendArgbMask(const RECT& inputRect, COLORREF color)
{
	if (!g_argbTextSurface.active || !g_argbTextSurface.bits || !g_argbTextSurface.maskBits)
		return;
	RECT rect = inputRect;
	if (rect.left < 0) rect.left = 0;
	if (rect.top < 0) rect.top = 0;
	if (rect.right > g_argbTextSurface.width) rect.right = g_argbTextSurface.width;
	if (rect.bottom > g_argbTextSurface.height) rect.bottom = g_argbTextSurface.height;
	if (rect.right <= rect.left || rect.bottom <= rect.top)
		return;
	const BYTE red = GetRValue(color);
	const BYTE green = GetGValue(color);
	const BYTE blue = GetBValue(color);
	for (int y = rect.top; y < rect.bottom; ++y)
	{
		BYTE* maskRow = g_argbTextSurface.maskBits + (SIZE_T)y * g_argbTextSurface.maskStride;
		BYTE* dstRow = g_argbTextSurface.bits + (SIZE_T)y * g_argbTextSurface.stride;
		for (int x = rect.left; x < rect.right; ++x)
		{
			BYTE* maskPixel = maskRow + (SIZE_T)x * 4;
			BYTE coverage = maskPixel[0];
			if (maskPixel[1] > coverage) coverage = maskPixel[1];
			if (maskPixel[2] > coverage) coverage = maskPixel[2];
			if (coverage == 0)
				continue;
			BYTE* dst = dstRow + (SIZE_T)x * 4;
			const unsigned int inverse = 255u - coverage;
			const unsigned int dstAlpha = dst[3];
			const unsigned int srcBlue = (unsigned int)blue * coverage / 255u;
			const unsigned int srcGreen = (unsigned int)green * coverage / 255u;
			const unsigned int srcRed = (unsigned int)red * coverage / 255u;
			dst[0] = (BYTE)(srcBlue + ((unsigned int)dst[0] * inverse + 127u) / 255u);
			dst[1] = (BYTE)(srcGreen + ((unsigned int)dst[1] * inverse + 127u) / 255u);
			dst[2] = (BYTE)(srcRed + ((unsigned int)dst[2] * inverse + 127u) / 255u);
			dst[3] = (BYTE)(coverage + (dstAlpha * inverse + 127u) / 255u);
		}
	}
}

static BOOL RenderArgbTextPass(HDC sourceDC, LPCTSTR text, int count, const RECT& rect, UINT format, COLORREF color)
{
	if (!g_argbTextSurface.active || !g_argbTextSurface.maskDC || !sourceDC)
		return FALSE;
	const SIZE_T maskBytes = (SIZE_T)g_argbTextSurface.maskStride * (SIZE_T)g_argbTextSurface.height;
	// Complete the previous DrawText before the CPU clears and reuses the DIB
	// memory. GDI batching can otherwise apply an earlier glyph pass after this
	// direct write and leave stale pixels in the next text mask.
	GdiFlush();
	ZeroMemory(g_argbTextSurface.maskBits, maskBytes);
	HFONT sourceFont = (HFONT)GetCurrentObject(sourceDC, OBJ_FONT);
	if (!sourceFont)
		return FALSE;
	HFONT oldFont = (HFONT)SelectObject(g_argbTextSurface.maskDC, sourceFont);
	SetBkMode(g_argbTextSurface.maskDC, TRANSPARENT);
	SetTextColor(g_argbTextSurface.maskDC, RGB(255, 255, 255));
	RECT drawRect = rect;
	DrawText(g_argbTextSurface.maskDC, text, count, &drawRect, format);
	// BlendArgbMask reads the DIB section through a CPU pointer, so the glyph
	// coverage must be visible before scanning its pixels.
	GdiFlush();
	RECT scanRect = rect;
	InflateRect(&scanRect, 2, 2);
	BlendArgbMask(scanRect, color);
	if (oldFont && oldFont != (HFONT)HGDI_ERROR)
		SelectObject(g_argbTextSurface.maskDC, oldFont);
	return TRUE;
}

BOOL TryDrawShadowTextArgb(HDC hDC, LPCTSTR lpString, int nCount, LPRECT lpRect, UINT uFormat, COLORREF bColor, BOOL bYes)
{
	if (!g_argbTextSurface.active || !hDC || !lpRect || !lpString)
		return FALSE;
	COLORREF textColor = GetTextColor(hDC);
	if (bYes)
	{
		RECT shadowRect = *lpRect;
		OffsetRect(&shadowRect, 1, 0);
		RenderArgbTextPass(hDC, lpString, nCount, shadowRect, uFormat, bColor);
		OffsetRect(&shadowRect, -1, 1);
		RenderArgbTextPass(hDC, lpString, nCount, shadowRect, uFormat, bColor);
		OffsetRect(&shadowRect, -1, -1);
		RenderArgbTextPass(hDC, lpString, nCount, shadowRect, uFormat, bColor);
		OffsetRect(&shadowRect, 1, -1);
		RenderArgbTextPass(hDC, lpString, nCount, shadowRect, uFormat, bColor);
		OffsetRect(&shadowRect, 0, 3);
		RenderArgbTextPass(hDC, lpString, nCount, shadowRect, uFormat, bColor);
	}
	RenderArgbTextPass(hDC, lpString, nCount, *lpRect, uFormat, textColor);
	return TRUE;
}

static int GetMonitorOffsetX()
{
	return (int)(LONG)TraySave.dNumValues2[3];
}

static int GetMonitorOffsetY()
{
	return (int)(LONG)TraySave.dNumValues2[4];
}

static void SetMonitorOffset(int x, int y)
{
	if (x < -kMonitorOffsetLimit) x = -kMonitorOffsetLimit;
	if (x > kMonitorOffsetLimit) x = kMonitorOffsetLimit;
	if (y < -kMonitorOffsetLimit) y = -kMonitorOffsetLimit;
	if (y > kMonitorOffsetLimit) y = kMonitorOffsetLimit;
	TraySave.dNumValues2[3] = (DWORD)(LONG)x;
	TraySave.dNumValues2[4] = (DWORD)(LONG)y;
}

static void UpdateMonitorOffsetControls(HWND hDlg)
{
	if (!IsWindow(hDlg))
		return;
	const int offsetX = GetMonitorOffsetX();
	const int offsetY = GetMonitorOffsetY();
	SendDlgItemMessage(hDlg, IDC_SLIDER_OFFSET_X, TBM_SETPOS, TRUE, offsetX);
	SendDlgItemMessage(hDlg, IDC_SLIDER_OFFSET_Y, TBM_SETPOS, TRUE, offsetY);
	WCHAR text[32] = {};
	wsprintfW(text, L"%d px", offsetX);
	SetDlgItemTextW(hDlg, IDC_LABEL_OFFSET_X, text);
	wsprintfW(text, L"%d px", offsetY);
	SetDlgItemTextW(hDlg, IDC_LABEL_OFFSET_Y, text);
}

static BOOL IsWin11ArgbTaskBar()
{
	// The rendering backend is a property of the current Shell surface, not of
	// whether the monitor is temporarily hidden behind a fullscreen app.  Tying
	// this to ShouldHideMonitorForFullscreen made background refreshes switch a
	// Win11 HWND between per-pixel ARGB and color-key modes while it was hidden.
	return hWin11UI != NULL && !TraySave.bMonitorFloat;
}

// Keep all DLL loads inside the directories we explicitly trust. The
// original project passed bare names to LoadLibrary, which allowed the
// current working directory (and other search locations) to win over the
// Windows system copy. TrayS can run elevated, so a DLL search hijack would
// otherwise become a privilege-escalation path.
static void ConfigureSafeDllSearch()
{
	typedef BOOL(WINAPI* pfnSetDefaultDllDirectories)(DWORD);
	HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
	if (!kernel32)
		return;
	pfnSetDefaultDllDirectories setDefaultDllDirectories =
		(pfnSetDefaultDllDirectories)GetProcAddress(kernel32, "SetDefaultDllDirectories");
	if (setDefaultDllDirectories)
		setDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR);
}

static HMODULE LoadSystemLibrarySafe(LPCWSTR moduleName)
{
	if (!moduleName || !moduleName[0])
		return NULL;
	return LoadLibraryExW(moduleName, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

static BOOL GetApplicationFilePath(LPCWSTR fileName, LPWSTR path, DWORD pathChars)
{
	if (!fileName || !fileName[0] || !path || pathChars < 2)
		return FALSE;
	DWORD length = GetModuleFileNameW(NULL, path, pathChars);
	if (length == 0 || length >= pathChars)
		return FALSE;
	LPWSTR slash = path + length;
	while (slash > path && slash[-1] != L'\\' && slash[-1] != L'/')
		--slash;
	if (slash == path)
		return FALSE;
	DWORD fileLength = lstrlenW(fileName);
	DWORD prefixLength = (DWORD)(slash - path);
	if (fileLength >= pathChars - prefixLength)
		return FALSE;
	CopyMemory(slash, fileName, (fileLength + 1) * sizeof(WCHAR));
	return TRUE;
}

static HMODULE LoadApplicationLibrarySafe(LPCWSTR moduleName)
{
	WCHAR path[32768] = {};
	if (!GetApplicationFilePath(moduleName, path, ARRAYSIZE(path)))
		return NULL;
	// Resolve dependencies such as HidSharp.dll beside the explicitly selected
	// application DLL without re-enabling the current-working-directory search.
	return LoadLibraryExW(path, NULL,
		LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_APPLICATION_DIR |
		LOAD_LIBRARY_SEARCH_SYSTEM32);
}

static BOOL BuildUserAutoRunCommand(WCHAR* command, DWORD commandChars)
{
	if (!command || commandChars < 4)
		return FALSE;
	DWORD length = GetModuleFileNameW(NULL, command + 1, commandChars - 4);
	if (length == 0 || length >= commandChars - 4)
		return FALSE;
	command[0] = L'"';
	command[length + 1] = L'"';
	command[length + 2] = L' ';
	command[length + 3] = L't';
	command[length + 4] = L'\0';
	return TRUE;
}

// Keep auto-start in HKCU only.  The legacy AutoRun helper also creates a
// SYSTEM service and a scheduled task for administrators; that combination is
// unnecessary for a tray UI and is a common source of security-product alerts.
static BOOL SetUserAutoRunSafe(BOOL enable, LPCWSTR valueName)
{
	if (!valueName || !valueName[0])
		return FALSE;
	HKEY key = NULL;
	LPCWSTR runPath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
	LONG status = RegCreateKeyExW(HKEY_CURRENT_USER, runPath, 0, NULL, 0,
		KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &key, NULL);
	if (status != ERROR_SUCCESS)
		return FALSE;
	BOOL result = FALSE;
	if (!enable)
	{
		status = RegDeleteValueW(key, valueName);
		result = status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
	}
	else
	{
		WCHAR command[32768] = {};
		if (BuildUserAutoRunCommand(command, ARRAYSIZE(command)))
		{
			DWORD bytes = (lstrlenW(command) + 1) * sizeof(WCHAR);
			status = RegSetValueExW(key, valueName, 0, REG_SZ,
				reinterpret_cast<const BYTE*>(command), bytes);
			result = status == ERROR_SUCCESS;
		}
	}
	RegCloseKey(key);
	return result;
}

static BOOL IsUserAutoRunEnabledSafe(LPCWSTR valueName)
{
	if (!valueName || !valueName[0])
		return FALSE;
	HKEY key = NULL;
	if (RegOpenKeyExW(HKEY_CURRENT_USER,
		L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0,
		KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
		return FALSE;
	WCHAR configured[32768] = {};
	DWORD type = 0;
	DWORD bytes = sizeof(configured);
	LONG status = RegQueryValueExW(key, valueName, NULL, &type,
		reinterpret_cast<LPBYTE>(configured), &bytes);
	RegCloseKey(key);
	if (status != ERROR_SUCCESS || type != REG_SZ || bytes < sizeof(WCHAR))
		return FALSE;
	configured[ARRAYSIZE(configured) - 1] = L'\0';
	WCHAR expected[32768] = {};
	if (!BuildUserAutoRunCommand(expected, ARRAYSIZE(expected)))
		return FALSE;
	return lstrcmpiW(configured, expected) == 0;
}

static void TrimOwnWorkingSetSafe()
{
	// The old helper requested PROCESS_ALL_ACCESS even when trimming this
	// process, which can fail under UAC and unnecessarily resembles a process
	// injector to security software.  The pseudo-handle needs no extra token
	// privilege and never requires a CloseHandle call.
	SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static DWORD GetSystemUsesLightThemeSafe()
{
	HKEY key = NULL;
	DWORD theme = 0;
	DWORD type = 0;
	DWORD size = sizeof(theme);
	if (RegOpenKeyExW(HKEY_CURRENT_USER,
		L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
		0, KEY_READ, &key) == ERROR_SUCCESS)
	{
		if (RegQueryValueExW(key, L"SystemUsesLightTheme", NULL, &type,
			reinterpret_cast<LPBYTE>(&theme), &size) != ERROR_SUCCESS ||
			type != REG_DWORD || size != sizeof(theme))
			theme = 0;
		RegCloseKey(key);
	}
	return theme;
}

// The legacy helper in Function.cpp assumes every monitor and taskbar lookup
// succeeds. Explorer can be restarting while TrayS is painting, so use the
// monitor's own work area here and fail closed when the window is gone.
static BOOL GetScreenRectSafe(HWND hWnd, LPRECT lpRect, BOOL bTray)
{
	if (!lpRect || !IsWindow(hWnd))
		return FALSE;
	HMONITOR monitor = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
	if (!monitor)
		return FALSE;
	MONITORINFO info{};
	info.cbSize = sizeof(info);
	if (!GetMonitorInfoW(monitor, &info))
		return FALSE;
	*lpRect = bTray ? info.rcWork : info.rcMonitor;
	return TRUE;
}

static BOOL GetMonitorRectForPoint(POINT point, LPRECT lpRect)
{
	if (!lpRect)
		return FALSE;
	HMONITOR monitor = MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST);
	if (!monitor)
		return FALSE;
	MONITORINFO info{};
	info.cbSize = sizeof(info);
	if (!GetMonitorInfoW(monitor, &info))
		return FALSE;
	*lpRect = info.rcMonitor;
	return TRUE;
}

static UINT GetDpiForPoint(POINT point, UINT fallback)
{
	HMONITOR monitor = MonitorFromPoint(point, MONITOR_DEFAULTTONEAREST);
	if (!monitor)
		return fallback;
	typedef HRESULT(WINAPI* GetDpiForMonitorFn)(HMONITOR, int, UINT*, UINT*);
	static HMODULE shcore = NULL;
	static GetDpiForMonitorFn getDpiForMonitor = NULL;
	static BOOL resolved = FALSE;
	if (!resolved)
	{
		shcore = LoadLibraryExW(L"shcore.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (shcore)
			getDpiForMonitor = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
		resolved = TRUE;
	}
	UINT dpiX = 0, dpiY = 0;
	if (getDpiForMonitor && SUCCEEDED(getDpiForMonitor(monitor, 0, &dpiX, &dpiY)) && dpiY != 0)
		return dpiY;
	return fallback;
}

// Recent Windows 11 taskbars expose several of their child windows through a
// XAML/composition bridge.  FindWindowEx is not reliable for those windows on
// every 22H2/23H2/24H2 build (it can return NULL even though the window is
// present and visible).  EnumChildWindows still reports the real HWNDs, so use
// a bounded class-name walk for Shell discovery and fail closed if Explorer is
// rebuilding the hierarchy during the enumeration.
struct FIND_CHILD_CLASS_CONTEXT
{
	LPCWSTR className;
	HWND found;
	DWORD visited;
};

static BOOL CALLBACK FindChildClassProc(HWND hWnd, LPARAM lParam)
{
	FIND_CHILD_CLASS_CONTEXT* context = reinterpret_cast<FIND_CHILD_CLASS_CONTEXT*>(lParam);
	if (!context || !context->className || !IsWindow(hWnd))
		return TRUE;
	if (++context->visited > 4096)
		return FALSE;
	WCHAR className[128] = {};
	int length = GetClassNameW(hWnd, className, ARRAYSIZE(className));
	if (length > 0 && lstrcmpW(className, context->className) == 0)
	{
		context->found = hWnd;
		return FALSE;
	}
	return TRUE;
}

static HWND FindDescendantByClass(HWND root, LPCWSTR className)
{
	if (!IsWindow(root) || !className || !className[0])
		return NULL;
	FIND_CHILD_CLASS_CONTEXT context = { className, NULL, 0 };
	EnumChildWindows(root, FindChildClassProc, reinterpret_cast<LPARAM>(&context));
	return IsWindow(context.found) ? context.found : NULL;
}

static BOOL IsLayoutDpiAware()
{
	// The portable compatibility executable intentionally has no DPI manifest,
	// so Windows may virtualize its taskbar coordinates. In that mode the shell
	// already scales the surface and applying iDPI to the font would double the
	// size at 150%/200%. Only a genuinely DPI-aware process should scale here.
	typedef BOOL(WINAPI* IsProcessDpiAwareFn)();
	static IsProcessDpiAwareFn isProcessDpiAware = NULL;
	static BOOL resolved = FALSE;
	if (!resolved)
	{
		HMODULE user32 = GetModuleHandleW(L"user32.dll");
		if (user32)
			isProcessDpiAware = (IsProcessDpiAwareFn)GetProcAddress(user32, "IsProcessDPIAware");
		resolved = TRUE;
	}
	return isProcessDpiAware ? isProcessDpiAware() : FALSE;
}

int DPI(int pixel)
{
	// The compatibility build opts into per-monitor awareness before creating
	// any window. Scale the logical font metrics exactly once so Windows does
	// not bitmap-scale the finished monitor surface at 150%/200%. Legacy
	// builds remain on the original 96-DPI path.
	if (!IsLayoutDpiAware() || iDPI <= 96)
		return pixel;
	long long scaled = (long long)pixel * (long long)iDPI / 96;
	if (scaled > INT_MAX)
		return INT_MAX;
	if (scaled < INT_MIN)
		return INT_MIN;
	return (int)scaled;
}

static void ConfigurePortableDpiAwareness()
{
#if defined(TRAYS_PORTABLE_COMPAT)
	// Resolve dynamically so the normal MSVC build keeps its existing startup
	// behavior and the portable EXE still runs on older Windows 10 builds.
	HMODULE user32 = GetModuleHandleW(L"user32.dll");
	if (!user32)
		return;
	typedef BOOL(WINAPI* SetProcessDpiAwarenessContextFn)(HANDLE);
	SetProcessDpiAwarenessContextFn setContext =
		(SetProcessDpiAwarenessContextFn)GetProcAddress(user32, "SetProcessDpiAwarenessContext");
	if (setContext)
	{
		// DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 is (HANDLE)-4.
		if (setContext((HANDLE)(LONG_PTR)-4))
			return;
	}
	typedef BOOL(WINAPI* SetProcessDpiAwareFn)();
	SetProcessDpiAwareFn setLegacy =
		(SetProcessDpiAwareFn)GetProcAddress(user32, "SetProcessDPIAware");
	if (setLegacy)
		setLegacy();
#endif
}

COLORREF GetWindowPixel(HWND hWnd)
{
	if (!IsWindow(hWnd) || hDesktopDC == NULL)
		return RGB(0, 0, 1);
	RECT rc{};
	if (!GetWindowRect(hWnd, &rc))
		return RGB(0, 0, 1);
	int width = rc.right - rc.left;
	int height = rc.bottom - rc.top;
	if (width <= 0 || height <= 0)
		return RGB(0, 0, 1);
	COLORREF c = GetPixel(hDesktopDC, rc.left + 1, rc.top + height / 2);
	return c == CLR_INVALID ? RGB(0, 0, 1) : c;
}
BOOL CALLBACK FindSettingWindowFunc(HWND hWnd, LPARAM lpAram)///////////查找TrayS主窗口防止重复开启
{
	WCHAR szText[16];
	GetWindowText(hWnd, szText, 16);
	if (lstrcmp(szText, L"_TrayS_") == 0)
	{
		SendMessage(hWnd, WM_TRAYS, 0, 0);
		ExitProcess(0);
		return FALSE;
	}
	return TRUE;
}
BOOL CALLBACK IsZoomedFunc(HWND hWnd, LPARAM lpAram)////是否有最大化窗口
{
	if (::IsWindowVisible(hWnd) && IsZoomed(hWnd))
	{
		if (MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST) == (HMONITOR)lpAram)
		{
			BOOL Attribute = FALSE;
			if (pDwmGetWindowAttribute)
				pDwmGetWindowAttribute(hWnd, 14, &Attribute, sizeof(BOOL));
			if (Attribute == FALSE)
			{
				iWindowMode = 1;
				return FALSE;
			}
		}
	}
	return TRUE;
}
/*
BOOL CreateProcessByExplorer(LPCWSTR process, LPCWSTR szDir, LPCWSTR cmd)
{
	BOOL ret = FALSE;

	HANDLE hProcess = 0, hToken = 0, hDuplicatedToken = 0;
	LPVOID lpEnv = NULL;
	do
	{
		HWND hTrayWnd = ::FindWindow(szShellTray, NULL);
		DWORD explorerPid;
		GetWindowThreadProcessId(hTrayWnd, &explorerPid);// 获取explorer进程号，自行实现

		if (explorerPid == NULL)
			break;
		hProcess = OpenProcess(PROCESS_QUERY_INFORMATION, TRUE, explorerPid);
		if (INVALID_HANDLE_VALUE == hProcess)
			break;

		if (!OpenProcessToken(hProcess, TOKEN_ALL_ACCESS, &hToken))
			break;

		DuplicateTokenEx(hToken, MAXIMUM_ALLOWED, NULL, SecurityIdentification, TokenPrimary, &hDuplicatedToken);
		CreateEnvironmentBlock(&lpEnv, hDuplicatedToken, FALSE);

		/ *
			WCHAR szDir[MAX_PATH] = L"\"";
		wcscpy_s(&szDir[2], MAX_PATH, process);
		int iLen = wcslen(szDir);
		if (NULL != cmd)
		{
			wcscpy_s(&szDir[iLen], MAX_PATH, L"\" \"");
			iLen = wcslen(szDir);
			wcscpy_s(&szDir[iLen], MAX_PATH, cmd);
		}
		iLen = wcslen(szDir);
		wcscpy_s(&szDir[iLen], MAX_PATH, L"\"");
		* /

			STARTUPINFO si = { 0 };
		PROCESS_INFORMATION pi = { 0 };
		si.cb = sizeof(STARTUPINFO);
		si.lpDesktop = (LPWSTR)L"winsta0\\default";
		si.dwFlags = STARTF_USESHOWWINDOW;
		si.wShowWindow = SW_HIDE;
		if (!CreateProcessAsUser(hToken, process, NULL / *const_cast<LPWSTR>(szDir) * / , 0, 0, FALSE, CREATE_UNICODE_ENVIRONMENT, lpEnv, NULL, &si, &pi))
			break;
		ret = TRUE;
	} while (0);
	if (INVALID_HANDLE_VALUE != hProcess)
		CloseHandle(hProcess);
	if (INVALID_HANDLE_VALUE != hToken)
		CloseHandle(hToken);
	if (INVALID_HANDLE_VALUE != hDuplicatedToken)
		CloseHandle(hDuplicatedToken);
	if (NULL != lpEnv)
		DestroyEnvironmentBlock(lpEnv);
	return ret;
}

*/
#define CTL_CODE( DeviceType, Function, Method, Access ) (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#define IOCTL_STORAGE_GET_DEVICE_NUMBER       CTL_CODE(0x0000002d, 0x0420, 0, 0)

typedef struct _STORAGE_DEVICE_NUMBER {
	DWORD		DeviceType;
	DWORD       DeviceNumber;
	DWORD       PartitionNumber;
} STORAGE_DEVICE_NUMBER, * PSTORAGE_DEVICE_NUMBER;
DWORD GetPhysicalDriveFromPartitionLetter(WCHAR letter)//通过盘符获取物理硬盘位置
{
	if (!((letter >= L'A' && letter <= L'Z') || (letter >= L'a' && letter <= L'z')))
		return DWORD(-1);
	if (letter >= L'a' && letter <= L'z')
		letter = (WCHAR)(letter - L'a' + L'A');
	HANDLE hDevice;
	DWORD readed = 0;
	STORAGE_DEVICE_NUMBER number{};
	WCHAR path[64] = {};
	wsprintf(path, L"\\\\.\\%c:", letter);
	// The query is read-only.  Requesting GENERIC_WRITE on a physical volume
	// needlessly requires elevation and makes security products treat TrayS as a
	// disk-management utility.
	hDevice = CreateFile(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
		NULL, OPEN_EXISTING, 0, NULL);
	if (hDevice != INVALID_HANDLE_VALUE) // cannot open the drive
	{
		if(DeviceIoControl(hDevice, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0,
			&number, sizeof(number), &readed, NULL) && readed >= sizeof(number))
		{		
			(void)CloseHandle(hDevice);
			return number.DeviceNumber;
		}
		CloseHandle(hDevice);
	}
	return DWORD(-1);
}

DWORD iCPU;
/////////////////////////////////////////////////////////////////////////////CPU占用率
FILETIME pre_idleTime;
FILETIME pre_kernelTime;
FILETIME pre_userTime;
__int64 CompareFileTime(FILETIME time1, FILETIME time2)
{
	ULARGE_INTEGER a{};
	ULARGE_INTEGER b{};
	a.HighPart = time1.dwHighDateTime;
	a.LowPart = time1.dwLowDateTime;
	b.HighPart = time2.dwHighDateTime;
	b.LowPart = time2.dwLowDateTime;
	return (b.QuadPart >= a.QuadPart) ? (__int64)(b.QuadPart - a.QuadPart) : -(__int64)(a.QuadPart - b.QuadPart);
}
typedef struct _PDH_RAW_COUNTER {
	volatile DWORD CStatus;
	FILETIME    TimeStamp;
	LONGLONG    FirstValue;
	LONGLONG    SecondValue;
	DWORD       MultiCount;
} PDH_RAW_COUNTER, * PPDH_RAW_COUNTER;
PDH_RAW_COUNTER m_last_rawData;

#define PDH_FMT_RAW          ((DWORD) 0x00000010)
#define PDH_FMT_ANSI         ((DWORD) 0x00000020)
#define PDH_FMT_UNICODE      ((DWORD) 0x00000040)
#define PDH_FMT_LONG         ((DWORD) 0x00000100)
#define PDH_FMT_DOUBLE       ((DWORD) 0x00000200)
#define PDH_FMT_LARGE        ((DWORD) 0x00000400)
#define PDH_FMT_NOSCALE      ((DWORD) 0x00001000)
#define PDH_FMT_1000         ((DWORD) 0x00002000)
#define PDH_FMT_NODATA       ((DWORD) 0x00004000)
#define PDH_FMT_NOCAP100     ((DWORD) 0x00008000)
#define PDH_CSTATUS_VALID_DATA ((DWORD)0x00000000)
#define PDH_CSTATUS_NEW_DATA   ((DWORD)0x00000001)
#define PERF_DETAIL_COSTLY   ((DWORD) 0x00010000)
#define PERF_DETAIL_STANDARD ((DWORD) 0x0000FFFF)
typedef HANDLE       PDH_HCOUNTER;
typedef HANDLE       PDH_HQUERY;
typedef HANDLE       PDH_HLOG;

typedef PDH_HCOUNTER HCOUNTER;
typedef PDH_HQUERY   HQUERY;

typedef struct _PDH_FMT_COUNTERVALUE {
	DWORD    CStatus;
	union {
		LONG        longValue;
		double      doubleValue;
		LONGLONG    largeValue;
		LPCSTR      AnsiStringValue;
		LPCWSTR     WideStringValue;
	};
} PDH_FMT_COUNTERVALUE, * PPDH_FMT_COUNTERVALUE;
HQUERY hQuery;
HCOUNTER hCounter;
HCOUNTER hDiskRead;
HCOUNTER hDiskWrite;
HCOUNTER hDiskTime;
DWORD counterType;
PDH_RAW_COUNTER rawData;
typedef ULONG(WINAPI* pfnPdhOpenQuery)(_In_opt_ LPCWSTR szDataSource, _In_ DWORD_PTR dwUserData, _Out_ PDH_HQUERY* phQuery);
typedef ULONG(WINAPI* pfnPdhAddCounter)(_In_ PDH_HQUERY hQuery, _In_ LPCWSTR szFullCounterPath, _In_ DWORD_PTR dwUserData, _Out_ PDH_HCOUNTER* phCounter);
typedef ULONG(WINAPI* pfnPdhCollectQueryData)(PDH_HQUERY hQuery);
//typedef ULONG(WINAPI* pfnPdhGetRawCounterValue)(PDH_HCOUNTER hCounter, LPDWORD lpdwType, PPDH_RAW_COUNTER pValue);
//typedef ULONG(WINAPI* pfnPdhCalculateCounterFromRawValue)(PDH_HCOUNTER hCounter, DWORD dwFormat, PPDH_RAW_COUNTER rawValue1, PPDH_RAW_COUNTER rawValue2, PPDH_FMT_COUNTERVALUE fmtValue);
typedef ULONG(WINAPI *pfnPdhRemoveCounter)(PDH_HCOUNTER hCounter);
typedef ULONG(WINAPI* pfnPdhCloseQuery)(PDH_HQUERY hQuery);
typedef ULONG(WINAPI* pfnPdhGetFormattedCounterValue)(PDH_HCOUNTER hCounter, DWORD dwFormat, LPDWORD lpdwType, PPDH_FMT_COUNTERVALUE pValue);
pfnPdhOpenQuery PdhOpenQuery;
pfnPdhAddCounter PdhAddCounter;
pfnPdhCollectQueryData PdhCollectQueryData;
pfnPdhRemoveCounter PdhRemoveCounter;
//pfnPdhGetRawCounterValue PdhGetRawCounterValue;
//pfnPdhCalculateCounterFromRawValue PdhCalculateCounterFromRawValue;
pfnPdhCloseQuery PdhCloseQuery;
pfnPdhGetFormattedCounterValue PdhGetFormattedCounterValue;
static SRWLOCK g_pdhLock = SRWLOCK_INIT;
static BOOL IsPdhValueValid(DWORD status);

// Windows exposes ACPI thermal zones through the PDH provider. This is a
// user-mode, read-only path supplied by the firmware/OS; it does not access
// MSRs or PCI configuration space and does not install a kernel driver.
typedef ULONG(WINAPI* pfnPdhExpandWildCardPath)(
	_In_opt_ LPCWSTR szDataSource,
	_In_ LPCWSTR szWildCardPath,
	_Out_writes_to_(*pcchPathListLength, *pcchPathListLength) LPWSTR mszExpandedPathList,
	_Inout_ LPDWORD pcchPathListLength,
	_In_ DWORD dwFlags);
static const ULONG kPdhMoreData = 0x800007D2u;
static const DWORD kMaxThermalCounters = 32;
static const DWORD kMaxThermalPathChars = 65536;
static HMODULE hThermalPDH = NULL;
static HQUERY hThermalQuery = NULL;
static HCOUNTER hThermalCounters[kMaxThermalCounters] = {};
static DWORD thermalCounterCount = 0;
static BOOL thermalCounterUsesHighPrecision = FALSE;
// A missing ACPI provider is a stable, supported outcome on some firmware.
// Cache the probe result until the user explicitly toggles temperature
// monitoring, rather than loading pdh.dll and expanding wildcards on every
// one-second sample.
static BOOL thermalProbeAttempted = FALSE;
static SRWLOCK g_thermalPdhLock = SRWLOCK_INIT;
static pfnPdhOpenQuery ThermalPdhOpenQuery = NULL;
static pfnPdhAddCounter ThermalPdhAddCounter = NULL;
static pfnPdhCollectQueryData ThermalPdhCollectQueryData = NULL;
static pfnPdhRemoveCounter ThermalPdhRemoveCounter = NULL;
static pfnPdhCloseQuery ThermalPdhCloseQuery = NULL;
static pfnPdhGetFormattedCounterValue ThermalPdhGetFormattedCounterValue = NULL;
static pfnPdhExpandWildCardPath ThermalPdhExpandWildCardPath = NULL;

static void CloseThermalQueryUnlocked()
{
	if (ThermalPdhRemoveCounter)
	{
		for (DWORD i = 0; i < thermalCounterCount; ++i)
		{
			if (hThermalCounters[i])
				ThermalPdhRemoveCounter(hThermalCounters[i]);
			hThermalCounters[i] = NULL;
		}
	}
	thermalCounterCount = 0;
	thermalCounterUsesHighPrecision = FALSE;
	if (ThermalPdhCloseQuery && hThermalQuery)
		ThermalPdhCloseQuery(hThermalQuery);
	hThermalQuery = NULL;
	if (hThermalPDH)
		FreeLibrary(hThermalPDH);
	hThermalPDH = NULL;
	ThermalPdhOpenQuery = NULL;
	ThermalPdhAddCounter = NULL;
	ThermalPdhCollectQueryData = NULL;
	ThermalPdhRemoveCounter = NULL;
	ThermalPdhCloseQuery = NULL;
	ThermalPdhGetFormattedCounterValue = NULL;
	ThermalPdhExpandWildCardPath = NULL;
}

static BOOL AddThermalCountersForPatternUnlocked(LPCWSTR pattern)
{
	if (!pattern || !ThermalPdhExpandWildCardPath || !ThermalPdhAddCounter || !hThermalQuery)
		return FALSE;
	DWORD pathChars = 0;
	ULONG status = ThermalPdhExpandWildCardPath(NULL, pattern, NULL, &pathChars, 0);
	if (status != kPdhMoreData && status != ERROR_MORE_DATA && status != ERROR_SUCCESS)
		return FALSE;
	if (pathChars < 2 || pathChars > kMaxThermalPathChars)
		return FALSE;
	SIZE_T bytes = static_cast<SIZE_T>(pathChars) * sizeof(WCHAR);
	WCHAR* expandedPaths = static_cast<WCHAR*>(HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, bytes));
	if (!expandedPaths)
		return FALSE;
	status = ThermalPdhExpandWildCardPath(NULL, pattern, expandedPaths, &pathChars, 0);
	BOOL added = FALSE;
	if (status == ERROR_SUCCESS)
	{
		DWORD offset = 0;
		while (offset + 1 < pathChars && expandedPaths[offset] != L'\0' &&
			thermalCounterCount < kMaxThermalCounters)
		{
			DWORD length = 0;
			while (offset + length < pathChars && expandedPaths[offset + length] != L'\0')
				++length;
			if (offset + length >= pathChars)
				break;
			LPCWSTR path = expandedPaths + offset;
			HCOUNTER counter = NULL;
			if (ThermalPdhAddCounter(hThermalQuery, path, NULL, &counter) == ERROR_SUCCESS && counter)
			{
				hThermalCounters[thermalCounterCount++] = counter;
				added = TRUE;
			}
			offset += length + 1;
		}
	}
	HeapFree(GetProcessHeap(), 0, expandedPaths);
	return added;
}

static BOOL AddThermalCounterFallbackUnlocked(LPCWSTR path)
{
	if (!path || !ThermalPdhAddCounter || !hThermalQuery || thermalCounterCount >= kMaxThermalCounters)
		return FALSE;
	HCOUNTER counter = NULL;
	if (ThermalPdhAddCounter(hThermalQuery, path, NULL, &counter) != ERROR_SUCCESS || !counter)
		return FALSE;
	hThermalCounters[thermalCounterCount++] = counter;
	return TRUE;
}

static BOOL EnsureThermalQueryUnlocked()
{
	if (thermalProbeAttempted)
		return hThermalQuery != NULL && thermalCounterCount != 0;
	thermalProbeAttempted = TRUE;
	if (hThermalQuery && thermalCounterCount != 0)
		return TRUE;
	if (hThermalPDH == NULL)
		hThermalPDH = LoadSystemLibrarySafe(L"pdh.dll");
	if (!hThermalPDH)
		return FALSE;
	ThermalPdhOpenQuery = reinterpret_cast<pfnPdhOpenQuery>(GetProcAddress(hThermalPDH, "PdhOpenQueryW"));
	ThermalPdhAddCounter = reinterpret_cast<pfnPdhAddCounter>(GetProcAddress(hThermalPDH, "PdhAddCounterW"));
	ThermalPdhCollectQueryData = reinterpret_cast<pfnPdhCollectQueryData>(GetProcAddress(hThermalPDH, "PdhCollectQueryData"));
	ThermalPdhRemoveCounter = reinterpret_cast<pfnPdhRemoveCounter>(GetProcAddress(hThermalPDH, "PdhRemoveCounter"));
	ThermalPdhGetFormattedCounterValue = reinterpret_cast<pfnPdhGetFormattedCounterValue>(GetProcAddress(hThermalPDH, "PdhGetFormattedCounterValue"));
	ThermalPdhCloseQuery = reinterpret_cast<pfnPdhCloseQuery>(GetProcAddress(hThermalPDH, "PdhCloseQuery"));
	ThermalPdhExpandWildCardPath = reinterpret_cast<pfnPdhExpandWildCardPath>(GetProcAddress(hThermalPDH, "PdhExpandWildCardPathW"));
	if (!ThermalPdhOpenQuery || !ThermalPdhAddCounter || !ThermalPdhCollectQueryData ||
		!ThermalPdhRemoveCounter || !ThermalPdhGetFormattedCounterValue || !ThermalPdhCloseQuery)
	{
		CloseThermalQueryUnlocked();
		return FALSE;
	}
	if (!hThermalQuery && ThermalPdhOpenQuery(NULL, 0, &hThermalQuery) != ERROR_SUCCESS)
	{
		CloseThermalQueryUnlocked();
		return FALSE;
	}
	thermalCounterUsesHighPrecision = AddThermalCountersForPatternUnlocked(
		L"\\Thermal Zone Information(*)\\High Precision Temperature");
	if (!thermalCounterUsesHighPrecision)
	{
		if (AddThermalCounterFallbackUnlocked(L"\\Thermal Zone Information(_Total)\\High Precision Temperature"))
			thermalCounterUsesHighPrecision = TRUE;
	}
	if (thermalCounterCount == 0)
	{
		thermalCounterUsesHighPrecision = FALSE;
		AddThermalCountersForPatternUnlocked(L"\\Thermal Zone Information(*)\\Temperature");
		if (thermalCounterCount == 0)
			AddThermalCounterFallbackUnlocked(L"\\Thermal Zone Information(_Total)\\Temperature");
	}
	if (thermalCounterCount == 0)
	{
		CloseThermalQueryUnlocked();
		return FALSE;
	}
	return TRUE;
}

static int GetAcpiCpuTemperature()
{
	AcquireSRWLockExclusive(&g_thermalPdhLock);
	int result = 0;
	if (EnsureThermalQueryUnlocked() && ThermalPdhCollectQueryData(hThermalQuery) == ERROR_SUCCESS)
	{
		double bestCelsius = -1.0;
		for (DWORD i = 0; i < thermalCounterCount; ++i)
		{
			if (!hThermalCounters[i])
				continue;
			PDH_FMT_COUNTERVALUE value{};
			DWORD valueType = 0;
			if (ThermalPdhGetFormattedCounterValue(hThermalCounters[i], PDH_FMT_DOUBLE, &valueType, &value) != ERROR_SUCCESS ||
				!IsPdhValueValid(value.CStatus) || !std::isfinite(value.doubleValue))
				continue;
			double celsius = thermalCounterUsesHighPrecision ? (value.doubleValue / 10.0) - 273.15 : value.doubleValue - 273.15;
			if ((celsius < 0.0 || celsius > 200.0) && value.doubleValue >= 2500.0 && value.doubleValue <= 5000.0)
				celsius = (value.doubleValue / 10.0) - 273.15;
			if (celsius >= 0.0 && celsius <= 200.0 && (bestCelsius < 0.0 || celsius > bestCelsius))
				bestCelsius = celsius;
		}
		if (bestCelsius >= 0.0 && bestCelsius <= 200.0)
			result = static_cast<int>(bestCelsius + 0.5);
	}
	ReleaseSRWLockExclusive(&g_thermalPdhLock);
	return result;
}

static BOOL HasAcpiTemperaturePath()
{
	AcquireSRWLockShared(&g_thermalPdhLock);
	BOOL available = hThermalQuery != NULL && thermalCounterCount != 0;
	ReleaseSRWLockShared(&g_thermalPdhLock);
	return available;
}

static BOOL IsPdhValueValid(DWORD status)
{
	return status == PDH_CSTATUS_VALID_DATA || status == PDH_CSTATUS_NEW_DATA;
}
static void ClosePDH()
{
	if (PdhRemoveCounter)
	{
		if (hCounter)
			PdhRemoveCounter(hCounter);
		if (hDiskRead)
			PdhRemoveCounter(hDiskRead);
		if (hDiskWrite)
			PdhRemoveCounter(hDiskWrite);
		if (hDiskTime)
			PdhRemoveCounter(hDiskTime);
	}
	hCounter = NULL;
	hDiskRead = NULL;
	hDiskWrite = NULL;
	hDiskTime = NULL;
	if (PdhCloseQuery && hQuery)
		PdhCloseQuery(hQuery);
	hQuery = NULL;
	if (hPDH)
		FreeLibrary(hPDH);
	hPDH = NULL;
	PdhOpenQuery = NULL;
	PdhAddCounter = NULL;
	PdhCollectQueryData = NULL;
	PdhRemoveCounter = NULL;
	PdhCloseQuery = NULL;
	PdhGetFormattedCounterValue = NULL;
}

static void SwitchPDHUnlocked(BOOL bOn)
{
	if (!bOn)
	{
		ClosePDH();
		return;
	}
	if (hPDH != NULL && hQuery != NULL)
		return;
	if (hPDH == NULL)
		hPDH = LoadSystemLibrarySafe(L"pdh.dll");
	if (hPDH == NULL)
		return;

	PdhOpenQuery = (pfnPdhOpenQuery)GetProcAddress(hPDH, "PdhOpenQueryW");
	PdhAddCounter = (pfnPdhAddCounter)GetProcAddress(hPDH, "PdhAddCounterW");
	PdhCollectQueryData = (pfnPdhCollectQueryData)GetProcAddress(hPDH, "PdhCollectQueryData");
	PdhRemoveCounter = (pfnPdhRemoveCounter)GetProcAddress(hPDH, "PdhRemoveCounter");
	PdhGetFormattedCounterValue = (pfnPdhGetFormattedCounterValue)GetProcAddress(hPDH, "PdhGetFormattedCounterValue");
	PdhCloseQuery = (pfnPdhCloseQuery)GetProcAddress(hPDH, "PdhCloseQuery");
	if (!PdhOpenQuery || !PdhAddCounter || !PdhCollectQueryData || !PdhRemoveCounter || !PdhGetFormattedCounterValue || !PdhCloseQuery)
	{
		ClosePDH();
		return;
	}

	if (PdhOpenQuery(NULL, 0, &hQuery) != ERROR_SUCCESS || hQuery == NULL)
	{
		ClosePDH();
		return;
	}
	// Task Manager and most monitoring tools expose processor time.  The old
	// Win10+ path used Processor Utility, which is frequency weighted and can
	// report values such as 2% while Task Manager shows 17% on modern systems.
	// Prefer Processor Time and retain Utility only as a legacy-counter fallback.
	if (PdhAddCounter(hQuery, L"\\Processor Information(_Total)\\% Processor Time", NULL, &hCounter) != ERROR_SUCCESS)
	{
		hCounter = NULL;
		PdhAddCounter(hQuery, L"\\Processor Information(_Total)\\% Processor Utility", NULL, &hCounter);
	}

	if (TraySave.szDisk == L'\0')
	{
		PdhAddCounter(hQuery, L"\\PhysicalDisk(_Total)\\Disk Read Bytes/sec", NULL, &hDiskRead);
		PdhAddCounter(hQuery, L"\\PhysicalDisk(_Total)\\Disk Write Bytes/sec", NULL, &hDiskWrite);
		PdhAddCounter(hQuery, L"\\PhysicalDisk(_Total)\\% Idle Time", NULL, &hDiskTime);
	}
	else
	{
		DWORD d = GetPhysicalDriveFromPartitionLetter(TraySave.szDisk);
		if (d != DWORD(-1))
		{
			WCHAR sz[256];
			wsprintf(sz, L"\\PhysicalDisk(%u %c:)\\Disk Read Bytes/sec", d, TraySave.szDisk);
			PdhAddCounter(hQuery, sz, NULL, &hDiskRead);
			wsprintf(sz, L"\\PhysicalDisk(%u %c:)\\Disk Write Bytes/sec", d, TraySave.szDisk);
			PdhAddCounter(hQuery, sz, NULL, &hDiskWrite);
			wsprintf(sz, L"\\PhysicalDisk(%u %c:)\\%% Idle Time", d, TraySave.szDisk);
			PdhAddCounter(hQuery, sz, NULL, &hDiskTime);
		}
	}
}
void SwitchPDH(BOOL bOn)
{
	AcquireSRWLockExclusive(&g_pdhLock);
	SwitchPDHUnlocked(bOn);
	ReleaseSRWLockExclusive(&g_pdhLock);
}
int GetPDH(BOOL bCPU, BOOL bDisk)
{
	AcquireSRWLockExclusive(&g_pdhLock);
	if (hPDH == NULL || hQuery == NULL)
		SwitchPDHUnlocked(TRUE);
	if (hPDH == NULL || hQuery == NULL || !PdhCollectQueryData || !PdhGetFormattedCounterValue)
	{
		int result = iCPU;
		ReleaseSRWLockExclusive(&g_pdhLock);
		return result;
	}
	if (PdhCollectQueryData(hQuery) == ERROR_SUCCESS)
	{
		PDH_FMT_COUNTERVALUE pdhValue{};
		DWORD dwValue = 0;
		if (bCPU)
		{
			/*
					PdhGetRawCounterValue(hCounter, &counterType, &rawData);
					PDH_FMT_COUNTERVALUE fmtValue;
					PdhCalculateCounterFromRawValue(hCounter, PDH_FMT_DOUBLE, &rawData, &m_last_rawData, &fmtValue);//计算使用率
					iCPU = (int)fmtValue.doubleValue;//传出数据
			*/
			if (hCounter && PdhGetFormattedCounterValue(hCounter, PDH_FMT_LONG, &dwValue, &pdhValue) == ERROR_SUCCESS && IsPdhValueValid(pdhValue.CStatus))
			{
				iCPU = pdhValue.longValue;
				if (iCPU < 0)
					iCPU = 0;
				else if (iCPU >= 100)
					iCPU = 99;
			}
		}
		if (bDisk)
		{
			if (hDiskRead)
			{
				if (TrayData && PdhGetFormattedCounterValue(hDiskRead, PDH_FMT_DOUBLE, &dwValue, &pdhValue) == ERROR_SUCCESS && IsPdhValueValid(pdhValue.CStatus) && std::isfinite(pdhValue.doubleValue))
					TrayData->diskreadbyte = pdhValue.doubleValue >= 0.0 ? pdhValue.doubleValue : 0.0;
			}
			if (hDiskWrite)
			{
				if (TrayData && PdhGetFormattedCounterValue(hDiskWrite, PDH_FMT_DOUBLE, &dwValue, &pdhValue) == ERROR_SUCCESS && IsPdhValueValid(pdhValue.CStatus) && std::isfinite(pdhValue.doubleValue))
					TrayData->diskwritebyte = pdhValue.doubleValue >= 0.0 ? pdhValue.doubleValue : 0.0;
			}
			if (hDiskTime)
			{
				if (TrayData && PdhGetFormattedCounterValue(hDiskTime, PDH_FMT_LONG, &dwValue, &pdhValue) == ERROR_SUCCESS && IsPdhValueValid(pdhValue.CStatus))
				{
					LONG idle = pdhValue.longValue;
					if (idle < 0) idle = 0;
					if (idle > 100) idle = 100;
					TrayData->disktime = 100 - idle;
				}
			}
			if (TrayData && TrayData->disktime >= 100)
				TrayData->disktime = 99;
		}
	}
	int result = iCPU;
	ReleaseSRWLockExclusive(&g_pdhLock);
	return result;
}
int GetCPUUseRate()
{
	if (TraySave.bMonitorPDH)
	{
		return GetPDH(TRUE,TraySave.bMonitorDisk);
	}
	else
	{
		AcquireSRWLockExclusive(&g_pdhLock);
		if (hPDH && !TraySave.bMonitorDisk)
			SwitchPDHUnlocked(FALSE);
		ReleaseSRWLockExclusive(&g_pdhLock);
		int nCPUUseRate = -1;
		FILETIME idleTime{};//空闲时间
		FILETIME kernelTime{};//核心态时间
		FILETIME userTime{};//用户态时间
		if (!GetSystemTimes(&idleTime, &kernelTime, &userTime))
			return iCPU;

		__int64 idle = CompareFileTime(pre_idleTime, idleTime);
		__int64 kernel = CompareFileTime(pre_kernelTime, kernelTime);
		__int64 user = CompareFileTime(pre_userTime, userTime);
		if (kernel + user != 0)
			nCPUUseRate = (int)((kernel + user - idle) * 100 / (kernel + user));
		pre_idleTime = idleTime;
		pre_kernelTime = kernelTime;
		pre_userTime = userTime;
		if (nCPUUseRate < 1)
			nCPUUseRate = iCPU;
		else if (nCPUUseRate >= 100)
			nCPUUseRate = 99;
		return nCPUUseRate;
	}
}
static void NormalizeTraySave()
{
	TraySave.AdpterName[ARRAYSIZE(TraySave.AdpterName) - 1] = '\0';
	TraySave.szTrafficOut[ARRAYSIZE(TraySave.szTrafficOut) - 1] = L'\0';
	TraySave.szTrafficIn[ARRAYSIZE(TraySave.szTrafficIn) - 1] = L'\0';
	TraySave.szTemperatureCPU[ARRAYSIZE(TraySave.szTemperatureCPU) - 1] = L'\0';
	TraySave.szTemperatureCPUUnit[ARRAYSIZE(TraySave.szTemperatureCPUUnit) - 1] = L'\0';
	TraySave.szTemperatureGPU[ARRAYSIZE(TraySave.szTemperatureGPU) - 1] = L'\0';
	TraySave.szTemperatureGPUUnit[ARRAYSIZE(TraySave.szTemperatureGPUUnit) - 1] = L'\0';
	TraySave.szUsageCPU[ARRAYSIZE(TraySave.szUsageCPU) - 1] = L'\0';
	TraySave.szUsageCPUUnit[ARRAYSIZE(TraySave.szUsageCPUUnit) - 1] = L'\0';
	TraySave.szUsageMEM[ARRAYSIZE(TraySave.szUsageMEM) - 1] = L'\0';
	TraySave.szUsageMEMUnit[ARRAYSIZE(TraySave.szUsageMEMUnit) - 1] = L'\0';
	TraySave.szDiskReadSec[ARRAYSIZE(TraySave.szDiskReadSec) - 1] = L'\0';
	TraySave.szDiskWriteSec[ARRAYSIZE(TraySave.szDiskWriteSec) - 1] = L'\0';
	TraySave.szDiskName[ARRAYSIZE(TraySave.szDiskName) - 1] = L'\0';
	TraySave.szPriceName1[ARRAYSIZE(TraySave.szPriceName1) - 1] = L'\0';
	TraySave.szPriceName2[ARRAYSIZE(TraySave.szPriceName2) - 1] = L'\0';
	TraySave.szPriceName3[ARRAYSIZE(TraySave.szPriceName3) - 1] = L'\0';
	TraySave.szPriceName4[ARRAYSIZE(TraySave.szPriceName4) - 1] = L'\0';
	TraySave.szOKXWeb[ARRAYSIZE(TraySave.szOKXWeb) - 1] = L'\0';
	TraySave.TraybarFont.lfFaceName[ARRAYSIZE(TraySave.TraybarFont.lfFaceName) - 1] = L'\0';
	TraySave.TipsFont.lfFaceName[ARRAYSIZE(TraySave.TipsFont.lfFaceName) - 1] = L'\0';
	// The low word is the display unit; the high word selects bits/bytes.
	// Validate them independently so saving another setting preserves both.
	const WORD trafficUnit = LOWORD(TraySave.iUnit);
	const WORD trafficBits = HIWORD(TraySave.iUnit);
	TraySave.iUnit = MAKELONG(trafficUnit <= 2 ? trafficUnit : 2, trafficBits <= 1 ? trafficBits : 0);
	if (TraySave.TraybarFontSize < -256 || TraySave.TraybarFontSize > 256 || TraySave.TraybarFontSize == 0)
		TraySave.TraybarFontSize = -14;
	if (TraySave.TipsFontSize < -256 || TraySave.TipsFontSize > 256 || TraySave.TipsFontSize == 0)
		TraySave.TipsFontSize = -14;
	for (int i = 0; i < ARRAYSIZE(TraySave.aMode); ++i)
	{
		if (TraySave.aMode[i] != ACCENT_DISABLED &&
			TraySave.aMode[i] != ACCENT_ENABLE_TRANSPARENTGRADIENT &&
			TraySave.aMode[i] != ACCENT_ENABLE_BLURBEHIND &&
			TraySave.aMode[i] != ACCENT_ENABLE_ACRYLICBLURBEHIND)
			TraySave.aMode[i] = ACCENT_DISABLED;
	}
	// dNumValues2[3] and [4] are reserved in the legacy raw config and now
	// hold the optional horizontal/vertical taskbar calibration offsets.
	LONG monitorOffsetX = (LONG)TraySave.dNumValues2[3];
	LONG monitorOffsetY = (LONG)TraySave.dNumValues2[4];
	if (monitorOffsetX < -kMonitorOffsetLimit || monitorOffsetX > kMonitorOffsetLimit)
		TraySave.dNumValues2[3] = 0;
	if (monitorOffsetY < -kMonitorOffsetLimit || monitorOffsetY > kMonitorOffsetLimit)
		TraySave.dNumValues2[4] = 0;
}

void ReadReg()//读取设置
{
	WCHAR savePath[32768] = {};
	HANDLE hFile = INVALID_HANDLE_VALUE;
	if (GetApplicationFilePath(szTraySave, savePath, ARRAYSIZE(savePath)))
		hFile = CreateFileW(savePath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hFile!= INVALID_HANDLE_VALUE)
	{
		TRAYSAVE loaded = TraySave;
		DWORD dwBytes = 0;
		if (ReadFile(hFile, &loaded, sizeof loaded, &dwBytes, NULL) &&
			dwBytes == sizeof loaded && loaded.Ver != 0 && loaded.Ver <= kTraySaveVersion)
		{
			TraySave = loaded;
		}
		CloseHandle(hFile);
	}
	// TrayS.dat is a raw struct for backwards compatibility.  A truncated or
	// hand-edited file can otherwise leave fixed-size strings unterminated and
	// make a later lstrlen/wsprintf walk past the structure.
	NormalizeTraySave();
	// Keep a corrupted/legacy value from creating a tight timer loop. The
	// previous default (11 ms) made Explorer redraw continuously on Win11.
	if (TraySave.FlushTime < 100 || TraySave.FlushTime > 5000)
		TraySave.FlushTime = 400;
	if (TraySave.iPos < 0 || TraySave.iPos > 2)
		TraySave.iPos = 1;
	if (TraySave.iMonitorSimple < 0 || TraySave.iMonitorSimple > 2)
		TraySave.iMonitorSimple = 0;
	if (TraySave.szDisk != L'\0' && (TraySave.szDisk < L'A' || TraySave.szDisk > L'Z') &&
		(TraySave.szDisk < L'a' || TraySave.szDisk > L'z'))
		TraySave.szDisk = L'\0';
	if (TraySave.szDisk >= L'a' && TraySave.szDisk <= L'z')
		TraySave.szDisk = (WCHAR)(TraySave.szDisk - L'a' + L'A');
}
void WriteReg()//写入设置
{
	TraySave.Ver = kTraySaveVersion;
	NormalizeTraySave();
	WCHAR savePath[32768] = {};
	HANDLE hFile = INVALID_HANDLE_VALUE;
	if (GetApplicationFilePath(szTraySave, savePath, ARRAYSIZE(savePath)))
		hFile = CreateFileW(savePath, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hFile!= INVALID_HANDLE_VALUE)
	{
		DWORD dwBytes = 0;
		if (WriteFile(hFile, &TraySave, sizeof TraySave, &dwBytes, NULL) && dwBytes == sizeof TraySave)
			FlushFileBuffers(hFile);
		CloseHandle(hFile);
	}
}
static void FinishMonitorCalibration(HWND hWnd)
{
	if (!gMonitorCalibrating)
		return;
	// ReleaseCapture synchronously sends WM_CAPTURECHANGED. Clear the flag
	// first so that message cannot save the same drag recursively.
	gMonitorCalibrating = FALSE;
	if (GetCapture() == hWnd)
		ReleaseCapture();
	UpdateMonitorOffsetControls(hSetting);
	WriteReg();
}

BOOL GetShellAllWnd(BOOL waitForShell = TRUE)
{
	HWND discoveredTray = NULL;
	const int retryCount = waitForShell ? 50 : 1;
	for (int retry = 0; retry < retryCount && !IsWindow(discoveredTray); ++retry)
	{
		discoveredTray = FindWindow(szShellTray, NULL);
		if (!IsWindow(discoveredTray) && waitForShell)
			Sleep(100);
	}
	// Keep the last usable handles while Explorer is between instances. The
	// next refresh can retry without turning a short shell restart into a null
	// handle state that prevents the monitor window from being repositioned.
	if (!IsWindow(discoveredTray))
		return FALSE;
	hTray = discoveredTray;
	hReBarWnd = NULL;
	hStartWnd = NULL;
	hTrayNotifyWnd = NULL;
	hTaskWnd = NULL;
	hTaskListWnd = NULL;
	hWin11UI = NULL;
	hTrayClockWnd = NULL;
	// Use descendant enumeration instead of assuming the historical direct
	// parent/child layout.  Explorer has inserted intermediary XAML hosts on
	// newer Windows builds, and FindWindowEx may miss the real task-list HWND.
	hReBarWnd = FindDescendantByClass(hTray, L"ReBarWindow32");
	hStartWnd = FindDescendantByClass(hTray, L"Start");
	hTrayNotifyWnd = FindDescendantByClass(hTray, L"TrayNotifyWnd");
	if (hReBarWnd)
		hTaskWnd = FindDescendantByClass(hReBarWnd, L"MSTaskSwWClass");
	// Some Explorer revisions remove or replace ReBarWindow32 while keeping
	// the task-list classes alive elsewhere in the same taskbar subtree.
	if (!hTaskWnd)
		hTaskWnd = FindDescendantByClass(hTray, L"MSTaskSwWClass");
	if (hTaskWnd)
		hTaskListWnd = FindDescendantByClass(hTaskWnd, L"MSTaskListWClass");
	if (hTaskWnd && !hTaskListWnd)
		hTaskListWnd = FindDescendantByClass(hTaskWnd, L"ToolbarWindow32");
	if (!hTaskListWnd)
		hTaskListWnd = FindDescendantByClass(hTray, L"MSTaskListWClass");
	if (!hTaskListWnd)
		hTaskListWnd = FindDescendantByClass(hTray, L"ToolbarWindow32");
	hWin11UI = FindDescendantByClass(hTray, L"Windows.UI.Composition.DesktopWindowContentBridge");
	if (hTrayNotifyWnd)
		hTrayClockWnd = FindDescendantByClass(hTrayNotifyWnd, L"TrayClockWClass");
/*
	if (hWin11UI)
	{
		if (TraySave.cMonitorColor[0] == 0 && !TraySave.bMonitorFloat)
			TraySave.cMonitorColor[0] = RGB(1, 2, 3);
	}
*/
	return TRUE;
}

// Display topology and per-monitor DPI changes can invalidate taskbar child
// HWNDs and cached overlay coordinates. Re-discover the shell without waiting
// on the UI thread, recalculate dimensions, then immediately run the normal
// placement path so an overlay hidden or left on a removed display can return.
static BOOL RefreshMonitorLayout(BOOL rediscoverShell, UINT dpi)
{
	if (rediscoverShell && !GetShellAllWnd(FALSE))
		return FALSE;
	if (!IsWindow(hTray))
		return FALSE;
	if (dpi == 0)
		dpi = pGetDpiForWindow(hTray);
	if (dpi != 0)
		iDPI = static_cast<int>(dpi);
	SetWH();
	if (TraySave.bMonitor)
		AdjustWindowPos();
	return TRUE;
}
void CloseTaskBar()
{
	if (IsWindow(hTaskBar))
		DestroyWindow(hTaskBar);
	// DestroyWindow is synchronous on the UI thread, but keep the shared
	// handles unambiguous for Explorer/theme rebuilds and for the worker's
	// refresh notifications.
	hTaskBar = NULL;
	if (IsWindow(hTaskTips))
		DestroyWindow(hTaskTips);
	if (IsWindow(hPrice))
		DestroyWindow(hPrice);
	if(IsWindow(hTime))
		DestroyWindow(hTime);	
}

// Keep the monitor window in the same windowing model as the taskbar that is
// currently detected.  Windows 11's XAML/composition taskbar cannot reliably
// composite a foreign child window, while the legacy taskbar expects the
// monitor to be a child of Shell_TrayWnd.  Explorer can rebuild this hierarchy
// while TrayS is running, so this is intentionally safe to call on every
// positioning pass.
static void ConfigureTaskBarWindowMode()
{
	if (!IsWindow(hTaskBar))
		return;
	if (ShouldHideMonitorForFullscreen())
	{
		ShowWindow(hTaskBar, SW_HIDE);
		return;
	}
	const BOOL embedInLegacyTaskbar = ShouldEmbedMonitorInLegacyTaskbar();
	LONG_PTR oldStyle = GetWindowLongPtr(hTaskBar, GWL_STYLE);
	LONG_PTR style = oldStyle;
	HWND desiredParent = embedInLegacyTaskbar ? hTray : NULL;
	HWND currentParent = GetParent(hTaskBar);
	if (embedInLegacyTaskbar)
	{
		style &= ~WS_POPUP;
		style |= WS_CHILD;
	}
	else
	{
		// A composition taskbar needs a real top-level popup so DWM can compose
		// the GDI surface. Change the window style before changing its parent,
		// which keeps USER's child/top-level invariants consistent.
		style &= ~WS_CHILD;
		style |= WS_POPUP;
	}
	if (style != oldStyle)
		SetWindowLongPtr(hTaskBar, GWL_STYLE, style);
	BOOL parentChanged = FALSE;
	if (currentParent != desiredParent)
	{
		SetLastError(ERROR_SUCCESS);
		SetParent(hTaskBar, desiredParent);
		parentChanged = GetLastError() == ERROR_SUCCESS;
	}

	LONG_PTR oldExStyle = GetWindowLongPtr(hTaskBar, GWL_EXSTYLE);
	LONG_PTR exStyle = oldExStyle;
	if (embedInLegacyTaskbar)
		exStyle &= ~WS_EX_TOPMOST;
	else
	{
		// SetWindowPos(HWND_TOPMOST) controls the current z-order, but a
		// composition/taskbar transition can recreate or reparent this dialog
		// and leave the extended style stale. Keep the requested topmost state
		// explicit so the setting survives those transitions and can be verified
		// by the window manager as well as by the next positioning pass.
		exStyle |= WS_EX_TOPMOST;
	}
	if (!TraySave.bMonitorFloat && (!bFullScreen || IsWin11ArgbTaskBar()))
		exStyle |= WS_EX_LAYERED;
	if (exStyle != oldExStyle)
		SetWindowLongPtr(hTaskBar, GWL_EXSTYLE, exStyle);
	const BOOL hasTopmostStyle = (oldExStyle & WS_EX_TOPMOST) != 0;
	const BOOL needsZOrderChange = embedInLegacyTaskbar ? hasTopmostStyle : !hasTopmostStyle;
	if (style != oldStyle || exStyle != oldExStyle || parentChanged ||
		needsZOrderChange)
	{
		SetLastError(ERROR_SUCCESS);
		HWND insertAfter = embedInLegacyTaskbar ?
			(needsZOrderChange ? HWND_NOTOPMOST : NULL) : HWND_TOPMOST;
		BOOL zOrderResult = SetWindowPos(hTaskBar, insertAfter, 0, 0, 0, 0,
			SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED |
			(embedInLegacyTaskbar && !needsZOrderChange ? SWP_NOZORDER : 0));
		if (!zOrderResult)
			TraySRuntimeLogFormat(L"TaskBar zorder configure failed hwnd=%p err=%lu",
				hTaskBar, GetLastError());
	}
	if (style != oldStyle || parentChanged)
	{
		otleft = ottop = otwidth = otheight = -1;
	}
	if (!TraySave.bMonitorFloat && !bFullScreen && !IsWin11ArgbTaskBar())
	{
		// Win11's XAML taskbar does not expose a stable GDI pixel to sample.
		// Use a reserved near-black key that TrayBarProc also paints exactly;
		// sampling the taskbar here can produce a black opaque rectangle when
		// DWM changes the composition surface between timer ticks.
		COLORREF colorKey = hWin11UI != NULL ? RGB(0, 0, 1) : GetWindowPixel(hTray);
		ApplyTaskBarColorKey(colorKey);
	}
	else if (IsWin11ArgbTaskBar())
	{
		// SetLayeredWindowAttributes permanently switches a layered HWND to
		// color-key mode.  If Explorer briefly loses the XAML bridge and then
		// restores it, the same HWND would otherwise make every later
		// UpdateLayeredWindow call fail with ERROR_INVALID_PARAMETER (87).
		ResetTaskBarLayeredSurfaceForArgb();
	}
}

void OpenTimeDlg()
{
	if (!IsWindow(hTime) && TraySave.bSecond)
	{
		
		if (!hWin11UI)
		{
			hTime = ::CreateDialog(hInst, MAKEINTRESOURCE(IDD_TIME), NULL, (DLGPROC)TimeProc);
			if (hTime && hTrayClockWnd)
				SetParent(hTime, hTrayClockWnd);
		}
		else
		{
			hTime = ::CreateDialog(hInst, MAKEINTRESOURCE(IDD_TIME), NULL, (DLGPROC)TimeProc);
			if (!hTime)
				return;
			SetWindowLongPtr(hTime, GWL_EXSTYLE, GetWindowLongPtr(hTime, GWL_EXSTYLE) | WS_EX_LAYERED|WS_EX_TRANSPARENT);
/*
			if(bThemeMode&&rovi.dwBuildNumber>22000)
				SetLayeredWindowAttributes(hTime, RGB(254,254,255), 0, LWA_COLORKEY);
			else
*/
				SetLayeredWindowAttributes(hTime, RGB(0, 0, 1), 0, LWA_COLORKEY);
			if (hTray)
				SetParent(hTime, hTray);
		}
		if (hTime)
			ShowWindow(hTime, SW_SHOW);
	}
}

void OpenTaskBar()
{
	RefreshBorderlessFullscreenState();
	if (ShouldHideMonitorForFullscreen())
		return;
	if (IsWindow(hTaskBar) == FALSE)
	{		
		if (TraySave.cMonitorColor[0] == RGB(1, 2, 3))
			TraySave.cMonitorColor[0] = RGB(0,0,1);
		hTaskBar = ::CreateDialog(hInst, MAKEINTRESOURCE(IDD_TASKBAR), NULL, (DLGPROC)TaskBarProc);
		if (hTaskBar)
		{			
			if (TraySave.bMonitorFloat || (bFullScreen && !IsWin11ArgbTaskBar()) ||
				(rovi.dwBuildNumber <= 25000 && TraySave.bTrayStyle) ||
				(rovi.dwMajorVersion == 6 && rovi.dwMinorVersion == 1))
			{
				if (TraySave.cMonitorColor[0] == RGB(0,0,1) || TraySave.cMonitorColor[0] == 0)
				{
					bShadow = TRUE;
					TraySave.bMonitorFuse = TRUE;
				}
				else
					bShadow = FALSE;
			}
			else
			{
				bShadow = FALSE;
				TraySave.bMonitorFuse = FALSE;
				if (TraySave.cMonitorColor[0] == 0)
					TraySave.cMonitorColor[0] = RGB(0, 0, 1);

/*
					if (bThemeMode)
						SetLayeredWindowAttributes(hTaskBar, RGB(222, 222, 223), 128, LWA_COLORKEY | LWA_ALPHA);
					else
						SetLayeredWindowAttributes(hTaskBar, RGB(0, 0, 1), 128, LWA_COLORKEY | LWA_ALPHA);
*/				
//				else
//					SetParent(hTaskBar, GetForegroundWindow());
			}
			if (IsWin11ArgbTaskBar())
			{
				// Do not use the legacy shadow/fuse background on the Win11
				// composition overlay. It reads visually as a black rectangle
				// around the text when the taskbar itself is translucent.
				bShadow = FALSE;
				TraySave.bMonitorFuse = FALSE;
			}
			// Configure before the first position calculation.  In particular, the
			// Win11 composition path must remain a top-level popup; making it a
			// Shell_TrayWnd child leaves a hit-testable but invisible GDI surface.
			ConfigureTaskBarWindowMode();
			SetWH();
			if (!TraySave.bMonitorFuse && TraySave.bMonitorFloat)
			{
			}
			else if (hWin11UI == NULL)
				SetWindowCompositionAttribute(hTaskBar, ACCENT_ENABLE_TRANSPARENT, 0x00111111);
			ShowWindow(hTaskBar, ShouldHideMonitorForFullscreen() ? SW_HIDE : SW_SHOW);
			// Layered/composition popups do not always receive an initial paint
			// after Explorer attaches them to the taskbar.  Force the first frame
			// here so the monitor is visible before the pointer enters its bounds.
			InvalidateRect(hTaskBar, NULL, TRUE);
			UpdateWindow(hTaskBar);
			if (IsWin11ArgbTaskBar() && !ShouldHideMonitorForFullscreen())
				SetWindowPos(hTaskBar, HWND_TOPMOST, 0, 0, 0, 0,
					SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
			if (TraySave.bMonitorTransparent&&TraySave.bMonitorFloat)
				SetWindowLongPtr(hTaskBar, GWL_EXSTYLE, GetWindowLongPtr(hTaskBar, GWL_EXSTYLE) |WS_EX_LAYERED |WS_EX_TRANSPARENT);
			SetTimer(hTaskBar, 3, 1000, NULL);
			//			SetTimer(hTaskBar, 6, 100, NULL);
		}
	}
}
////////////////////////////////////////////获取CPU温度
static DWORD TemperatureForDisplay(float value)
{
	// LHM is an optional third-party boundary.  Reject NaN/inf and physically
	// implausible values before converting to the DWORD fields shared with the
	// UI; a float-to-integer conversion outside the representable range is
	// undefined behaviour.
	if (!std::isfinite(value) || value < 0.0f || value > 255.0f)
		return 0;
	return static_cast<DWORD>(value + 0.5f);
}

int GetCpuTemp(DWORD Core, DWORD* secondaryTemperature = NULL, DWORD* hddTemperature = NULL,
	BOOL allowAcpiFallback = TRUE)
{
	UNREFERENCED_PARAMETER(Core);
	if (secondaryTemperature)
		*secondaryTemperature = 0;
	if (hddTemperature)
		*hddTemperature = 0;
	// PawnIO is not accessible to the normal tray UI token. A narrowly scoped,
	// per-user broker runs from a protected Program Files directory and returns
	// only the latest CPU temperature through a read/write mapping secured to
	// this user's SID.
	if (!g_runningCpuSensorBroker)
	{
		DWORD brokerTemperature = 0;
		DWORD brokerError = ERROR_SUCCESS;
		BOOL brokerStateFresh = TryReadCpuSensorBrokerState(&brokerTemperature, &brokerError);
		if (brokerStateFresh)
		{
			// Old broker builds could publish an ACPI fallback (often a static 28 C)
			// while reporting that PawnIO was missing. A displayed temperature is
			// valid only when the broker reports a successful hardware probe too.
			return IsCpuSensorBrokerSampleUsable(brokerTemperature, brokerError) ?
				static_cast<int>(brokerTemperature) : 0;
		}
		// An installed broker can disappear independently of the tray process
		// (for example after a missed logon trigger or a transient LHM failure).
		// Restart it in the background without asking for elevation again. The
		// restart is throttled and never replaces the explicit one-time UAC path.
		MaybeRestartCpuSensorBroker();
		// Once the protected task exists, an unavailable/stale mapping means the
		// hardware provider is not ready. Do not replace it with an ACPI thermal
		// zone, which is often a stable ambient value such as 28 C and is not the
		// CPU package temperature the user enabled.
		if (g_cpuSensorBrokerTaskInstalled)
			return 0;
	}
	// Prefer the CPU's own package sensor when the managed backend is available.
	// ACPI thermal zones are a fallback and may describe a different component.
	if (hOHMA && GetTemperature)
	{
		float fCpu = -1.0f, fHdd = -1.0f, fGpu = -1.0f, fCpuPackge = -1.0f;
		int n = -1;
		if (TraySave.szDisk != L'\0')
		{
			n=GetPhysicalDriveFromPartitionLetter(TraySave.szDisk);
		}
		if (GetTemperature)
			GetTemperature(&fCpu,&fGpu,NULL,&fHdd,n,&fCpuPackge);
		if (hddTemperature)
			*hddTemperature = TemperatureForDisplay(fHdd);
		if (secondaryTemperature)
		{
			DWORD gpuTemperature = TemperatureForDisplay(fGpu);
			DWORD packageTemperature = TemperatureForDisplay(fCpuPackge);
			*secondaryTemperature = gpuTemperature != 0 ? gpuTemperature : packageTemperature;
		}
		DWORD cpuTemperature = TemperatureForDisplay(fCpu);
		InterlockedExchange(&g_localCpuHardwareSampleTick,
			cpuTemperature != 0 ? static_cast<LONG>(GetTickCount()) : 0);
		if (cpuTemperature != 0)
			return cpuTemperature <= INT_MAX ? (int)cpuTemperature : 0;
	}
	// The elevated CPU sensor broker must never publish an ACPI thermal-zone
	// value as if it were a CPU package reading.  ACPI zones frequently expose
	// a stable ambient/chassis value (for example 28 C) even when PawnIO/LHM is
	// unavailable.  Keep that fallback for the normal UI, where it is explicitly
	// documented as a Windows thermal-zone fallback, but disable it for the
	// broker's hardware-only publication path.
	return allowAcpiFallback ? GetAcpiCpuTemperature() : 0;
}

static void PublishTemperatureSample(DWORD cpuTemperature, DWORD secondaryTemperature,
	DWORD hddTemperature)
{
	if (!TrayData)
		return;
	// Restarting the protected broker can take a few seconds while LHM opens
	// the CPU backend. Keep the last good CPU value during that bounded gap so
	// a transient task restart does not flash the display back to "--". The
	// value expires after 15 seconds, after which a genuinely unavailable
	// sensor is shown as unavailable again.
	static DWORD lastValidCpuTemperature = 0;
	static DWORD lastValidCpuTick = 0;
	const DWORD now = GetTickCount();
	if (cpuTemperature != 0)
	{
		lastValidCpuTemperature = cpuTemperature;
		lastValidCpuTick = now;
	}
	else if (lastValidCpuTemperature != 0 && lastValidCpuTick != 0 &&
		static_cast<DWORD>(now - lastValidCpuTick) <= 15000)
	{
		cpuTemperature = lastValidCpuTemperature;
	}
	// Publish only after every provider has finished sampling. The paint thread
	// reads this shared structure concurrently; clearing it before a slow sensor
	// call made the display alternate between a valid reading and "--" each poll.
	InterlockedExchange(reinterpret_cast<volatile LONG*>(&TrayData->iTemperature1),
		static_cast<LONG>(cpuTemperature));
	InterlockedExchange(reinterpret_cast<volatile LONG*>(&TrayData->iTemperature2),
		static_cast<LONG>(secondaryTemperature));
	InterlockedExchange(reinterpret_cast<volatile LONG*>(&TrayData->iHddTemperature),
		static_cast<LONG>(hddTemperature));
	static LONG lastPublishedTemperatureLogTick = 0;
	LONG logTick = static_cast<LONG>(now);
	LONG previous = InterlockedCompareExchange(&lastPublishedTemperatureLogTick, logTick, 0);
	if (previous == 0 || static_cast<DWORD>(logTick - previous) >= 10000)
	{
		InterlockedExchange(&lastPublishedTemperatureLogTick, logTick);
		TraySRuntimeLogFormat(L"CPU temperature: published tray sample cpu=%lu secondary=%lu hdd=%lu",
			cpuTemperature, secondaryTemperature, hddTemperature);
	}
}
//////////////////////////////////////////////////载入温度DLL
static DWORD g_pawnIoProbeError = ERROR_SUCCESS;

static BOOL IsPawnIoDeviceAvailable()
{
	// Probe only the already-running PawnIO device. TrayS never installs or
	// starts the driver; if it is absent or inaccessible, ACPI remains the
	// temperature source and the managed monitor is not loaded.
	// Match LHM's FileAccess.ReadWrite (0x3). The official driver still requires
	// an elevated token; changing the requested rights cannot bypass its ACL.
	HANDLE device = CreateFileW(L"\\\\?\\GLOBALROOT\\Device\\PawnIO",
		FILE_READ_DATA | FILE_WRITE_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
		NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (device == INVALID_HANDLE_VALUE)
	{
		g_pawnIoProbeError = GetLastError();
		if (g_pawnIoProbeError == ERROR_ACCESS_DENIED)
			TraySRuntimeLog(L"CPU temperature: PawnIO access denied in the tray UI; authorize the protected sensor broker once in settings.");
		else
			TraySRuntimeLogFormat(L"CPU temperature: PawnIO device unavailable, error=%lu", g_pawnIoProbeError);
		return FALSE;
	}
	g_pawnIoProbeError = ERROR_SUCCESS;
	CloseHandle(device);
	return TRUE;
}

static BOOL HasCpuTemperatureDisplayRow(BOOL hasAcpiTemperaturePath,
	BOOL hasLocalHardwareMonitor, BOOL hasCpuSensorBrokerTask)
{
	// bRing0 is a legacy layout flag. The protected broker counts as a CPU
	// source even though the unelevated tray process cannot open PawnIO itself.
	return hasAcpiTemperaturePath || hasLocalHardwareMonitor || hasCpuSensorBrokerTask;
}

static void RefreshCpuSensorBrokerSetupState(BOOL taskInstalled)
{
	if (!g_cpuSensorBrokerSetupInProgress)
		return;
	BOOL setupFinished = g_cpuSensorBrokerSetupProcess ?
		WaitForSingleObject(g_cpuSensorBrokerSetupProcess, 0) != WAIT_TIMEOUT : taskInstalled;
	if (setupFinished)
	{
		if (g_cpuSensorBrokerSetupProcess)
		{
			CloseHandle(g_cpuSensorBrokerSetupProcess);
			g_cpuSensorBrokerSetupProcess = NULL;
		}
		g_cpuSensorBrokerSetupInProgress = FALSE;
	}
}

static LPCWSTR GetCpuSensorBrokerStatusText(BOOL taskInstalled, BOOL sampleFresh,
	DWORD temperatureC, DWORD lastError, BOOL needsRepair)
{
	if (!taskInstalled)
		return NULL;
	// Until the protected binary is current, its published error and value may
	// reflect stale code. Ask the user to repair that trusted reader first.
	if (needsRepair)
		return L"CPU：后台需更新";
	if (sampleFresh && (lastError == ERROR_FILE_NOT_FOUND || lastError == ERROR_PATH_NOT_FOUND))
		return L"CPU：需安装 PawnIO";
	if (sampleFresh && lastError == ERROR_ACCESS_DENIED)
		return L"CPU：后台权限异常";
	if (sampleFresh && IsCpuSensorBrokerSampleUsable(temperatureC, lastError))
		return L"CPU：硬件已读";
	return sampleFresh ? L"CPU：后台无读数" : L"CPU：后台启动中";
}

static void UpdateCpuTemperatureStatus(HWND dialog)
{
	ReapPawnIoSetupWorker();
	LPCWSTR status = L"CPU：未开启";
	const LONG setupPhase = InterlockedCompareExchange(&g_pawnIoSetupPhase, 0, 0);
	const DWORD setupError = static_cast<DWORD>(InterlockedCompareExchange(&g_pawnIoSetupError, 0, 0));
	const BOOL pawnIoSetupBusy = IsPawnIoSetupInProgress();
	const BOOL pawnIoMissing = IsPawnIoMissingError(g_pawnIoProbeError);
	DWORD brokerTemperature = 0;
	DWORD brokerError = ERROR_SUCCESS;
	BOOL brokerTaskInstalled = IsCpuSensorBrokerTaskInstalled();
	BOOL brokerHasFreshSample = TryReadCpuSensorBrokerState(&brokerTemperature, &brokerError);
	BOOL hasAcpiTemperaturePath = HasAcpiTemperaturePath();
	RefreshCpuSensorBrokerSetupState(brokerTaskInstalled);
	if (TraySave.bMonitorTemperature && brokerTaskInstalled && !bRing0)
	{
		bRing0 = TRUE;
		SetWH();
		AdjustWindowPos();
	}
	AcquireSRWLockShared(&g_temperatureLock);
	if (TraySave.bMonitorTemperature)
	{
		LPCWSTR brokerStatus = GetCpuSensorBrokerStatusText(brokerTaskInstalled,
			brokerHasFreshSample, brokerTemperature, brokerError, g_cpuSensorBrokerTaskNeedsRepair);
		if (pawnIoSetupBusy)
			status = setupPhase == PAWNIO_SETUP_DOWNLOADING ? L"CPU：正在下载驱动" :
				(setupPhase == PAWNIO_SETUP_VERIFYING ? L"CPU：正在校验驱动" :
				(setupPhase == PAWNIO_SETUP_AUTHORIZING ? L"CPU：等待管理员授权" : L"CPU：正在安装驱动"));
		else if (setupPhase == PAWNIO_SETUP_FINISHED && setupError == ERROR_SUCCESS_REBOOT_REQUIRED)
			status = L"CPU：驱动需要重启";
		else if (pawnIoMissing)
			status = !IsPawnIoSetupSupported() ? L"CPU：驱动安装仅限 x64" :
				(setupPhase == PAWNIO_SETUP_FINISHED && setupError != ERROR_SUCCESS ?
				(setupError == ERROR_CANCELLED ? L"CPU：安装已取消" : L"CPU：驱动安装未完成") : L"CPU：需安装 PawnIO");
		else if (brokerStatus)
			status = brokerStatus;
		else if (g_cpuSensorBrokerSetupInProgress)
			status = L"CPU：正在授权";
		else if (hOHMA && GetTemperature)
			status = HasFreshLocalCpuHardwareSample() ? L"CPU：硬件已读" : L"CPU：硬件无读数";
		else if (hasAcpiTemperaturePath)
			status = L"CPU：Windows 热区";
		else if (g_pawnIoProbeError == ERROR_ACCESS_DENIED)
			status = L"CPU：需要一次授权";
		else if (g_pawnIoProbeError == ERROR_FILE_NOT_FOUND || g_pawnIoProbeError == ERROR_PATH_NOT_FOUND)
			status = L"CPU：需安装 PawnIO";
		else
			status = L"CPU：暂无可用读数";
	}
	ReleaseSRWLockShared(&g_temperatureLock);
	SetDlgItemTextW(dialog, IDC_LABEL_CPU_TEMPERATURE_STATUS, status);
	const BOOL brokerNeedsRepair = brokerTaskInstalled && g_cpuSensorBrokerTaskNeedsRepair;
	SetDlgItemTextW(dialog, IDC_BUTTON_CPU_TEMPERATURE_ENABLE,
		pawnIoSetupBusy ? L"处理中..." :
		(pawnIoMissing ? L"下载安装" :
		(g_cpuSensorBrokerSetupInProgress ? L"处理中..." :
		(brokerNeedsRepair ? L"修复一次" :
		(brokerTaskInstalled ? L"后台已装" : L"授权一次")))));
	EnableWindow(GetDlgItem(dialog, IDC_BUTTON_CPU_TEMPERATURE_ENABLE),
		(pawnIoMissing || !brokerTaskInstalled || brokerNeedsRepair) &&
		!g_cpuSensorBrokerSetupInProgress && !pawnIoSetupBusy &&
		(!pawnIoMissing || IsPawnIoSetupSupported()));
	// Keep the open settings page in sync with samples that arrive after DLL
	// initialization or after the one-time elevated installer has exited.
	if (pawnIoSetupBusy || g_cpuSensorBrokerSetupInProgress || TraySave.bMonitorTemperature)
		SetTimer(dialog, 4, (pawnIoSetupBusy || g_cpuSensorBrokerSetupInProgress) ? 1000 : 3000, NULL);
	static LPCWSTR lastStatus = NULL;
	static BOOL lastRepairState = FALSE;
	if (!lastStatus || wcscmp(lastStatus, status) != 0 || lastRepairState != brokerNeedsRepair)
	{
		lastStatus = status;
		lastRepairState = brokerNeedsRepair;
		TraySRuntimeLogFormat(L"CPU temperature: settings status=%ls taskInstalled=%d needsRepair=%d",
			status, brokerTaskInstalled, brokerNeedsRepair);
	}
}

static void FreeTemperatureDLLUnlocked();

void LoadTemperatureDLL()
{
	AcquireSRWLockExclusive(&g_temperatureLock);
	InterlockedExchange(&g_localCpuHardwareSampleTick, 0);
	if (hOHMA || hNVDLL || hATIDLL || hThermalPDH || hThermalQuery)
	{
		FreeTemperatureDLLUnlocked();
	}
	// Do not use TrayS's removed WinRing0 path or install a driver. LHM 0.9.6
	// contains the PawnIO backend and supports Zen 5. Load it only when the
	// PawnIO device is already present and accessible; otherwise the Windows/
	// ACPI path remains the safe fallback.
	bRing0 = FALSE;
	GetTemperature = NULL;
	bLhmDisabled = !IsPawnIoDeviceAvailable();
	// Initialise the safe ACPI path before deciding the UI layout. Failure is
	// harmless and means that this machine exposes no usable thermal zone.
	AcquireSRWLockExclusive(&g_thermalPdhLock);
	thermalProbeAttempted = FALSE;
	BOOL hasAcpiTemperaturePath = EnsureThermalQueryUnlocked();
	ReleaseSRWLockExclusive(&g_thermalPdhLock);
	// PawnIO is an external prerequisite for the LHM CPU backend. Merely
	// probing its device above does not change driver or service state.
	if (!bLhmDisabled)
	{
		hOHMA = LoadApplicationLibrarySafe(L"OpenHardwareMonitorApi.dll");
		if (!hOHMA)
			TraySRuntimeLogFormat(L"CPU temperature: monitor DLL load failed, error=%lu", GetLastError());
	}
	if (hOHMA)
	{
		GetTemperature = (pfnGetTemperature) GetProcAddress(hOHMA, "GetTemperature");
		if (!GetTemperature)
		{
			FreeLibrary(hOHMA);
			hOHMA = NULL;
		}
	}
	// bRing0 is retained as the legacy two-row temperature-layout flag. It now
	// means that either the safe ACPI path or the available managed sensor path
	// can provide a CPU/package sample; it never means a driver was installed.
	const BOOL hasCpuSensorBrokerTask = IsCpuSensorBrokerTaskInstalled();
	bRing0 = HasCpuTemperatureDisplayRow(hasAcpiTemperaturePath,
		hOHMA != NULL && GetTemperature != NULL, hasCpuSensorBrokerTask);
#ifdef _WIN64
	hNVDLL = LoadSystemLibrarySafe(L"nvapi64.dll");
#else
	hNVDLL = LoadSystemLibrarySafe(L"nvapi.dll");
#endif
	if (hNVDLL)
	{
		NvAPI_QueryInterface = (NvAPI_QueryInterface_t)GetProcAddress(hNVDLL, "nvapi_QueryInterface");
		if (NvAPI_QueryInterface)
		{
			NvAPI_Initialize_t NvAPI_Initialize = (NvAPI_Initialize_t)NvAPI_QueryInterface(ID_NvAPI_Initialize);
			NvAPI_Unload = (NvAPI_Unload_t)NvAPI_QueryInterface(ID_NvAPI_Unload);
			NvAPI_EnumPhysicalGPUs_t NvAPI_EnumPhysicalGPUs = (NvAPI_EnumPhysicalGPUs_t)NvAPI_QueryInterface(ID_NvAPI_EnumPhysicalGPUs);
			NvAPI_GPU_GetThermalSettings = (NvAPI_GPU_GetThermalSettings_t)NvAPI_QueryInterface(ID_NvAPI_GPU_GetThermalSettings);
			if (NvAPI_Initialize != NULL && NvAPI_EnumPhysicalGPUs != NULL && NvAPI_GPU_GetThermalSettings != NULL)
			{
				if (NvAPI_Initialize() == 0)
				{
					g_nvapiInitialized = TRUE;
					for (NvU32 PhysicalGpuIndex = 0; PhysicalGpuIndex < NVAPI_MAX_PHYSICAL_GPUS; PhysicalGpuIndex++)
					{
						hPhysicalGpu[PhysicalGpuIndex] = 0;
					}
					NvU32 physicalGpuCount = 0;
					if (NvAPI_EnumPhysicalGPUs(hPhysicalGpu, &physicalGpuCount) != 0)
						physicalGpuCount = 0;
					if (physicalGpuCount > static_cast<NvU32>(NVAPI_MAX_PHYSICAL_GPUS))
						physicalGpuCount = static_cast<NvU32>(NVAPI_MAX_PHYSICAL_GPUS);
				}
				else
				{
					FreeLibrary(hNVDLL);
					hNVDLL = NULL;
				}
			}
			else
			{
				FreeLibrary(hNVDLL);
				hNVDLL = NULL;
			}
		}
		else
		{
			FreeLibrary(hNVDLL);
			hNVDLL = NULL;
		}
	}
#ifdef _WIN64
	hATIDLL = LoadSystemLibrarySafe(L"atiadlxx.dll");
#else
	hATIDLL = LoadSystemLibrarySafe(L"atiadlxy.dll");
#endif
	if (hATIDLL)
	{
		ADL_Main_Control_Create = (ADL_MAIN_CONTROL_CREATE)GetProcAddress(hATIDLL, "ADL_Main_Control_Create");
		ADL_Main_Control_Destroy = (ADL_MAIN_CONTROL_DESTROY)GetProcAddress(hATIDLL, "ADL_Main_Control_Destroy");
		ADL_Adapter_NumberOfAdapters_Get = (ADL_ADAPTER_NUMBER_OF_ADAPTERS_GET)GetProcAddress(hATIDLL, "ADL_Adapter_NumberOfAdapters_Get");
		ADL_Adapter_Active_Get = (ADL_ADAPTER_ACTIVE_GET)GetProcAddress(hATIDLL, "ADL_Adapter_Active_Get");
		ADL_Overdrive5_Temperature_Get = (ADL_OVERDRIVE5_TEMPERATURE_GET)GetProcAddress(hATIDLL, "ADL_Overdrive5_Temperature_Get");
		if (NULL != ADL_Main_Control_Create && NULL != ADL_Main_Control_Destroy)
		{
			if (ADL_OK != ADL_Main_Control_Create(ADL_Main_Memory_Alloc, 1))
			{
				FreeLibrary(hATIDLL);
				hATIDLL = NULL;
			}
		}
		else
		{
			FreeLibrary(hATIDLL);
			hATIDLL = NULL;
		}
	}
	ReleaseSRWLockExclusive(&g_temperatureLock);
}
///////////////////////////////////释放温度DLL
static void FreeTemperatureDLLUnlocked()
{
	AcquireSRWLockExclusive(&g_thermalPdhLock);
	CloseThermalQueryUnlocked();
	ReleaseSRWLockExclusive(&g_thermalPdhLock);
	if (hATIDLL)
	{
		if (ADL_Main_Control_Destroy)
			ADL_Main_Control_Destroy();
		FreeLibrary(hATIDLL);
		hATIDLL = NULL;
	}
	ADL_Main_Control_Create = NULL;
	ADL_Main_Control_Destroy = NULL;
	ADL_Adapter_NumberOfAdapters_Get = NULL;
	ADL_Adapter_Active_Get = NULL;
	ADL_Overdrive5_Temperature_Get = NULL;
	if (hNVDLL)
	{
		// NvAPI_Initialize increments the driver's reference count. Pair it
		// with NvAPI_Unload before dropping the module handle so repeated
		// temperature-monitor toggles do not retain driver state.
		if (g_nvapiInitialized && NvAPI_Unload)
			NvAPI_Unload();
		FreeLibrary(hNVDLL);
		hNVDLL = NULL;
	}
	g_nvapiInitialized = FALSE;
	NvAPI_QueryInterface = NULL;
	NvAPI_Unload = NULL;
	NvAPI_GPU_GetThermalSettings = NULL;
	for (DWORD i = 0; i < NVAPI_MAX_PHYSICAL_GPUS; ++i)
		hPhysicalGpu[i] = NULL;
	if (hOHMA)
	{
		FreeLibrary(hOHMA);
		hOHMA = NULL;
	}
	bRing0 = FALSE;
	GetTemperature = NULL;
}
void FreeTemperatureDLL()
{
	AcquireSRWLockExclusive(&g_temperatureLock);
	FreeTemperatureDLLUnlocked();
	ReleaseSRWLockExclusive(&g_temperatureLock);
}
///////////////////////////////////////////////打开读取设置
void OpenSetting()
{
    TraySRuntimeLog(L"OpenSetting enter");
    bSetting = FALSE;
	if (IsWindow(hSetting))
	{
		// The settings dialog is modeless.  A previous invocation may have
		// left it hidden or minimized (for example after Explorer rebuilt the
		// taskbar), so merely activating the HWND is not enough to make it
		// visible again.  Restore the complete show/activation state every time.
		if (IsIconic(hSetting))
			ShowWindow(hSetting, SW_RESTORE);
		ShowWindow(hSetting, SW_SHOWNORMAL);
		BringWindowToTop(hSetting);
		SetForegroundWindow(hSetting);
        SetActiveWindow(hSetting);
        TraySRuntimeLog(L"OpenSetting reused existing dialog");
        return;
    }
    SetLastError(ERROR_SUCCESS);
    hSetting = ::CreateDialog(hInst, MAKEINTRESOURCE(IDD_SETTING), NULL, (DLGPROC)SettingProc);
    if (!hSetting)
    {
        wchar_t errorText[128] = {};
        wsprintfW(errorText, L"CreateDialog(IDD_SETTING) failed err=%lu", GetLastError());
        TraySRuntimeLog(errorText);
        return;
    }
    TraySRuntimeLog(L"CreateDialog succeeded");
    bSetting = TRUE;
	SendMessage(hSetting, WM_SETICON, ICON_BIG, (LPARAM)(HICON)iMain);
	SendMessage(hSetting, WM_SETICON, ICON_SMALL, (LPARAM)(HICON)iMain);
	CheckRadioButton(hSetting, IDC_RADIO_NORMAL, IDC_RADIO_MAXIMIZE, IDC_RADIO_NORMAL);
	iProject = iWindowMode;
	if (iProject == 0)
		CheckRadioButton(hSetting, IDC_RADIO_NORMAL, IDC_RADIO_MAXIMIZE, IDC_RADIO_NORMAL);
	else
		CheckRadioButton(hSetting, IDC_RADIO_NORMAL, IDC_RADIO_MAXIMIZE, IDC_RADIO_MAXIMIZE);
	if (TraySave.aMode[iProject] == ACCENT_DISABLED)
		CheckRadioButton(hSetting, IDC_RADIO_DEFAULT, IDC_RADIO_ACRYLIC, IDC_RADIO_DEFAULT);
	else if (TraySave.aMode[iProject] == ACCENT_ENABLE_TRANSPARENTGRADIENT)
		CheckRadioButton(hSetting, IDC_RADIO_DEFAULT, IDC_RADIO_ACRYLIC, IDC_RADIO_TRANSPARENT);
	else if (TraySave.aMode[iProject] == ACCENT_ENABLE_BLURBEHIND)
		CheckRadioButton(hSetting, IDC_RADIO_DEFAULT, IDC_RADIO_ACRYLIC, IDC_RADIO_BLURBEHIND);
	else if (TraySave.aMode[iProject] == ACCENT_ENABLE_ACRYLICBLURBEHIND)
		CheckRadioButton(hSetting, IDC_RADIO_DEFAULT, IDC_RADIO_ACRYLIC, IDC_RADIO_ACRYLIC);
	if (TraySave.iPos == 0)
		CheckRadioButton(hSetting, IDC_RADIO_LEFT, IDC_RADIO_RIGHT, IDC_RADIO_LEFT);
	else if (TraySave.iPos == 1)
		CheckRadioButton(hSetting, IDC_RADIO_LEFT, IDC_RADIO_RIGHT, IDC_RADIO_CENTER);
	else if (TraySave.iPos == 2)
		CheckRadioButton(hSetting, IDC_RADIO_LEFT, IDC_RADIO_RIGHT, IDC_RADIO_RIGHT);
	if (hWin11UI)
	{
		EnableWindow(GetDlgItem(hSetting, IDC_RADIO_LEFT), FALSE);
		EnableWindow(GetDlgItem(hSetting, IDC_RADIO_CENTER), FALSE);
		EnableWindow(GetDlgItem(hSetting, IDC_RADIO_RIGHT), FALSE);
//		EnableWindow(GetDlgItem(hSetting, IDC_CHECK_TOPMOST), TRUE);
	}
	if (LOWORD(TraySave.iUnit) == 0)
		CheckRadioButton(hSetting, IDC_RADIO_AUTO, IDC_RADIO_MB, IDC_RADIO_AUTO);
	else if (LOWORD(TraySave.iUnit) == 1)
		CheckRadioButton(hSetting, IDC_RADIO_AUTO, IDC_RADIO_MB, IDC_RADIO_KB);
	else if (LOWORD(TraySave.iUnit) == 2)
		CheckRadioButton(hSetting, IDC_RADIO_AUTO, IDC_RADIO_MB, IDC_RADIO_MB);
	if (HIWORD(TraySave.iUnit) == 0)
		CheckRadioButton(hSetting, IDC_RADIO_BYTE, IDC_RADIO_BIT, IDC_RADIO_BYTE);
	else
		CheckRadioButton(hSetting, IDC_RADIO_BYTE, IDC_RADIO_BIT, IDC_RADIO_BIT);
	CheckDlgButton(hSetting, IDC_CHECK_TRAYICON, TraySave.bTrayIcon);
	CheckDlgButton(hSetting, IDC_CHECK_MONITOR, TraySave.bMonitor);
	CheckDlgButton(hSetting, IDC_CHECK_TRAY_STYLE, TraySave.bTrayStyle);
	CheckDlgButton(hSetting, IDC_CHECK_TRAFFIC, TraySave.bMonitorTraffic);
	CheckDlgButton(hSetting, IDC_CHECK_MONITOR_UPDOWN, TraySave.bMonitorTrafficUpDown);
	CheckDlgButton(hSetting, IDC_CHECK_TEMPERATURE, TraySave.bMonitorTemperature);
	CheckDlgButton(hSetting, IDC_CHECK_USAGE, TraySave.bMonitorUsage);
	CheckDlgButton(hSetting, IDC_CHECK_DISK, TraySave.bMonitorDisk);
	CheckDlgButton(hSetting, IDC_CHECK_PRICE, TraySave.bMonitorPrice);
	CheckDlgButton(hSetting, IDC_CHECK_SOUND, TraySave.bSound);
	CheckDlgButton(hSetting, IDC_CHECK_MONITOR_PDH, TraySave.bMonitorPDH);
	CheckDlgButton(hSetting, IDC_CHECK_MONITOR_SIMPLE, TraySave.iMonitorSimple);
	CheckDlgButton(hSetting, IDC_CHECK_MONITOR_LEFT, TraySave.bMonitorLeft);
	CheckDlgButton(hSetting, IDC_CHECK_MONITOR_NEAR, TraySave.bNear);
	CheckDlgButton(hSetting, IDC_CHECK_MONITOR_FLOAT, TraySave.bMonitorFloat);
	CheckDlgButton(hSetting, IDC_CHECK_MONITOR_FLOAT_VROW, TraySave.bMonitorFloatVRow);
	CheckDlgButton(hSetting, IDC_CHECK_MONITOR_TIME, TraySave.bMonitorTime);
	CheckDlgButton(hSetting, IDC_CHECK_TIME, TraySave.bSecond);
	CheckDlgButton(hSetting, IDC_CHECK_TRANSPARENT, TraySave.bMonitorTransparent);
	CheckDlgButton(hSetting, IDC_CHECK_TIPS, TraySave.bMonitorTips);
	CheckDlgButton(hSetting, IDC_CHECK_FUSE, TraySave.bMonitorFuse);
	CheckDlgButton(hSetting, IDC_CHECK_TOPMOST, TraySave.bMonitorTopmost);
	SendDlgItemMessage(hSetting, IDC_SLIDER_ALPHA, TBM_SETRANGE, 0, MAKELPARAM(0, 255));
	SendDlgItemMessage(hSetting, IDC_SLIDER_ALPHA, TBM_SETPOS, TRUE, TraySave.bAlpha[iProject]);
	SendDlgItemMessage(hSetting, IDC_SLIDER_ALPHA_B, TBM_SETRANGE, 0, MAKELPARAM(0, 255));
	BYTE bAlphaB = TraySave.dAlphaColor[iProject] >> 24;
	SendDlgItemMessage(hSetting, IDC_SLIDER_ALPHA_B, TBM_SETPOS, TRUE, bAlphaB);
	SendDlgItemMessage(hSetting, IDC_SLIDER_OFFSET_X, TBM_SETRANGE, TRUE, MAKELPARAM(-kMonitorOffsetLimit, kMonitorOffsetLimit));
	SendDlgItemMessage(hSetting, IDC_SLIDER_OFFSET_Y, TBM_SETRANGE, TRUE, MAKELPARAM(-kMonitorOffsetLimit, kMonitorOffsetLimit));
	UpdateMonitorOffsetControls(hSetting);
	SendDlgItemMessage(hSetting, IDC_CHECK_AUTORUN, BM_SETCHECK,
		IsUserAutoRunEnabledSafe(szAppName), NULL);
	CheckDlgButton(hSetting, IDC_CHECK_AUTO_UPDATE, g_autoUpdateEnabled);
	bSettingInit = TRUE;
	SetDlgItemInt(hSetting, IDC_EDIT1, TraySave.dNumValues[0] / 1048576, 0);
	SetDlgItemInt(hSetting, IDC_EDIT2, TraySave.dNumValues[1] / 1048576, 0);
	SetDlgItemInt(hSetting, IDC_EDIT3, TraySave.dNumValues[2], 0);
	SetDlgItemInt(hSetting, IDC_EDIT4, TraySave.dNumValues[3], 0);
	SetDlgItemInt(hSetting, IDC_EDIT5, TraySave.dNumValues[4], 0);
	SetDlgItemInt(hSetting, IDC_EDIT6, TraySave.dNumValues[5], 0);
	SetDlgItemInt(hSetting, IDC_EDIT7, TraySave.dNumValues[6], 0);
	SetDlgItemInt(hSetting, IDC_EDIT8, TraySave.dNumValues[7], 0);
	SetDlgItemInt(hSetting, IDC_EDIT9, TraySave.dNumValues[8] / 1048576, 0);
	SetDlgItemInt(hSetting, IDC_EDIT10, TraySave.dNumValues[9], 0);
	SetDlgItemInt(hSetting, IDC_EDIT11, TraySave.dNumValues[10], 0);
	SetDlgItemInt(hSetting, IDC_EDIT12, TraySave.dNumValues[11], 0);
	SetDlgItemInt(hSetting, IDC_EDIT24, TraySave.dNumValues2[0], 0);
	SetDlgItemInt(hSetting, IDC_EDIT25, TraySave.dNumValues2[1], 0);
	SetDlgItemInt(hSetting, IDC_EDIT26, TraySave.dNumValues2[2], 0);
	SetDlgItemInt(hSetting, IDC_EDIT_TIME, TraySave.FlushTime, 0);
	SetDlgItemText(hSetting, IDC_EDIT14, TraySave.szTrafficOut);
	SetDlgItemText(hSetting, IDC_EDIT15, TraySave.szTrafficIn);
	SetDlgItemText(hSetting, IDC_EDIT16, TraySave.szTemperatureCPU);
	SetDlgItemText(hSetting, IDC_EDIT17, TraySave.szTemperatureGPU);
	SetDlgItemText(hSetting, IDC_EDIT18, TraySave.szTemperatureCPUUnit);
	SetDlgItemText(hSetting, IDC_EDIT19, TraySave.szTemperatureGPUUnit);
	SetDlgItemText(hSetting, IDC_EDIT20, TraySave.szUsageCPU);
	SetDlgItemText(hSetting, IDC_EDIT21, TraySave.szUsageMEM);
	SetDlgItemText(hSetting, IDC_EDIT22, TraySave.szUsageCPUUnit);
	SetDlgItemText(hSetting, IDC_EDIT23, TraySave.szUsageMEMUnit);
	SetDlgItemText(hSetting, IDC_EDIT27, TraySave.szDiskReadSec);
	SetDlgItemText(hSetting, IDC_EDIT28, TraySave.szDiskWriteSec);
	SetDlgItemText(hSetting, IDC_EDIT29, TraySave.szDiskName);
	bSettingInit = FALSE;
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR_BACKGROUND), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR_TRAFFIC_LOW), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR_TRAFFIC_MEDIUM), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR_TRAFFIC_HIGH), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR_LOW), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR_MEDUIM), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR_HIGH), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);	
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR_PRICE_LOW), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);
	oldColorButtonPoroc = (WNDPROC)SetWindowLongPtr(GetDlgItem(hSetting, IDC_BUTTON_COLOR_PRICE_HIGH), GWLP_WNDPROC, (LONG_PTR)ColorButtonProc);
	ShowWindow(hSetting, SW_SHOWNORMAL);
	UpdateWindow(hSetting);
	BringWindowToTop(hSetting);
	SetForegroundWindow(hSetting);
	SetActiveWindow(hSetting);
}

// TrayS now targets the Windows 10+ taskbar and composition APIs.  Refuse
// older systems before creating mappings, touching Explorer, or opening any
// hardware/temperature interface.  RtlGetVersion is used instead of the
// manifest-sensitive GetVersionEx family so a compatibility manifest cannot
// make an old system look newer than it is.
static BOOL InitializeSupportedWindowsVersion()
{
	ZeroMemory(&rovi, sizeof(rovi));
	rovi.dwOSVersionInfoSize = sizeof(rovi);
	HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
	typedef LONG(WINAPI* pfnRtlGetVersion)(PRTL_OSVERSIONINFOW);
	pfnRtlGetVersion rtlGetVersion = ntdll == NULL ? NULL :
		(pfnRtlGetVersion)GetProcAddress(ntdll, "RtlGetVersion");
	if (rtlGetVersion == NULL || rtlGetVersion(&rovi) != 0)
	{
		// This API is present on supported Windows releases.  If a future
		// compatible host hides it, fail open without inventing an old version;
		// the rest of TrayS will still use its checked, read-only fallbacks.
		return TRUE;
	}
	return rovi.dwMajorVersion >= 10;
}

static BOOL GetCurrentUserSidString(std::wstring* sidString)
{
	if (!sidString)
		return FALSE;
	sidString->clear();
	HANDLE token = NULL;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		return FALSE;
	DWORD required = 0;
	GetTokenInformation(token, TokenUser, NULL, 0, &required);
	if (required == 0)
	{
		CloseHandle(token);
		return FALSE;
	}
	std::vector<BYTE> tokenUserBuffer(required);
	BOOL gotUser = GetTokenInformation(token, TokenUser, tokenUserBuffer.data(), required, &required);
	CloseHandle(token);
	if (!gotUser)
		return FALSE;
	LPWSTR sidText = NULL;
	if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(tokenUserBuffer.data())->User.Sid, &sidText))
		return FALSE;
	*sidString = sidText;
	LocalFree(sidText);
	return TRUE;
}

static std::wstring QuoteWindowsArgument(const std::wstring& argument)
{
	std::wstring quoted(1, L'"');
	SIZE_T backslashes = 0;
	for (WCHAR ch : argument)
	{
		if (ch == L'\\')
		{
			++backslashes;
			continue;
		}
		if (ch == L'"')
		{
			quoted.append(backslashes * 2 + 1, L'\\');
			quoted.push_back(L'"');
			backslashes = 0;
			continue;
		}
		quoted.append(backslashes, L'\\');
		backslashes = 0;
		quoted.push_back(ch);
	}
	quoted.append(backslashes * 2, L'\\');
	quoted.push_back(L'"');
	return quoted;
}

static BOOL GetCpuSensorBrokerNames(const std::wstring& sid, std::wstring* mapName,
	std::wstring* mutexName, std::wstring* taskName, std::wstring* installDirectory)
{
	if (sid.empty())
		return FALSE;
#ifdef _WIN64
	const WCHAR* architecture = L"x64";
#else
	const WCHAR* architecture = L"x86";
#endif
	if (mapName)
		*mapName = L"Local\\TrayS.CpuSensor." + sid;
	if (mutexName)
		*mutexName = L"Local\\TrayS.CpuSensorBroker." + sid + L"." + architecture;
	if (taskName)
		*taskName = L"TrayS-CpuSensor-" + sid + L"-" + architecture;
	if (installDirectory)
	{
		WCHAR programFiles[32768] = {};
		DWORD length = GetEnvironmentVariableW(L"ProgramW6432", programFiles, ARRAYSIZE(programFiles));
		if (length == 0 || length >= ARRAYSIZE(programFiles))
			length = GetEnvironmentVariableW(L"ProgramFiles", programFiles, ARRAYSIZE(programFiles));
		if (length == 0 || length >= ARRAYSIZE(programFiles))
			return FALSE;
		*installDirectory = programFiles;
		*installDirectory += L"\\TrayS-CpuSensor\\";
		*installDirectory += architecture;
		*installDirectory += L"\\";
		*installDirectory += sid;
	}
	return TRUE;
}

static BOOL GetSchtasksPath(std::wstring* path)
{
	if (!path)
		return FALSE;
	WCHAR systemDirectory[MAX_PATH] = {};
	UINT length = GetSystemDirectoryW(systemDirectory, ARRAYSIZE(systemDirectory));
	if (length == 0 || length >= ARRAYSIZE(systemDirectory))
		return FALSE;
	*path = systemDirectory;
	*path += L"\\schtasks.exe";
	return TRUE;
}

static BOOL RunSchtasksCommand(const std::wstring& arguments, DWORD timeoutMs = 15000)
{
	std::wstring schtasksPath;
	if (!GetSchtasksPath(&schtasksPath))
		return FALSE;
	std::wstring commandLine = QuoteWindowsArgument(schtasksPath) + L" " + arguments;
	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	startup.dwFlags = STARTF_USESHOWWINDOW;
	startup.wShowWindow = SW_HIDE;
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(schtasksPath.c_str(), &commandLine[0], NULL, NULL, FALSE,
		CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, NULL, NULL, &startup, &process))
		return FALSE;
	CloseHandle(process.hThread);
	DWORD waitResult = WaitForSingleObject(process.hProcess, timeoutMs);
	DWORD exitCode = ERROR_TIMEOUT;
	if (waitResult == WAIT_OBJECT_0)
		GetExitCodeProcess(process.hProcess, &exitCode);
	else if (waitResult == WAIT_TIMEOUT)
		TerminateProcess(process.hProcess, ERROR_TIMEOUT);
	CloseHandle(process.hProcess);
	return waitResult == WAIT_OBJECT_0 && exitCode == ERROR_SUCCESS;
}

static BOOL ReadFixedFileVersion(const std::wstring& path, VS_FIXEDFILEINFO* version)
{
	if (path.empty() || !version)
		return FALSE;
	DWORD ignored = 0;
	DWORD bytes = GetFileVersionInfoSizeW(path.c_str(), &ignored);
	if (bytes == 0 || bytes > 1024u * 1024u)
		return FALSE;
	BYTE* data = new (std::nothrow) BYTE[bytes];
	if (!data)
		return FALSE;
	BOOL read = GetFileVersionInfoW(path.c_str(), 0, bytes, data);
	VS_FIXEDFILEINFO* fixedInfo = NULL;
	UINT fixedInfoBytes = 0;
	BOOL valid = read && VerQueryValueW(data, L"\\",
		reinterpret_cast<LPVOID*>(&fixedInfo), &fixedInfoBytes) &&
		fixedInfo != NULL && fixedInfoBytes >= sizeof(VS_FIXEDFILEINFO) &&
		fixedInfo->dwSignature == 0xFEEF04BD;
	if (valid)
		*version = *fixedInfo;
	delete[] data;
	return valid;
}

static BOOL IsCpuSensorBrokerBinaryCurrent(const std::wstring& sid)
{
	std::wstring installDirectory;
	if (!GetCpuSensorBrokerNames(sid, NULL, NULL, NULL, &installDirectory))
		return FALSE;
	std::wstring brokerPath = installDirectory + L"\\TrayS.exe";
	WCHAR appPath[32768] = {};
	DWORD appPathLength = GetModuleFileNameW(NULL, appPath, ARRAYSIZE(appPath));
	if (appPathLength == 0 || appPathLength >= ARRAYSIZE(appPath))
		return FALSE;
	VS_FIXEDFILEINFO appVersion{};
	VS_FIXEDFILEINFO brokerVersion{};
	if (!ReadFixedFileVersion(appPath, &appVersion) ||
		!ReadFixedFileVersion(brokerPath, &brokerVersion))
	{
		TraySRuntimeLog(L"CPU temperature: cannot read the tray or protected broker version; broker repair is required.");
		return FALSE;
	}
	BOOL current = AreCpuSensorBrokerVersionsEqual(appVersion.dwFileVersionMS,
		appVersion.dwFileVersionLS, brokerVersion.dwFileVersionMS, brokerVersion.dwFileVersionLS);
	if (!current)
	{
		TraySRuntimeLogFormat(L"CPU temperature: protected broker version is outdated; tray=%u.%u.%u.%u broker=%u.%u.%u.%u",
			HIWORD(appVersion.dwFileVersionMS), LOWORD(appVersion.dwFileVersionMS),
			HIWORD(appVersion.dwFileVersionLS), LOWORD(appVersion.dwFileVersionLS),
			HIWORD(brokerVersion.dwFileVersionMS), LOWORD(brokerVersion.dwFileVersionMS),
			HIWORD(brokerVersion.dwFileVersionLS), LOWORD(brokerVersion.dwFileVersionLS));
	}
	return current;
}

static BOOL IsCpuSensorBrokerTaskInstalled()
{
	g_cpuSensorBrokerTaskInstalled = FALSE;
	std::wstring sid, mapName, mutexName, taskName;
	if (!GetCurrentUserSidString(&sid) ||
		!GetCpuSensorBrokerNames(sid, &mapName, &mutexName, &taskName, NULL))
		return FALSE;
	if (!RunSchtasksCommand(L"/Query /TN " + QuoteWindowsArgument(taskName)))
	{
		g_cpuSensorBrokerTaskNeedsRepair = FALSE;
		return FALSE;
	}
	// Older releases created the task with the default battery policy, which
	// stops the broker as soon as a laptop switches to battery power. Detect that
	// state so the one-time elevated setup can repair it during an upgrade.
	BOOL needsRepair = FALSE;
	if (!QueryCpuSensorTaskBatteryPolicy(taskName, &needsRepair))
		needsRepair = TRUE;
	if (!IsCpuSensorBrokerBinaryCurrent(sid))
		needsRepair = TRUE;
	g_cpuSensorBrokerTaskNeedsRepair = needsRepair;
	g_cpuSensorBrokerTaskInstalled = TRUE;
	return TRUE;
}

static BOOL StartCpuSensorBrokerTaskIfInstalled()
{
	std::wstring sid, taskName;
	if (!GetCurrentUserSidString(&sid) ||
		!GetCpuSensorBrokerNames(sid, NULL, NULL, &taskName, NULL))
		return FALSE;
	if (!IsCpuSensorBrokerTaskInstalled())
		return FALSE;
	// Starting an existing per-user task is allowed without elevating the tray
	// process. This repairs the common upgrade state where the task survived but
	// its logon trigger was missed, or the broker exited after a transient LHM
	// failure. A separate migration path handles the old battery policy and is
	// the only path that can request UAC.
	BOOL started = RunSchtasksCommand(L"/Run /TN " + QuoteWindowsArgument(taskName));
	if (started)
		TraySRuntimeLogFormat(L"CPU temperature: requested existing broker task, name=%ls",
			taskName.c_str());
	else
		TraySRuntimeLogFormat(L"CPU temperature: could not start existing broker task, name=%ls",
			taskName.c_str());
	return started;
}

static BOOL SetProtectedCpuSensorPathSecurity(const std::wstring& path,
	const std::wstring& sid, BOOL directory, BOOL sharedDirectory)
{
	std::wstring sddl = L"O:BAD:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;";
	if (sharedDirectory)
		sddl += L"GRGX;;;AU)";
	else
		sddl += L"GRGX;;;" + sid + L")";
	if (!directory)
	{
		sddl = L"O:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;GRGX;;;" + sid + L")";
	}
	PSECURITY_DESCRIPTOR descriptor = NULL;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
		&descriptor, NULL))
		return FALSE;
	BOOL secured = SetFileSecurityW(path.c_str(), OWNER_SECURITY_INFORMATION |
		DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, descriptor);
	LocalFree(descriptor);
	return secured;
}

static BOOL EnableTakeOwnershipPrivilege()
{
	HANDLE token = NULL;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token))
		return FALSE;
	TOKEN_PRIVILEGES privileges{};
	privileges.PrivilegeCount = 1;
	if (!LookupPrivilegeValueW(NULL, SE_TAKE_OWNERSHIP_NAME, &privileges.Privileges[0].Luid))
	{
		CloseHandle(token);
		return FALSE;
	}
	privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
	SetLastError(ERROR_SUCCESS);
	BOOL adjusted = AdjustTokenPrivileges(token, FALSE, &privileges, sizeof(privileges), NULL, NULL);
	DWORD error = GetLastError();
	CloseHandle(token);
	return adjusted && error == ERROR_SUCCESS;
}

static BOOL EnsureProtectedCpuSensorDirectory(const std::wstring& path,
	const std::wstring& sid, BOOL sharedDirectory)
{
	DWORD attributes = GetFileAttributesW(path.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES)
	{
		if (!CreateDirectoryW(path.c_str(), NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
			return FALSE;
		attributes = GetFileAttributesW(path.c_str());
	}
	if (attributes == INVALID_FILE_ATTRIBUTES || !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
		(attributes & FILE_ATTRIBUTE_REPARSE_POINT))
		return FALSE;
	return SetProtectedCpuSensorPathSecurity(path, sid, TRUE, sharedDirectory);
}

static BOOL IsProcessElevated()
{
	HANDLE token = NULL;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		return FALSE;
	TOKEN_ELEVATION elevation{};
	DWORD returned = 0;
	BOOL elevated = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &returned) &&
		elevation.TokenIsElevated != 0;
	CloseHandle(token);
	return elevated;
}

static BOOL QueryCpuSensorTaskBatteryPolicy(const std::wstring& taskName, BOOL* needsRepair)
{
	if (!needsRepair)
		return FALSE;
	*needsRepair = FALSE;
	static const CLSID taskSchedulerClsid = {
		0x0f87369f, 0xa4e5, 0x4cfc, { 0xbd, 0x3e, 0x73, 0xe6, 0x15, 0x45, 0x72, 0xdd }
	};
	HRESULT initResult = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	if (FAILED(initResult) && initResult != RPC_E_CHANGED_MODE)
		return FALSE;
	BOOL mustUninitialize = SUCCEEDED(initResult);
	ITaskService* service = NULL;
	ITaskFolder* root = NULL;
	IRegisteredTask* task = NULL;
	ITaskDefinition* definition = NULL;
	ITaskSettings* settings = NULL;
	VARIANT_BOOL disallowStartIfOnBatteries = VARIANT_FALSE;
	VARIANT_BOOL stopIfGoingOnBatteries = VARIANT_FALSE;
	HRESULT hr = CoCreateInstance(taskSchedulerClsid, NULL, CLSCTX_INPROC_SERVER,
		__uuidof(ITaskService), reinterpret_cast<void**>(&service));
	if (SUCCEEDED(hr))
	{
		VARIANT empty;
		VariantInit(&empty);
		hr = service->Connect(empty, empty, empty, empty);
		if (SUCCEEDED(hr))
		{
			BSTR rootPath = SysAllocString(L"\\");
			hr = rootPath ? service->GetFolder(rootPath, &root) : E_OUTOFMEMORY;
			if (rootPath) SysFreeString(rootPath);
		}
		if (SUCCEEDED(hr))
		{
			std::wstring qualifiedTaskName = L"\\" + taskName;
			BSTR taskPath = SysAllocString(qualifiedTaskName.c_str());
			hr = taskPath ? root->GetTask(taskPath, &task) : E_OUTOFMEMORY;
			if (taskPath) SysFreeString(taskPath);
		}
		if (SUCCEEDED(hr))
			hr = task->get_Definition(&definition);
		if (SUCCEEDED(hr))
			hr = definition->get_Settings(&settings);
		if (SUCCEEDED(hr))
			hr = settings->get_DisallowStartIfOnBatteries(&disallowStartIfOnBatteries);
		if (SUCCEEDED(hr))
			hr = settings->get_StopIfGoingOnBatteries(&stopIfGoingOnBatteries);
	}
	if (SUCCEEDED(hr))
		*needsRepair = disallowStartIfOnBatteries == VARIANT_TRUE ||
			stopIfGoingOnBatteries == VARIANT_TRUE;
	if (settings) settings->Release();
	if (definition) definition->Release();
	if (task) task->Release();
	if (root) root->Release();
	if (service) service->Release();
	if (mustUninitialize) CoUninitialize();
	return SUCCEEDED(hr);
}

static BOOL ConfigureCpuSensorTaskPowerSettings(const std::wstring& taskName)
{
	// schtasks.exe does not expose the battery policy switches. Update the
	// definition through Task Scheduler's COM API so the broker survives a
	// laptop switching to battery power.
	static const CLSID taskSchedulerClsid = {
		0x0f87369f, 0xa4e5, 0x4cfc, { 0xbd, 0x3e, 0x73, 0xe6, 0x15, 0x45, 0x72, 0xdd }
	};
	HRESULT initResult = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	if (FAILED(initResult) && initResult != RPC_E_CHANGED_MODE)
		return FALSE;
	BOOL mustUninitialize = SUCCEEDED(initResult);
	ITaskService* service = NULL;
	ITaskFolder* root = NULL;
	IRegisteredTask* task = NULL;
	ITaskDefinition* definition = NULL;
	ITaskSettings* settings = NULL;
	HRESULT hr = CoCreateInstance(taskSchedulerClsid, NULL, CLSCTX_INPROC_SERVER,
		__uuidof(ITaskService), reinterpret_cast<void**>(&service));
	if (SUCCEEDED(hr))
	{
		VARIANT empty;
		VariantInit(&empty);
		hr = service->Connect(empty, empty, empty, empty);
		if (SUCCEEDED(hr))
		{
			BSTR rootPath = SysAllocString(L"\\");
			hr = rootPath ? service->GetFolder(rootPath, &root) : E_OUTOFMEMORY;
			if (rootPath) SysFreeString(rootPath);
		}
		if (SUCCEEDED(hr))
		{
			std::wstring qualifiedTaskName = L"\\" + taskName;
			BSTR taskPath = SysAllocString(qualifiedTaskName.c_str());
			hr = taskPath ? root->GetTask(taskPath, &task) : E_OUTOFMEMORY;
			if (taskPath) SysFreeString(taskPath);
		}
		if (SUCCEEDED(hr))
			hr = task->get_Definition(&definition);
		if (SUCCEEDED(hr))
			hr = definition->get_Settings(&settings);
		if (SUCCEEDED(hr))
		{
			hr = settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
			if (SUCCEEDED(hr))
				hr = settings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
		}
		if (SUCCEEDED(hr))
		{
			// IRegisteredTask exposes the definition read-only. Re-register the
			// modified definition with TASK_UPDATE; the existing principal and
			// logon settings are retained by Task Scheduler for this operation.
			VARIANT empty;
			VariantInit(&empty);
			std::wstring qualifiedTaskName = L"\\" + taskName;
			BSTR taskPath = SysAllocString(qualifiedTaskName.c_str());
			IRegisteredTask* updatedTask = NULL;
			hr = taskPath ? root->RegisterTaskDefinition(taskPath, definition, TASK_UPDATE,
				empty, empty, TASK_LOGON_NONE, empty, &updatedTask) : E_OUTOFMEMORY;
			if (taskPath) SysFreeString(taskPath);
			if (updatedTask) updatedTask->Release();
		}
	}
	if (settings) settings->Release();
	if (definition) definition->Release();
	if (task) task->Release();
	if (root) root->Release();
	if (service) service->Release();
	if (mustUninitialize) CoUninitialize();
	return SUCCEEDED(hr);
}

static BOOL RestrictCpuSensorTaskSecurity(const std::wstring& taskName, const std::wstring& sid)
{
	// The Task Scheduler type library is consumed through COM interfaces; keep
	// the class identifier local so native test builds do not need an SDK import
	// library just to resolve the COM class constant.
	static const CLSID taskSchedulerClsid = {
		0x0f87369f, 0xa4e5, 0x4cfc, { 0xbd, 0x3e, 0x73, 0xe6, 0x15, 0x45, 0x72, 0xdd }
	};
	HRESULT initResult = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	if (FAILED(initResult) && initResult != RPC_E_CHANGED_MODE)
		return FALSE;
	BOOL mustUninitialize = SUCCEEDED(initResult);
	ITaskService* service = NULL;
	ITaskFolder* root = NULL;
	IRegisteredTask* task = NULL;
	HRESULT hr = CoCreateInstance(taskSchedulerClsid, NULL, CLSCTX_INPROC_SERVER,
		__uuidof(ITaskService), reinterpret_cast<void**>(&service));
	if (SUCCEEDED(hr))
	{
		VARIANT empty;
		VariantInit(&empty);
		hr = service->Connect(empty, empty, empty, empty);
		if (SUCCEEDED(hr))
		{
			BSTR rootPath = SysAllocString(L"\\");
			hr = rootPath ? service->GetFolder(rootPath, &root) : E_OUTOFMEMORY;
			if (rootPath) SysFreeString(rootPath);
		}
		if (SUCCEEDED(hr))
		{
			std::wstring qualifiedTaskName = L"\\" + taskName;
			BSTR taskPath = SysAllocString(qualifiedTaskName.c_str());
			hr = taskPath ? root->GetTask(taskPath, &task) : E_OUTOFMEMORY;
			if (taskPath) SysFreeString(taskPath);
		}
		if (SUCCEEDED(hr))
		{
			std::wstring sddl = L"O:BAD:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGX;;;" + sid + L")";
			BSTR taskSddl = SysAllocString(sddl.c_str());
			hr = taskSddl ? task->SetSecurityDescriptor(taskSddl, TASK_DONT_ADD_PRINCIPAL_ACE) : E_OUTOFMEMORY;
			if (taskSddl) SysFreeString(taskSddl);
		}
	}
	if (task) task->Release();
	if (root) root->Release();
	if (service) service->Release();
	if (mustUninitialize) CoUninitialize();
	return SUCCEEDED(hr);
}

static BOOL InstallCpuSensorBroker(const std::wstring& expectedSid)
{
	std::wstring currentSid;
	if (!IsProcessElevated() || !GetCurrentUserSidString(&currentSid) || currentSid != expectedSid)
	{
		MessageBoxW(NULL,
			L"硬件温度后台程序必须以当前 Windows 管理员账户完成一次安装。未作任何更改。",
			L"TrayS CPU 温度", MB_OK | MB_ICONWARNING);
		return FALSE;
	}
	if (!EnableTakeOwnershipPrivilege())
	{
		MessageBoxW(NULL, L"无法安全设置后台程序目录权限。未创建开机任务。",
			L"TrayS CPU 温度", MB_OK | MB_ICONERROR);
		return FALSE;
	}
	std::wstring mapName, mutexName, taskName, installDirectory;
	if (!GetCpuSensorBrokerNames(currentSid, &mapName, &mutexName, &taskName, &installDirectory))
		return FALSE;
	const SIZE_T separator = installDirectory.find_last_of(L"\\/");
	if (separator == std::wstring::npos)
		return FALSE;
	std::wstring architectureDirectory = installDirectory.substr(0, separator);
	const SIZE_T parentSeparator = architectureDirectory.find_last_of(L"\\/");
	if (parentSeparator == std::wstring::npos)
		return FALSE;
	std::wstring rootDirectory = architectureDirectory.substr(0, parentSeparator);
	if (!EnsureProtectedCpuSensorDirectory(rootDirectory, currentSid, TRUE) ||
		!EnsureProtectedCpuSensorDirectory(architectureDirectory, currentSid, TRUE) ||
		!EnsureProtectedCpuSensorDirectory(installDirectory, currentSid, FALSE))
	{
		MessageBoxW(NULL, L"无法建立只允许管理员修改的后台程序目录。未创建开机任务。",
			L"TrayS CPU 温度", MB_OK | MB_ICONERROR);
		return FALSE;
	}
	static const WCHAR* runtimeFiles[] = {
		L"TrayS.exe", L"OpenHardwareMonitorApi.dll", L"LibreHardwareMonitorLib.dll",
		L"HidSharp.dll", L"DiskInfoToolkit.dll", L"RAMSPDToolkit-NDD.dll", L"BlackSharp.Core.dll",
		L"Microsoft.Bcl.AsyncInterfaces.dll", L"Microsoft.Bcl.HashCode.dll", L"System.Buffers.dll",
		L"System.Memory.dll", L"System.Numerics.Vectors.dll", L"System.Runtime.CompilerServices.Unsafe.dll",
		L"System.Security.AccessControl.dll", L"System.Security.Principal.Windows.dll",
		L"System.Threading.AccessControl.dll", L"System.Threading.Tasks.Extensions.dll"
	};
	WCHAR sourceExecutable[32768] = {};
	DWORD sourceLength = GetModuleFileNameW(NULL, sourceExecutable, ARRAYSIZE(sourceExecutable));
	if (sourceLength == 0 || sourceLength >= ARRAYSIZE(sourceExecutable))
		return FALSE;
	std::wstring sourceDirectory = sourceExecutable;
	SIZE_T sourceSeparator = sourceDirectory.find_last_of(L"\\/");
	if (sourceSeparator == std::wstring::npos)
		return FALSE;
	sourceDirectory.resize(sourceSeparator + 1);
	// An incomplete download must not stop or partly replace a working broker.
	for (const WCHAR* fileName : runtimeFiles)
	{
		std::wstring sourcePath = sourceDirectory + fileName;
		DWORD attributes = GetFileAttributesW(sourcePath.c_str());
		if (attributes == INVALID_FILE_ATTRIBUTES ||
			(attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
		{
			MessageBoxW(NULL, L"发布包的后台运行文件不完整。原有后台未停止，请完整解压发布包后重试。",
				L"TrayS CPU 温度", MB_OK | MB_ICONERROR);
			return FALSE;
		}
	}
	// Replacing an outdated protected broker while it is running can fail with
	// a sharing violation. Stop only this task after validating the full payload.
	if (RunSchtasksCommand(L"/Query /TN " + QuoteWindowsArgument(taskName)))
	{
		TraySRuntimeLog(L"CPU temperature: stopping the existing broker before protected-file update.");
		(void)RunSchtasksCommand(L"/End /TN " + QuoteWindowsArgument(taskName));
	}
	for (const WCHAR* fileName : runtimeFiles)
	{
		std::wstring sourcePath = sourceDirectory + fileName;
		std::wstring destinationPath = installDirectory + L"\\" + fileName;
		DWORD destinationAttributes = GetFileAttributesW(destinationPath.c_str());
		if (destinationAttributes != INVALID_FILE_ATTRIBUTES &&
			(destinationAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
			return FALSE;
		BOOL copied = FALSE;
		DWORD copyStarted = GetTickCount();
		do
		{
			copied = CopyFileW(sourcePath.c_str(), destinationPath.c_str(), FALSE);
			if (copied || (GetLastError() != ERROR_SHARING_VIOLATION && GetLastError() != ERROR_LOCK_VIOLATION))
				break;
			Sleep(100); // Task Scheduler may still be releasing the old image.
		} while (GetTickCount() - copyStarted < 5000);
		if (!copied ||
			!SetProtectedCpuSensorPathSecurity(destinationPath, currentSid, FALSE, FALSE))
		{
			MessageBoxW(NULL,
				L"复制或保护 CPU 温度后台文件失败。开机任务尚未创建；请确认发布包完整后重试。",
				L"TrayS CPU 温度", MB_OK | MB_ICONERROR);
			return FALSE;
		}
	}
	std::wstring installedExe = installDirectory + L"\\TrayS.exe";
	std::wstring action = QuoteWindowsArgument(installedExe) + L" --cpu-sensor-broker";
	std::wstring createArguments = L"/Create /F /TN " + QuoteWindowsArgument(taskName) +
		L" /SC ONLOGON /TR " + QuoteWindowsArgument(action) + L" /RL HIGHEST /IT";
	if (!RunSchtasksCommand(createArguments) ||
		!ConfigureCpuSensorTaskPowerSettings(taskName) ||
		!RestrictCpuSensorTaskSecurity(taskName, currentSid))
	{
		RunSchtasksCommand(L"/Delete /F /TN " + QuoteWindowsArgument(taskName));
		MessageBoxW(NULL,
			L"无法安全注册硬件温度后台任务。未保留开机任务；请查看任务计划程序状态后重试。",
			L"TrayS CPU 温度", MB_OK | MB_ICONERROR);
		return FALSE;
	}
	if (!RunSchtasksCommand(L"/Run /TN " + QuoteWindowsArgument(taskName)))
	{
		RunSchtasksCommand(L"/Delete /F /TN " + QuoteWindowsArgument(taskName));
		MessageBoxW(NULL,
			L"后台任务已创建，但无法立即启动；任务已回滚。请重试，或检查 Windows 任务计划程序。",
			L"TrayS CPU 温度", MB_OK | MB_ICONERROR);
		return FALSE;
	}
	return TRUE;
}

static DWORD InstallPawnIoAndCpuSensorBroker(const std::wstring& expectedSid, LPCWSTR installerPath)
{
	std::wstring currentSid;
	if (!IsProcessElevated() || !GetCurrentUserSidString(&currentSid) || currentSid != expectedSid)
		return ERROR_ACCESS_DENIED;
	DWORD driverResult = ERROR_SUCCESS;
	if (!IsPawnIoDeviceAvailable())
	{
		if (!IsPawnIoMissingError(g_pawnIoProbeError)) return g_pawnIoProbeError;
		driverResult = InstallVerifiedPawnIoDriver(installerPath);
		TraySRuntimeLogFormat(L"PawnIO setup: official installer exit=%lu", driverResult);
		if (driverResult != ERROR_SUCCESS && driverResult != ERROR_SUCCESS_REBOOT_REQUIRED)
			return driverResult;
	}
	// The same consent installs/updates the protected reader as well. A driver
	// alone is not sufficient for the normal unelevated tray token.
	if (!InstallCpuSensorBroker(currentSid)) return ERROR_INSTALL_FAILURE;
	return driverResult;
}

struct PawnIoSetupContext
{
	HWND notifyWindow;
	std::wstring sid;
	std::wstring executablePath;
	HANDLE cancelEvent;
};

static void ReapPawnIoSetupWorker()
{
	if (g_pawnIoSetupThread && WaitForSingleObject(g_pawnIoSetupThread, 0) == WAIT_OBJECT_0)
	{
		CloseHandle(g_pawnIoSetupThread);
		g_pawnIoSetupThread = NULL;
		if (g_pawnIoSetupCancelEvent) CloseHandle(g_pawnIoSetupCancelEvent);
		g_pawnIoSetupCancelEvent = NULL;
	}
}

static DWORD WINAPI PawnIoSetupThreadProc(LPVOID parameter)
{
	PawnIoSetupContext* context = static_cast<PawnIoSetupContext*>(parameter);
	HRESULT comResult = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	std::wstring directory, installerPath;
	DWORD error = DownloadVerifiedPawnIoInstaller(&directory, &installerPath,
		&g_pawnIoSetupPhase, context->cancelEvent);
	if (error == ERROR_SUCCESS && WaitForSingleObject(context->cancelEvent, 0) == WAIT_OBJECT_0)
		error = ERROR_CANCELLED;
	if (error == ERROR_SUCCESS)
	{
		TraySRuntimeLog(L"PawnIO setup: official download passed SHA-256 and Authenticode checks; requesting UAC.");
		InterlockedExchange(&g_pawnIoSetupPhase, PAWNIO_SETUP_AUTHORIZING);
		std::wstring parameters = L"--install-pawnio " + QuoteWindowsArgument(context->sid) +
			L" " + QuoteWindowsArgument(installerPath);
		SHELLEXECUTEINFOW execute{};
		execute.cbSize = sizeof(execute);
		execute.hwnd = context->notifyWindow;
		execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
		execute.lpVerb = L"runas";
		execute.lpFile = context->executablePath.c_str();
		execute.lpParameters = parameters.c_str();
		execute.nShow = SW_HIDE;
		if (!ShellExecuteExW(&execute)) error = GetLastError();
		else if (!execute.hProcess) error = ERROR_INVALID_HANDLE;
		else
		{
			InterlockedExchange(&g_pawnIoSetupPhase, PAWNIO_SETUP_INSTALLING);
			HANDLE waitHandles[] = { execute.hProcess, context->cancelEvent };
			DWORD wait = WaitForMultipleObjects(ARRAYSIZE(waitHandles), waitHandles, FALSE, INFINITE);
			if (wait == WAIT_OBJECT_0)
			{
				if (!GetExitCodeProcess(execute.hProcess, &error)) error = GetLastError();
			}
			else error = wait == WAIT_OBJECT_0 + 1 ? ERROR_CANCELLED : ERROR_INSTALL_FAILURE;
			// Closing the tray never terminates the elevated installer mid-install.
			CloseHandle(execute.hProcess);
		}
	}
	RemovePawnIoDownload(directory, installerPath);
	if (SUCCEEDED(comResult)) CoUninitialize();
	HWND notifyWindow = context->notifyWindow;
	delete context;
	InterlockedExchange(&g_pawnIoSetupError, static_cast<LONG>(error));
	InterlockedExchange(&g_pawnIoSetupPhase, PAWNIO_SETUP_FINISHED);
	TraySRuntimeLogFormat(L"PawnIO setup: finished, result=%lu", error);
	PostMessageW(notifyWindow, WM_APP_TRAYS_PAWNIO_SETUP, error, 0);
	return error;
}

static BOOL LaunchPawnIoSetup(HWND owner)
{
	ReapPawnIoSetupWorker();
	if (g_pawnIoSetupThread || g_cpuSensorBrokerSetupInProgress) return TRUE;
	if (!IsPawnIoSetupSupported())
	{
		MessageBoxW(owner, L"内置 PawnIO 安装仅支持 x64 Windows。当前系统暂不支持此硬件温度安装流程。",
			L"TrayS CPU 温度", MB_OK | MB_ICONINFORMATION);
		return FALSE;
	}
	std::wstring sid;
	WCHAR executablePath[32768] = {};
	DWORD length = GetModuleFileNameW(NULL, executablePath, ARRAYSIZE(executablePath));
	if (!GetCurrentUserSidString(&sid) || !length || length >= ARRAYSIZE(executablePath)) return FALSE;
	if (MessageBoxW(owner,
		L"读取 CPU 硬件温度需要 PawnIO 驱动，本机尚未安装。\n\nTrayS 将从官方 GitHub 下载 PawnIO 2.2.0（约 3.3 MB），校验安装包后请求一次管理员授权，安装驱动并配置温度读取后台。请使用当前 Windows 管理员账户批准。\n\nPawnIO 是系统驱动，删除 TrayS 文件夹不会卸载它；可在 Windows 已安装的应用中卸载。是否下载并安装？",
		L"安装 CPU 温度组件", MB_YESNO | MB_ICONINFORMATION | MB_DEFBUTTON2) != IDYES)
		return FALSE;
	g_pawnIoSetupCancelEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (!g_pawnIoSetupCancelEvent) return FALSE;
	PawnIoSetupContext* context = new (std::nothrow) PawnIoSetupContext;
	if (!context)
	{
		CloseHandle(g_pawnIoSetupCancelEvent);
		g_pawnIoSetupCancelEvent = NULL;
		return FALSE;
	}
	context->notifyWindow = IsWindow(hMain) ? hMain : owner;
	context->sid = sid;
	context->executablePath = executablePath;
	context->cancelEvent = g_pawnIoSetupCancelEvent;
	InterlockedExchange(&g_pawnIoSetupError, ERROR_SUCCESS);
	InterlockedExchange(&g_pawnIoSetupPhase, PAWNIO_SETUP_DOWNLOADING);
	g_pawnIoSetupThread = CreateThread(NULL, 0, PawnIoSetupThreadProc, context, 0, NULL);
	if (!g_pawnIoSetupThread)
	{
		DWORD error = GetLastError();
		delete context;
		CloseHandle(g_pawnIoSetupCancelEvent);
		g_pawnIoSetupCancelEvent = NULL;
		InterlockedExchange(&g_pawnIoSetupError, static_cast<LONG>(error));
		InterlockedExchange(&g_pawnIoSetupPhase, PAWNIO_SETUP_FINISHED);
		MessageBoxW(owner, L"无法开始下载，请在设置中点击“下载安装”重试。", L"TrayS CPU 温度", MB_OK | MB_ICONWARNING);
		return FALSE;
	}
	if (IsWindow(hSetting)) UpdateCpuTemperatureStatus(hSetting);
	return TRUE;
}

static BOOL TryOfferPawnIoSetup(HWND owner)
{
	HKEY key = NULL;
	DWORD disposition = 0;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TrayS\\CpuSensorBroker", 0, NULL, 0,
		KEY_QUERY_VALUE | KEY_SET_VALUE, NULL, &key, &disposition) != ERROR_SUCCESS) return FALSE;
	DWORD offered = 0, type = 0, bytes = sizeof(offered);
	RegQueryValueExW(key, L"PawnIo220InstallOffered", NULL, &type, reinterpret_cast<LPBYTE>(&offered), &bytes);
	BOOL alreadyOffered = type == REG_DWORD && bytes == sizeof(offered) && offered != 0;
	BOOL shouldOffer = ShouldOfferPawnIoSetup(TraySave.bMonitorTemperature, g_pawnIoProbeError,
		IsPawnIoSetupInProgress() || g_cpuSensorBrokerSetupInProgress, alreadyOffered) && IsPawnIoSetupSupported();
	if (shouldOffer)
	{
		offered = 1;
		shouldOffer = RegSetValueExW(key, L"PawnIo220InstallOffered", 0, REG_DWORD,
			reinterpret_cast<const BYTE*>(&offered), sizeof(offered)) == ERROR_SUCCESS;
	}
	RegCloseKey(key);
	return shouldOffer ? LaunchPawnIoSetup(owner) : FALSE;
}

static BOOL LaunchCpuSensorBrokerSetup(HWND owner)
{
	// The user can click repeatedly while the UAC installer is still copying
	// files. Keep one child process and one consent prompt in flight at a time.
	if (g_cpuSensorBrokerSetupInProgress)
		return TRUE;
	if (IsPawnIoSetupInProgress()) return TRUE;
	if (IsPawnIoMissingError(g_pawnIoProbeError)) return LaunchPawnIoSetup(owner);
	if (IsCpuSensorBrokerTaskInstalled() && !g_cpuSensorBrokerTaskNeedsRepair)
		return TRUE;
	std::wstring sid;
	if (!GetCurrentUserSidString(&sid))
	{
		MessageBoxW(owner, L"无法识别当前 Windows 用户，不能安全设置温度后台程序。",
			L"TrayS CPU 温度", MB_OK | MB_ICONERROR);
		return FALSE;
	}
	if (MessageBoxW(owner,
		L"TrayS 将请求一次管理员授权，把负责读取 CPU 温度的后台程序安装或更新到受保护的 Program Files 目录，并设置为当前用户登录时启动。请使用当前 Windows 管理员账户批准；使用另一个管理员账户会被拒绝。\n\n此授权只负责后台程序，不会安装 PawnIO 驱动；硬件读取还需要官方 PawnIO 已安装并可用。托盘界面仍以普通权限运行。继续吗？",
		L"启用 CPU 硬件温度", MB_YESNO | MB_ICONINFORMATION | MB_DEFBUTTON2) != IDYES)
		return FALSE;
	WCHAR executablePath[32768] = {};
	DWORD pathLength = GetModuleFileNameW(NULL, executablePath, ARRAYSIZE(executablePath));
	if (pathLength == 0 || pathLength >= ARRAYSIZE(executablePath))
		return FALSE;
	SHELLEXECUTEINFOW execute{};
	execute.cbSize = sizeof(execute);
	execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
	execute.lpVerb = L"runas";
	execute.lpFile = executablePath;
	std::wstring parameters = L"--install-cpu-sensor " + QuoteWindowsArgument(sid);
	execute.lpParameters = parameters.c_str();
	execute.nShow = SW_HIDE;
	if (!ShellExecuteExW(&execute))
	{
		DWORD error = GetLastError();
		if (error != ERROR_CANCELLED)
			MessageBoxW(owner, L"无法启动一次性授权设置程序。", L"TrayS CPU 温度", MB_OK | MB_ICONERROR);
		return FALSE;
	}
	if (!execute.hProcess)
	{
		MessageBoxW(owner, L"无法跟踪一次性授权设置程序。", L"TrayS CPU 温度", MB_OK | MB_ICONERROR);
		return FALSE;
	}
	g_cpuSensorBrokerSetupProcess = execute.hProcess;
	g_cpuSensorBrokerSetupInProgress = TRUE;
	EnableWindow(GetDlgItem(owner, IDC_BUTTON_CPU_TEMPERATURE_ENABLE), FALSE);
	SetDlgItemTextW(owner, IDC_BUTTON_CPU_TEMPERATURE_ENABLE, L"授权中...");
	SetTimer(owner, 4, 1000, NULL);
	return TRUE;
}

static BOOL ShouldAutoLaunchCpuSensorBrokerSetup(BOOL temperatureMonitoringEnabled,
	DWORD pawnIoError, BOOL brokerTaskInstalled, BOOL setupInProgress, BOOL promptAlreadyAttempted)
{
	return temperatureMonitoringEnabled && pawnIoError == ERROR_ACCESS_DENIED &&
		!brokerTaskInstalled && !setupInProgress && !promptAlreadyAttempted;
}

static BOOL HasCpuSensorBrokerAutoPromptBeenAttempted()
{
	HKEY key = NULL;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\TrayS\\CpuSensorBroker",
		0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
		return FALSE;
	DWORD attempted = 0;
	DWORD type = 0;
	DWORD bytes = sizeof(attempted);
	LONG status = RegQueryValueExW(key, L"AutoAuthorizationPromptAttempted", NULL,
		&type, reinterpret_cast<LPBYTE>(&attempted), &bytes);
	RegCloseKey(key);
	return status == ERROR_SUCCESS && type == REG_DWORD && bytes == sizeof(attempted) && attempted != 0;
}

static BOOL MarkCpuSensorBrokerAutoPromptAttempted()
{
	HKEY key = NULL;
	DWORD disposition = 0;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TrayS\\CpuSensorBroker",
		0, NULL, 0, KEY_SET_VALUE, NULL, &key, &disposition) != ERROR_SUCCESS)
		return FALSE;
	UNREFERENCED_PARAMETER(disposition);
	DWORD attempted = 1;
	LONG status = RegSetValueExW(key, L"AutoAuthorizationPromptAttempted", 0,
		REG_DWORD, reinterpret_cast<const BYTE*>(&attempted), sizeof(attempted));
	RegCloseKey(key);
	return status == ERROR_SUCCESS;
}

static BOOL HasCpuSensorBrokerRepairPromptBeenAttempted()
{
	HKEY key = NULL;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\TrayS\\CpuSensorBroker",
		0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
		return FALSE;
	DWORD attempted = 0;
	DWORD type = 0;
	DWORD bytes = sizeof(attempted);
	LONG status = RegQueryValueExW(key, L"BatteryPolicyRepairPromptAttempted", NULL,
		&type, reinterpret_cast<LPBYTE>(&attempted), &bytes);
	RegCloseKey(key);
	return status == ERROR_SUCCESS && type == REG_DWORD && bytes == sizeof(attempted) && attempted != 0;
}

static BOOL MarkCpuSensorBrokerRepairPromptAttempted()
{
	HKEY key = NULL;
	DWORD disposition = 0;
	if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\TrayS\\CpuSensorBroker",
		0, NULL, 0, KEY_SET_VALUE, NULL, &key, &disposition) != ERROR_SUCCESS)
		return FALSE;
	UNREFERENCED_PARAMETER(disposition);
	DWORD attempted = 1;
	LONG status = RegSetValueExW(key, L"BatteryPolicyRepairPromptAttempted", 0,
		REG_DWORD, reinterpret_cast<const BYTE*>(&attempted), sizeof(attempted));
	RegCloseKey(key);
	return status == ERROR_SUCCESS;
}

static BOOL TryAutoLaunchCpuSensorBrokerSetup(HWND owner)
{
	if (g_runningCpuSensorBroker || IsPawnIoSetupInProgress()) return FALSE;
	if (TraySave.bMonitorTemperature && IsPawnIoMissingError(g_pawnIoProbeError))
		return TryOfferPawnIoSetup(owner);
	if (!TraySave.bMonitorTemperature || g_pawnIoProbeError != ERROR_ACCESS_DENIED ||
		g_cpuSensorBrokerSetupInProgress)
		return FALSE;
	BOOL taskInstalled = IsCpuSensorBrokerTaskInstalled();
	if (taskInstalled && g_cpuSensorBrokerTaskNeedsRepair)
	{
		// A previous release may have an outdated broker binary or battery
		// policy. Updating protected files needs one elevated repair, but the
		// attempt is persisted so startup never prompts repeatedly after decline.
		if (HasCpuSensorBrokerRepairPromptBeenAttempted())
		{
			// A previous consent attempt may have been cancelled or failed. Do
			// not ask again automatically, but still try to start the existing
			// task in case the machine is on AC power and it can provide a
			// reading without migration.
			(void)StartCpuSensorBrokerTaskIfInstalled();
			return FALSE;
		}
		if (!MarkCpuSensorBrokerRepairPromptAttempted())
		{
			TraySRuntimeLog(L"CPU temperature: could not persist the broker repair prompt state; use settings to retry.");
			return FALSE;
		}
		g_cpuSensorBrokerAutoPromptAttempted = TRUE;
		TraySRuntimeLog(L"CPU temperature: requesting one-time protected broker repair.");
		return LaunchCpuSensorBrokerSetup(owner);
	}
	if (taskInstalled)
	{
		// Task existence alone is not enough: ONLOGON can be missed when an
		// upgrade replaces the executable, and Task Scheduler can leave a task
		// registered but stopped. Starting it is unelevated and idempotent; the
		// broker's named mutex prevents duplicate readers.
		(void)StartCpuSensorBrokerTaskIfInstalled();
		g_cpuSensorBrokerAutoPromptAttempted = TRUE;
		(void)MarkCpuSensorBrokerAutoPromptAttempted();
		return FALSE;
	}
	if (g_cpuSensorBrokerAutoPromptAttempted)
		return FALSE;
	BOOL promptAlreadyAttempted = HasCpuSensorBrokerAutoPromptBeenAttempted();
	if (promptAlreadyAttempted)
	{
		g_cpuSensorBrokerAutoPromptAttempted = TRUE;
		return FALSE;
	}
	if (!ShouldAutoLaunchCpuSensorBrokerSetup(TraySave.bMonitorTemperature,
		g_pawnIoProbeError, taskInstalled, g_cpuSensorBrokerSetupInProgress,
		promptAlreadyAttempted))
	{
		if (taskInstalled)
		{
			g_cpuSensorBrokerAutoPromptAttempted = TRUE;
			(void)MarkCpuSensorBrokerAutoPromptAttempted();
		}
		return FALSE;
	}
	// Persist before opening the consent dialog/UAC. If the user declines,
	// startup will not keep asking; they can retry explicitly from settings.
	if (!MarkCpuSensorBrokerAutoPromptAttempted())
	{
		TraySRuntimeLog(L"CPU temperature: could not persist the one-time authorization prompt state; use settings to retry.");
		return FALSE;
	}
	g_cpuSensorBrokerAutoPromptAttempted = TRUE;
	TraySRuntimeLog(L"CPU temperature: requesting one-time broker authorization after access was denied.");
	return LaunchCpuSensorBrokerSetup(owner);
}

static BOOL TryReadCpuSensorBrokerState(DWORD* temperatureC, DWORD* lastError)
{
	if (temperatureC) *temperatureC = 0;
	if (lastError) *lastError = ERROR_SUCCESS;
	std::wstring sid, mapName, mutexName;
	if (!GetCurrentUserSidString(&sid) ||
		!GetCpuSensorBrokerNames(sid, &mapName, &mutexName, NULL, NULL))
	{
		TraySRuntimeLog(L"CPU temperature: cannot resolve the current user's broker mapping name.");
		return FALSE;
	}
	HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, mapName.c_str());
	if (!mapping)
	{
		static LONG lastErrorLogTick = 0;
		LONG now = static_cast<LONG>(GetTickCount());
		LONG previous = InterlockedCompareExchange(&lastErrorLogTick, now, 0);
		if (previous == 0 || static_cast<DWORD>(now - previous) >= 10000)
		{
			InterlockedExchange(&lastErrorLogTick, now);
			DWORD mappingError = GetLastError();
			TraySRuntimeLogFormat(L"CPU temperature: broker mapping unavailable, error=%lu name=%ls",
				mappingError, mapName.c_str());
		}
		return FALSE;
	}
	CpuSensorBrokerSharedState* state = static_cast<CpuSensorBrokerSharedState*>(
		MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, sizeof(CpuSensorBrokerSharedState)));
	if (!state)
	{
		TraySRuntimeLogFormat(L"CPU temperature: broker mapping view failed, error=%lu",
			GetLastError());
		CloseHandle(mapping);
		return FALSE;
	}
	// The tray opens the mapping read-only. InterlockedCompareExchange is not a
	// read primitive: even with an unchanged compare value it performs a write
	// access check and crashes on a read-only view. Use acquire loads instead;
	// the broker publishes each 32-bit field with InterlockedExchange and sets
	// ready last, so reading ready with acquire gives the preceding fields a
	// consistent publication barrier without requiring FILE_MAP_WRITE.
	LONG tick = ReadCpuSensorStateAcquire(&state->sampleTick);
	LONG temperature = ReadCpuSensorStateRelaxed(&state->temperatureC);
	LONG error = ReadCpuSensorStateRelaxed(&state->lastError);
	LONG ready = ReadCpuSensorStateAcquire(&state->ready);
	DWORD age = GetTickCount() - static_cast<DWORD>(tick);
	BOOL fresh = ready != 0 && tick != 0 && age <= 5000;
	LONG traceTick = static_cast<LONG>(GetTickCount());
	LONG previousTraceTick = InterlockedCompareExchange(&g_cpuSensorBrokerTraceTick, traceTick, 0);
	if (previousTraceTick == 0 || static_cast<DWORD>(traceTick - previousTraceTick) >= 10000)
	{
		InterlockedExchange(&g_cpuSensorBrokerTraceTick, traceTick);
		TraySRuntimeLogFormat(L"CPU temperature: broker state ready=%ld temp=%ld error=%ld age=%lu fresh=%d",
			ready, temperature, error, age, fresh);
	}
	if (fresh)
	{
		if (temperatureC && temperature > 0)
			*temperatureC = static_cast<DWORD>(temperature);
		if (lastError)
			*lastError = error >= 0 ? static_cast<DWORD>(error) : ERROR_INVALID_DATA;
	}
	UnmapViewOfFile(state);
	CloseHandle(mapping);
	return fresh;
}

static void MaybeRestartCpuSensorBroker()
{
	if (g_runningCpuSensorBroker || g_cpuSensorBrokerSetupInProgress || IsPawnIoSetupInProgress())
		return;
	LONG now = static_cast<LONG>(GetTickCount());
	LONG previous = InterlockedCompareExchange(&g_cpuSensorBrokerRestartTick, now, 0);
	if (previous != 0 && static_cast<DWORD>(now - previous) < 5000)
		return;
	InterlockedExchange(&g_cpuSensorBrokerRestartTick, now);
	// Do not race an elevated repair by restarting the old executable while it
	// is being replaced. A version-mismatched task requires the one-time settings
	// flow; starting an already-current task is a normal user action.
	if (IsCpuSensorBrokerTaskInstalled() && !g_cpuSensorBrokerTaskNeedsRepair)
		(void)StartCpuSensorBrokerTaskIfInstalled();
}

static int RunCpuSensorBrokerMode()
{
	if (!IsProcessElevated())
		return ERROR_ELEVATION_REQUIRED;
	std::wstring sid, mapName, mutexName;
	if (!GetCurrentUserSidString(&sid) ||
		!GetCpuSensorBrokerNames(sid, &mapName, &mutexName, NULL, NULL))
		return ERROR_INVALID_SID;
	std::wstring sddl = L"D:P(A;;GA;;;" + sid + L")(A;;GA;;;SY)(A;;GA;;;BA)";
	PSECURITY_DESCRIPTOR descriptor = NULL;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
		&descriptor, NULL))
		return static_cast<int>(GetLastError());
	SECURITY_ATTRIBUTES security{};
	security.nLength = sizeof(security);
	security.lpSecurityDescriptor = descriptor;
	HANDLE mutex = CreateMutexW(&security, TRUE, mutexName.c_str());
	if (!mutex)
	{
		DWORD error = GetLastError();
		LocalFree(descriptor);
		return static_cast<int>(error);
	}
	if (GetLastError() == ERROR_ALREADY_EXISTS)
	{
		CloseHandle(mutex);
		LocalFree(descriptor);
		return ERROR_SUCCESS;
	}
	HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, &security, PAGE_READWRITE,
		0, sizeof(CpuSensorBrokerSharedState), mapName.c_str());
	DWORD mapError = GetLastError();
	LocalFree(descriptor);
	if (!mapping)
	{
		CloseHandle(mutex);
		return static_cast<int>(GetLastError());
	}
	CpuSensorBrokerSharedState* state = static_cast<CpuSensorBrokerSharedState*>(
		MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(CpuSensorBrokerSharedState)));
	if (!state)
	{
		DWORD error = GetLastError();
		CloseHandle(mapping);
		CloseHandle(mutex);
		return static_cast<int>(error);
	}
	if (mapError == ERROR_ALREADY_EXISTS)
		ZeroMemory(state, sizeof(*state));
	TraySave.bMonitorTemperature = TRUE;
	g_runningCpuSensorBroker = TRUE;
	LoadTemperatureDLL();
	TraySRuntimeLog(L"CPU sensor broker started; tray UI remains unelevated.");
	DWORD providerRetryTick = GetTickCount();
	DWORD providerLogTick = 0;
	for (;;)
	{
		DWORD now = GetTickCount();
		if ((!hOHMA || !GetTemperature) && now - providerRetryTick >= 15000)
		{
			// Recover if the user installs/enables the prerequisite after startup.
			// This only probes the existing device; it never installs/starts it.
			providerRetryTick = now;
			LoadTemperatureDLL();
		}
		// Broker mode is the privileged LHM/PawnIO path.  Do not let the shared
		// state become contaminated by a static ACPI thermal-zone value when the
		// protected sensor device is missing or temporarily unavailable.
		int temperature = GetCpuTemp(1, NULL, NULL, FALSE);
		DWORD sampleError = g_pawnIoProbeError;
		if (temperature == 0 && sampleError == ERROR_SUCCESS)
			sampleError = ERROR_NO_DATA;
		InterlockedExchange(&state->temperatureC, temperature > 0 ? temperature : 0);
		InterlockedExchange(&state->lastError, static_cast<LONG>(sampleError));
		InterlockedExchange(&state->sampleTick, static_cast<LONG>(GetTickCount()));
		InterlockedExchange(&state->ready, 1);
		if (providerLogTick == 0 || now - providerLogTick >= 10000)
		{
			providerLogTick = now;
			TraySRuntimeLogFormat(L"CPU sensor broker: hardware sample temp=%d error=%lu monitorLoaded=%d",
				temperature, sampleError, hOHMA != NULL && GetTemperature != NULL);
		}
		Sleep(1000);
	}
}

static BOOL DispatchCpuSensorCommandLine(int* exitCode)
{
	if (!exitCode)
		return FALSE;
	int argumentCount = 0;
	LPWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
	if (!arguments)
		return FALSE;
	BOOL dispatched = FALSE;
	if (argumentCount >= 2 && lstrcmpiW(arguments[1], L"--cpu-sensor-broker") == 0)
	{
		*exitCode = RunCpuSensorBrokerMode();
		dispatched = TRUE;
	}
	else if (argumentCount >= 3 && lstrcmpiW(arguments[1], L"--install-cpu-sensor") == 0)
	{
		*exitCode = InstallCpuSensorBroker(arguments[2]) ? ERROR_SUCCESS : ERROR_INSTALL_FAILURE;
		dispatched = TRUE;
	}
	else if (argumentCount == 4 && lstrcmpiW(arguments[1], L"--install-pawnio") == 0)
	{
		*exitCode = static_cast<int>(InstallPawnIoAndCpuSensorBroker(arguments[2], arguments[3]));
		dispatched = TRUE;
	}
	LocalFree(arguments);
	return dispatched;
}

#ifndef _DEBUG
extern "C" void WinMainCRTStartup()
{
	ConfigurePortableDpiAwareness();
	ConfigureSafeDllSearch();
	LPWSTR lpCmdLine;
#else
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nCmdShow) {
	UNREFERENCED_PARAMETER(hPrevInstance);
	UNREFERENCED_PARAMETER(lpCmdLine);
	ConfigurePortableDpiAwareness();
	ConfigureSafeDllSearch();
/*
	if (lpCmdLine[0] == L'c')////打开控制面板
	{
		(void)pShellExecute(NULL, L"open", L"control.exe", &lpCmdLine[1], NULL, SW_SHOW);
		return 0;
	}
	else if (lpCmdLine[0] == L'o')//用SHELLEXECUTE打开
	{
		(void)pShellExecute(NULL, L"open", &lpCmdLine[1], NULL, NULL, SW_SHOW);
		return 0;
	}
	else if (lpCmdLine[0] == L's')//打开任务计划
	{
		(void)pShellExecute(NULL, L"open", L"schtasks", &lpCmdLine[1], NULL, SW_HIDE);
		return 0;
	}
	if (IsUserAdmin())
	{
		LPWSTR lpServiceName = (LPWSTR)szAppName;
		InitService();
		SERVICE_TABLE_ENTRY st[] =
		{
			{ (LPWSTR)szAppName, (LPSERVICE_MAIN_FUNCTION)ServiceMain},
			{ NULL, NULL }
		};
		if (lstrcmpi(lpCmdLine, L"/install") == 0)
		{
			InstallService();
			return 0;
		}
		else if (lstrcmpi(lpCmdLine, L"/uninstall") == 0)
		{
			UninstallService();
			return 0;
		}
		else if (lstrcmpi(lpCmdLine, L"/start") == 0)
		{
			ServiceCtrlStart();
			return 0;
		}
		else if (lstrcmpi(lpCmdLine, L"/stop") == 0)
		{
			ServiceCtrlStop();
			return 0;
		}
		if (ServiceRunState() != SERVICE_RUNNING)
		{
			if (IsServiceInstalled())
			{
				if (ServiceRunState() == SERVICE_STOPPED)
					ServiceCtrlStart();
				StartServiceCtrlDispatcher(st);
				return 0;
			}
		}
		ServiceCtrlStop();
	}
*/
#endif
	int specialCommandExitCode = 0;
	if (DispatchCpuSensorCommandLine(&specialCommandExitCode))
		ExitProcess(static_cast<UINT>(specialCommandExitCode));
	if (!InitializeSupportedWindowsVersion())
	{
		MessageBoxW(NULL,
			L"此维护版 TrayS 仅支持 Windows 10 及更高版本。",
			L"TrayS",
			MB_OK | MB_ICONINFORMATION);
		ExitProcess(0);
	}
#ifdef NDEBUG
	HANDLE existingMap = OpenFileMapping(FILE_MAP_ALL_ACCESS, FALSE, szAppName);
	if (existingMap == NULL)/////////////////////////创建守护进程
	{
			HANDLE hMap = CreateFileMapping(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(TRAYDATA), szAppName);
			if (hMap)
			{
				TrayData = (TRAYDATA*)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TRAYDATA));
				if (!TrayData)
				{
					CloseHandle(hMap);
					ExitProcess(ERROR_NOT_ENOUGH_MEMORY);
				}
				ZeroMemory(TrayData, sizeof(TRAYDATA));
				int iReset = 6;
				while (TrayData->bExit == FALSE && iReset != 0)
				{
					HANDLE hProcess = NULL;
					if (!RunProcess(0, 0, &hProcess) || !hProcess)
						break;
					TrimOwnWorkingSetSafe();
					WaitForSingleObject(hProcess, INFINITE);
					CloseHandle(hProcess);
					iReset--;
				}
				UnmapViewOfFile(TrayData);
				CloseHandle(hMap);
				ExitProcess(0);
				return;
			}
	}
	else
	{
		CloseHandle(existingMap);
	}
#endif
	hMap = OpenFileMapping(FILE_MAP_ALL_ACCESS, FALSE, szAppName);
	if (hMap)
	{
		TrayData = (TRAYDATA*)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TRAYDATA));						
	}
#ifdef NDEBUG
#else
	else
	{
		hMap = CreateFileMapping(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(TRAYDATA), szAppName);
		if (hMap)
			TrayData = (TRAYDATA*)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TRAYDATA));
		if (!hMap || !TrayData)
		{
			if (TrayData)
				UnmapViewOfFile(TrayData);
			if (hMap)
				CloseHandle(hMap);
			ExitProcess(ERROR_NOT_ENOUGH_MEMORY);
		}
		ZeroMemory(TrayData, sizeof(TRAYDATA));
	}
#endif // !DAEMON
	if (!hMap || !TrayData)
		ExitProcess(ERROR_NOT_ENOUGH_MEMORY);
	pChangeWindowMessageFilter(WM_TRAYS, MSGFLT_ADD);
	pChangeWindowMessageFilter(WM_DROPFILES, MSGFLT_ADD);
	pChangeWindowMessageFilter(0x0049, MSGFLT_ADD);
	lpCmdLine = GetCommandLine();
	LPWSTR lpParameters = NULL;
	int iLen = lstrlen(lpCmdLine);
	int flag = 0;
	for (int i = 0; i < iLen; i++)
	{
		if (lpCmdLine[i] == L'\"')
		{
			++flag;
		}
		else if (flag == 2)
		{
			lpCmdLine = &lpCmdLine[i + 1];
			break;
		}
		else if (lpCmdLine[i] == L' ' && flag == 0)
		{
			lpCmdLine = &lpCmdLine[i + 1];
			if (lpCmdLine[0] == L'o')
			{
				for (int n = 1; n < iLen - i; n++)
				{
					if (lpCmdLine[n] == L' ')
					{
						lpCmdLine[n] = 0;
						lpParameters = &lpCmdLine[n + 1];
						break;
					}
				}
			}
			break;
		}
	}
	if (lpCmdLine[0] == L'c')////打开控制面板
	{
		(void)pShellExecute(NULL, L"open", L"control.exe", &lpCmdLine[1], NULL, SW_SHOW);
		ExitProcess(0);
	}
	else if (lpCmdLine[0] == L'o')//用SHELLEXECUTE打开
	{
		(void)pShellExecute(NULL, L"open", &lpCmdLine[1], lpParameters, NULL, SW_SHOW);
		ExitProcess(0);
	}
	// The old `s` command forwarded arbitrary arguments to schtasks.exe.  It
	// could create or delete tasks even when the tray UI was merely launched
	// with an unexpected command line.  Task scheduling is intentionally not a
	// supported operation in the default build.
	// The historical build could turn a SYSTEM-launched instance into a
	// service and then create/modify the TrayS service from the command line.
	// Keep that code available only for an explicitly maintained legacy build;
	// the default desktop build must never start, install, stop, or delete a
	// service as a side effect of launching the tray UI.
#if defined(TRAYS_ENABLE_LEGACY_SERVICE) && TRAYS_ENABLE_LEGACY_SERVICE
	if (IsUserAdmin()==3)//////////////////////////////////////////////////以SYSYTEM权限启动
	{
//		lpServiceName = (LPWSTR)szAppName;
		InitService();
		SERVICE_TABLE_ENTRY st[] =
		{
			{ (LPWSTR)szAppName, (LPSERVICE_MAIN_FUNCTION)ServiceMain},
			{ NULL, NULL }
		};
		if (lstrcmpi(lpCmdLine, L"/install") == 0)
		{
			InstallService();
			ExitProcess(0);
		}
		else if (lstrcmpi(lpCmdLine, L"/uninstall") == 0)
		{
			UninstallService();
			ExitProcess(0);
		}
		else if (lstrcmpi(lpCmdLine, L"/start") == 0)
		{
			ServiceCtrlStart();
			ExitProcess(0);
		}
		else if (lstrcmpi(lpCmdLine, L"/stop") == 0)
		{
			ServiceCtrlStop();
			ExitProcess(0);
		}
		if (ServiceRunState() != SERVICE_RUNNING)
		{
			if (IsServiceInstalled())
			{
				if (ServiceRunState() == SERVICE_STOPPED)
					ServiceCtrlStart();
				StartServiceCtrlDispatcher(st);
				ExitProcess(0);
			}
		}
		ServiceCtrlStop();
	}
#endif
	GetShellAllWnd();
	hInst = GetModuleHandle(NULL); // 将实例句柄存储在全局变量中
	INITCOMMONCONTROLSEX commonControls{};
	commonControls.dwSize = sizeof(commonControls);
	commonControls.dwICC = ICC_WIN95_CLASSES | ICC_BAR_CLASSES | ICC_LINK_CLASS;
	InitCommonControlsEx(&commonControls);
	ReadReg();
	g_autoUpdateEnabled = ReadTraySAutoUpdateSetting();
	if(!TraySave.bMonitorTips||!TraySave.bMonitor||TraySave.bMonitorTransparent)
		EnumWindows((WNDENUMPROC)FindSettingWindowFunc, 0);
	hMutex = CreateMutex(NULL, TRUE, L"_TrayS_");
	if (hMutex != NULL)
	{
		if (ERROR_ALREADY_EXISTS != GetLastError())
		{
			iMain = LoadIcon(hInst, MAKEINTRESOURCE(IDI_TRAYS));
			hDwmapi = LoadSystemLibrarySafe(L"dwmapi.dll");
		if (hDwmapi)
		{
			pDwmGetWindowAttribute = (pfnDwmGetWindowAttribute)GetProcAddress(hDwmapi, "DwmGetWindowAttribute");
		}
			// Keep the monitor at normal priority. Raising process priority can
			// starve Explorer or driver control threads during a transient stall.
			SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
			if (TraySave.bMonitorTemperature)
				LoadTemperatureDLL();
			pProcessTime = NULL;
			// TrayS only trims its own working set.  SeDebugPrivilege is not
			// required for that operation and unnecessarily broadens the process
			// token (which also makes security software flag the monitor).
			SYSTEM_INFO si;
			GetSystemInfo(&si);
			dNumProcessor = si.dwNumberOfProcessors;
			if (dNumProcessor == 0)
				dNumProcessor = 1;
			ppmu[0] = &pmu[0];
			ppmu[1] = &pmu[1];
			ppmu[2] = &pmu[2];
			ppmu[3] = &pmu[3];
			ppmu[4] = &pmu[4];
			ppmu[5] = &pmu[5];
			ppcu[0] = &pcu[0];
			ppcu[1] = &pcu[1];
			ppcu[2] = &pcu[2];
			ppcu[3] = &pcu[3];
			ppcu[4] = &pcu[4];
			ppcu[5] = &pcu[5];
//			g_hHeapWindowInfo = HeapCreate(NULL, 0, 0);			
// 
			// 执行应用程序初始化:
			if (!InitInstance(hInst, 0))
			{
#ifndef _DEBUG
				ExitProcess(0);
#else
				return 0;
#endif
			}
			// If temperature monitoring was already enabled and PawnIO is present
			// but denied to this normal tray token, request the broker authorization
			// once now. Later logons use the scheduled reader without UAC prompts.
			(void)TryAutoLaunchCpuSensorBrokerSetup(hMain);
			MSG msg;
			// 主消息循环:
			while (GetMessage(&msg, nullptr, 0, 0))
			{
				if (!IsDialogMessage(hMain, &msg) && !IsDialogMessage(hSetting, &msg))
				{
					TranslateMessage(&msg);
					DispatchMessage(&msg);
				}
			}
//			WaitForSingleObject(hThread, INFINITE);
// Ask workers to leave their loops before releasing shared resources.
			// A third-party API call can take longer than the normal shutdown
			// window.  Never use TerminateThread here: killing a thread while it
			// owns an SRW lock or is inside a loaded DLL leaves the process unable
			// to clean up and can make the UI appear hung forever.
			bRealClose = TRUE;
			BOOL workersStopped = TRUE;
			if (g_pawnIoSetupCancelEvent) SetEvent(g_pawnIoSetupCancelEvent);
			if (g_pawnIoSetupThread)
			{
				if (WaitForSingleObject(g_pawnIoSetupThread, 3000) != WAIT_OBJECT_0)
					workersStopped = FALSE;
				else ReapPawnIoSetupWorker();
			}
			if (hGetDataThread)
			{
				DWORD waitResult = WaitForSingleObject(hGetDataThread, 3000);
				if (waitResult == WAIT_OBJECT_0)
				{
					CloseHandle(hGetDataThread);
					hGetDataThread = NULL;
				}
				else
					workersStopped = FALSE;
			}
			if (hPriceThread)
			{
				DWORD waitResult = WaitForSingleObject(hPriceThread, 3000);
				if (waitResult == WAIT_OBJECT_0)
				{
					CloseHandle(hPriceThread);
					hPriceThread = NULL;
				}
				else
					workersStopped = FALSE;
			}
			if (!workersStopped)
			{
				// Do not unload PDH, iphlpapi, the temperature DLL, or the mapped
				// data while a worker may still be using them.  Process termination
				// is the bounded last-resort fallback and cannot leave a lock behind
				// for this process to wait on.
				ExitProcess(ERROR_TIMEOUT);
			}
			// The price worker is the only caller of the dynamically loaded
			// WinHTTP entry points. Once it has exited, release the module and
			// clear the function table instead of keeping winhttp.dll resident
			// for the lifetime of the process.
			UnloadWinHttp();
			AcquireSRWLockExclusive(&g_processLock);
			ClearProcessSnapshotUnlocked();
			ReleaseSRWLockExclusive(&g_processLock);
//			CloseHandle(hMainThread);
			if (IsWindow(hSetting))
				DestroyWindow(hSetting);
			CloseTaskBar();
			if (IsWindow(hMain))
				DestroyWindow(hMain);
			pShell_NotifyIcon(NIM_DELETE, &nid);
			DestroyIcon(iMain);
			DeleteObject(hFont);
			//free(ipinfo);
			if (hDwmapi)
				FreeLibrary(hDwmapi);
			if (hOleacc)
				FreeLibrary(hOleacc);
			SwitchPDH(FALSE);
			// The data thread owns the network snapshots while it is running.
			// Stop it above, then take the same lock used by the UI before
			// releasing the heap-backed adapter data and iphlpapi module.
			AcquireSRWLockExclusive(&g_networkLock);
			ClearNetworkSnapshotUnlocked();
			if (hIphlpapi)
			{
				FreeLibrary(hIphlpapi);
				hIphlpapi = NULL;
			}
			GetAdaptersAddressesT = NULL;
			GetIfTableT = NULL;
			getIfTable2 = NULL;
			freeMibTable = NULL;
			ReleaseSRWLockExclusive(&g_networkLock);
//			HeapDestroy(g_hHeapWindowInfo);
			if (hMutex)
				CloseHandle(hMutex);
			FreeTemperatureDLL();
			if (TrayData)
			{
				UnmapViewOfFile(TrayData);
				TrayData = NULL;
			}
			if (hMap)
			{
				CloseHandle(hMap);
				hMap = NULL;
			}
			if (hDesktopDC)
			{
				ReleaseDC(NULL, hDesktopDC);
				hDesktopDC = NULL;
			}
		}
	}
	if (hMap)
		CloseHandle(hMap);
	ExitProcess((UINT)0);
}
DWORD WINAPI GetPriceThreadProc(PVOID pParam)//获取行情线程
{
	while (!bRealClose)
	{
		if (!TrayData)
			break;
		DWORD dStart = GetTickCount();
		if (TraySave.bMonitorPrice)
		{
			if (TraySave.iPriceInterface[0] == 0)
				GetOKXPrice(TraySave.szPriceName1, TraySave.szOKXWeb, &TrayData->fLastPrice1, &TrayData->fOpenPrice1, TrayData->szLastPrice1, NULL);
			else
				GetSinaPrice(TraySave.szPriceName1, &TrayData->fLastPrice1, &TrayData->fOpenPrice1, TrayData->szLastPrice1, NULL);
			TrayData->szLastPrice1[7] = L'\0';
			if (TraySave.iPriceInterface[1] == 0)
				GetOKXPrice(TraySave.szPriceName2, TraySave.szOKXWeb, &TrayData->fLastPrice2, &TrayData->fOpenPrice2, TrayData->szLastPrice2, NULL);
			else
				GetSinaPrice(TraySave.szPriceName2, &TrayData->fLastPrice2, &TrayData->fOpenPrice2, TrayData->szLastPrice2, NULL);
			TrayData->szLastPrice2[7] = L'\0';
			if (TraySave.bTwoFour)
			{
				if (TraySave.iPriceInterface[2] == 0)
					GetOKXPrice(TraySave.szPriceName3, TraySave.szOKXWeb, &TrayData->fLastPrice3, &TrayData->fOpenPrice3, TrayData->szLastPrice3, NULL);
				else
					GetSinaPrice(TraySave.szPriceName3, &TrayData->fLastPrice3, &TrayData->fOpenPrice3, TrayData->szLastPrice3, NULL);
				TrayData->szLastPrice3[7] = L'\0';
				if (TraySave.iPriceInterface[3] == 0)
					GetOKXPrice(TraySave.szPriceName4, TraySave.szOKXWeb, &TrayData->fLastPrice4, &TrayData->fOpenPrice4, TrayData->szLastPrice4, NULL);
				else
					GetSinaPrice(TraySave.szPriceName4, &TrayData->fLastPrice4, &TrayData->fOpenPrice4, TrayData->szLastPrice4, NULL);
				TrayData->szLastPrice4[7] = L'\0';
			}
		}
		DWORD dTime = GetTickCount() - dStart;
		if (dTime < 888)
			Sleep(888 - dTime);
	}
	return 0;
}
DWORD dwIPSize = 0;
DWORD dwMISize = 0;
int iGetAddressTime = 10;//10秒一次获取网卡信息
static void ClearProcessSnapshotUnlocked()
{
	if (pProcessTime)
		HeapFree(GetProcessHeap(), 0, pProcessTime);
	pProcessTime = NULL;
	pProcessTimeCapacity = 0;
	nProcess = 0;
	ZeroMemory(pmu, sizeof(pmu));
	ZeroMemory(pcu, sizeof(pcu));
}

static BOOL EnsureProcessTimeBufferUnlocked(int processCount)
{
	if (processCount < 0)
		processCount = 0;
	if (processCount > (int)kMaxProcessTimeEntries - 32)
		processCount = (int)kMaxProcessTimeEntries - 32;
	SIZE_T requested = (SIZE_T)processCount + 32;
	if (requested < 32)
		requested = 32;
	if (requested > kMaxProcessTimeEntries)
		requested = kMaxProcessTimeEntries;
	if (pProcessTime && pProcessTimeCapacity >= requested)
		return TRUE;
	PROCESSTIME* newBuffer = (PROCESSTIME*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
		requested * sizeof(PROCESSTIME));
	if (!newBuffer)
		return FALSE;
	if (pProcessTime)
	{
		SIZE_T copyCount = pProcessTimeCapacity < requested ? pProcessTimeCapacity : requested;
		if (copyCount != 0)
			CopyMemory(newBuffer, pProcessTime, copyCount * sizeof(PROCESSTIME));
		HeapFree(GetProcessHeap(), 0, pProcessTime);
	}
	pProcessTime = newBuffer;
	pProcessTimeCapacity = requested;
	return TRUE;
}

static void ClearNetworkSnapshotUnlocked()
{
	// GetIfTable2 allocates its result with the provider's allocator.  Release
	// it through the matching FreeMibTable entry while iphlpapi is still loaded;
	// merely dropping the pointer leaks the table and can leave a stale pointer
	// for a subsequent refresh.
	if (mit2 && freeMibTable)
		freeMibTable(mit2);
	mit2 = NULL;
	HeapFree(GetProcessHeap(), 0, piaa);
	piaa = NULL;
	HeapFree(GetProcessHeap(), 0, traffic);
	traffic = NULL;
	HeapFree(GetProcessHeap(), 0, mi);
	mi = NULL;
	nTraffic = 0;
	dwIPSize = 0;
	dwMISize = 0;
}

DWORD WINAPI GetDataThreadProc(PVOID pParam)//获取温度占用硬盘线程
{	
	while (!bRealClose)
	{
		if (!TrayData)
			break;
		DWORD dStart = GetTickCount();
		if (TraySave.bMonitor)
		{
			GlobalMemoryStatusEx(&MemoryStatusEx);
			if (TraySave.bMonitorDisk)
			{
				TraySave.bMonitorPDH = TRUE;
				if (TraySave.bMonitorUsage == FALSE)
					GetPDH(FALSE, TRUE);
			}
			if (TraySave.bMonitorUsage)
			{
				iCPU = GetCPUUseRate();
			}
			if (IsWindow(hTaskTips))
			{
				GetProcessMemUsage();
				GetProcessCpuUsage();
			}
			else
			{
				AcquireSRWLockExclusive(&g_processLock);
				if (pProcessTime != NULL)
					ClearProcessSnapshotUnlocked();
				ReleaseSRWLockExclusive(&g_processLock);
			}
			if (TraySave.bMonitorTemperature)
			{
				AcquireSRWLockShared(&g_temperatureLock);
				DWORD sampledSecondaryTemperature = 0;
				DWORD sampledHddTemperature = 0;
				// CPU temperature is not limited to the optional managed monitor:
				// GetCpuTemp prefers the hardware package sensor when available,
				// then falls back to the Windows/ACPI thermal-zone path. Keep the
				// sample local until all providers finish so painting never sees a
				// temporary zero between consecutive readings.
				DWORD sampledCpuTemperature = static_cast<DWORD>(GetCpuTemp(1,
					&sampledSecondaryTemperature, &sampledHddTemperature));
				// Vendor APIs are a safe supplemental path when the managed monitor
				// has no GPU sensor (common with hybrid/older AMD drivers). They do
				// not read CPU MSRs and therefore do not reintroduce WinRing0 risk.
				if (!hOHMA || sampledSecondaryTemperature == 0)
				{
					int iATITemperature = 0;
					int iNVTemperature = 0;
					if (hNVDLL)
					{
						for (int GpuIndex = 0; GpuIndex < NVAPI_MAX_PHYSICAL_GPUS; GpuIndex++)
						{
							if (hPhysicalGpu[GpuIndex] != 0 && NvAPI_GPU_GetThermalSettings != NULL)
							{
								NV_GPU_THERMAL_SETTINGS currentTemp = {};
								currentTemp.version = NV_GPU_THERMAL_SETTINGS_VER;
								// NVAPI expects a zero-based thermal-sensor index here;
								// 15 is a target mask, not a valid sensor index on all
								// driver generations.
								if (NvAPI_GPU_GetThermalSettings(hPhysicalGpu[GpuIndex], 0, &currentTemp) == 0 &&
									currentTemp.count > 0 && currentTemp.count <= MAX_THERMAL_SENSORS_PER_GPU)
								{
									for (NvU32 sensorIndex = 0; sensorIndex < currentTemp.count; ++sensorIndex)
									{
										const auto& sensor = currentTemp.sensor[sensorIndex];
										if ((sensor.target == NVAPI_THERMAL_TARGET_GPU || sensor.target == NVAPI_THERMAL_TARGET_ALL) &&
											sensor.currentTemp >= 0 && sensor.currentTemp <= 255)
										{
										if (static_cast<int>(sensor.currentTemp) > iNVTemperature)
											iNVTemperature = static_cast<int>(sensor.currentTemp);
										}
									}
								}
							}
						}
					}

					if (hATIDLL && ADL_Overdrive5_Temperature_Get)
					{
						int adapterCount = 1;
						int reportedAdapterCount = 0;
						if (ADL_Adapter_NumberOfAdapters_Get &&
							ADL_Adapter_NumberOfAdapters_Get(&reportedAdapterCount) == ADL_OK &&
							reportedAdapterCount > 0 && reportedAdapterCount <= 256)
							adapterCount = reportedAdapterCount;
						for (int adapterIndex = 0; adapterIndex < adapterCount; ++adapterIndex)
						{
							if (ADL_Adapter_Active_Get)
							{
								int active = 0;
								if (ADL_Adapter_Active_Get(adapterIndex, &active) != ADL_OK || active == 0)
									continue;
							}
							adlTemperature.iSize = sizeof(ADLTemperature);
							adlTemperature.iTemperature = 0;
							if (ADL_Overdrive5_Temperature_Get(adapterIndex, 0, &adlTemperature) == ADL_OK &&
								adlTemperature.iTemperature >= 0 && adlTemperature.iTemperature <= 255000)
							{
								int adapterTemperature = adlTemperature.iTemperature / 1000;
								if (adapterTemperature > iATITemperature)
									iATITemperature = adapterTemperature;
							}
						}
					}
						if (iATITemperature < 0 || iATITemperature > 255)
							iATITemperature = 0;
						if (iATITemperature != 0 || iNVTemperature != 0)
					{
						if (iATITemperature > iNVTemperature)
							sampledSecondaryTemperature = static_cast<DWORD>(iATITemperature);
						else
							sampledSecondaryTemperature = static_cast<DWORD>(iNVTemperature);
					}
				}
				PublishTemperatureSample(sampledCpuTemperature, sampledSecondaryTemperature,
					sampledHddTemperature);
				ReleaseSRWLockShared(&g_temperatureLock);
			}
			if (TraySave.bMonitorTraffic)
			{
				AcquireSRWLockExclusive(&g_networkLock);
				if (hIphlpapi == NULL)
				{
					hIphlpapi = LoadSystemLibrarySafe(L"iphlpapi.dll");
					if (hIphlpapi)
					{
						GetAdaptersAddressesT = (pfnGetAdaptersAddresses)GetProcAddress(hIphlpapi, "GetAdaptersAddresses");
						getIfTable2 = (pfnGetIfTable2)GetProcAddress(hIphlpapi, "GetIfTable2");
						freeMibTable = (pfnFreeMibTable)GetProcAddress(hIphlpapi, "FreeMibTable");
						// Windows Vista and later expose GetIfTable2, but a damaged
						// or compatibility iphlpapi may omit FreeMibTable.  Resolve
						// the legacy API as a fallback instead of calling a null pointer.
						if (getIfTable2 == NULL || freeMibTable == NULL)
							GetIfTableT = (pfnGetIfTable)GetProcAddress(hIphlpapi, "GetIfTable");
					}
				}
				if (hIphlpapi && GetAdaptersAddressesT && ((getIfTable2 && freeMibTable) || GetIfTableT))
				{
					PIP_ADAPTER_ADDRESSES paa = NULL;
					if (iGetAddressTime == 10)
					{
						// First query only asks for the required size. Passing the
						// previous heap pointer here is unsafe when the adapter list
						// has been rebuilt by Windows. Keep the returned size bounded
						// before using it in HeapAlloc.
						ULONG requiredIPSize = 0;
						ULONG addressStatus = GetAdaptersAddressesT(AF_UNSPEC, 0, NULL, NULL, &requiredIPSize);
						dwIPSize = 0;
						if (addressStatus == ERROR_BUFFER_OVERFLOW &&
							IsReasonableNetworkBufferSize(requiredIPSize, kMaxAdapterAddressBytes))
						{
							PIP_ADAPTER_ADDRESSES newPiaa = (PIP_ADAPTER_ADDRESSES)HeapAlloc(
								GetProcessHeap(), HEAP_ZERO_MEMORY, requiredIPSize);
							if (newPiaa)
							{
								ULONG newIPSize = requiredIPSize;
								ULONG newAddressStatus = GetAdaptersAddressesT(AF_UNSPEC, 0, NULL, newPiaa, &newIPSize);
								// Adapter changes can race the size probe (for example while a
								// Wi-Fi or VPN interface is reconnecting).  Allow one bounded
								// resize/retry, but never loop on a provider-controlled size.
								if (newAddressStatus == ERROR_BUFFER_OVERFLOW &&
									newIPSize > requiredIPSize &&
									IsReasonableNetworkBufferSize(newIPSize, kMaxAdapterAddressBytes))
								{
									PIP_ADAPTER_ADDRESSES resizedPiaa = (PIP_ADAPTER_ADDRESSES)HeapReAlloc(
										GetProcessHeap(), HEAP_ZERO_MEMORY, newPiaa, newIPSize);
									if (resizedPiaa)
									{
										newPiaa = resizedPiaa;
										requiredIPSize = newIPSize;
										newIPSize = requiredIPSize;
										newAddressStatus = GetAdaptersAddressesT(AF_UNSPEC, 0, NULL, newPiaa, &newIPSize);
									}
								}
								if (newAddressStatus == ERROR_SUCCESS &&
									newIPSize >= sizeof(IP_ADAPTER_ADDRESSES) &&
									newIPSize <= requiredIPSize)
								{
									int n = 0;
									DWORD adapterWalk = 0;
									for (paa = newPiaa; paa && adapterWalk++ < (DWORD)kMaxTrafficEntries * 4u && n < kMaxTrafficEntries; paa = paa->Next)
									{
										if (paa->IfType != IF_TYPE_SOFTWARE_LOOPBACK && paa->IfType != IF_TYPE_TUNNEL)
											++n;
									}
									// Keep counters only when adapter identities remain in the
									// same order. Windows may reorder this list after reconnect.
									BOOL preserveCounters = (n > 0 && n == nTraffic && traffic != NULL);
									if (preserveCounters)
									{
										int index = 0;
										adapterWalk = 0;
										for (PIP_ADAPTER_ADDRESSES candidate = newPiaa;
											candidate && adapterWalk++ < (DWORD)kMaxTrafficEntries * 4u && index < n;
											candidate = candidate->Next)
										{
											if (candidate->IfType == IF_TYPE_SOFTWARE_LOOPBACK || candidate->IfType == IF_TYPE_TUNNEL)
												continue;
											if (traffic[index].IfIndex == 0 || traffic[index].IfIndex != candidate->IfIndex)
											{
												preserveCounters = FALSE;
												break;
											}
											++index;
										}
										if (index != n)
											preserveCounters = FALSE;
									}
									// Allocate a matching counter array before replacing the
									// old snapshot. On failure, keep the old pair intact.
									TRAFFIC* newTraffic = traffic;
									BOOL replaceSnapshot = TRUE;
									if (n != nTraffic || (n == 0 && traffic != NULL) || (n > 0 && traffic == NULL))
									{
										newTraffic = NULL;
										if (n > 0)
											newTraffic = (TRAFFIC*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
												(SIZE_T)n * sizeof(TRAFFIC));
										if (n > 0 && newTraffic == NULL)
											replaceSnapshot = FALSE;
									}
									if (replaceSnapshot)
									{
										if (!preserveCounters && newTraffic == traffic && traffic != NULL)
											ZeroMemory(traffic, (SIZE_T)n * sizeof(TRAFFIC));
										if (newTraffic != traffic)
											HeapFree(GetProcessHeap(), 0, traffic);
										traffic = newTraffic;
										nTraffic = n;
										HeapFree(GetProcessHeap(), 0, piaa);
										piaa = newPiaa;
										dwIPSize = newIPSize;
										newPiaa = NULL;
									}
								}
								else if (newAddressStatus == ERROR_NO_DATA)
								{
									// All adapters disappeared between the two calls.
									ClearNetworkSnapshotUnlocked();
								}
							}
							HeapFree(GetProcessHeap(), 0, newPiaa);
						}
						else if (addressStatus == ERROR_SUCCESS || addressStatus == ERROR_NO_DATA ||
							(addressStatus == ERROR_BUFFER_OVERFLOW && requiredIPSize == 0))
						{
							// No adapters are currently reported, or the provider returned
							// an unusable size. Do not keep stale state forever.
							ClearNetworkSnapshotUnlocked();
						}
						iGetAddressTime = 0;
					}
					else
						iGetAddressTime++;
					if (nTraffic > 0 && piaa && traffic)
					{
						ULONG64 m_in_bytes = 0;
						ULONG64 m_out_bytes = 0;
						if (getIfTable2 && freeMibTable)
						{
							mit2 = NULL;
							if (getIfTable2(&mit2) == NO_ERROR && mit2)
							{
								DWORD ifEntryCount = mit2->NumEntries;
								if (ifEntryCount > kMaxIfTableEntries)
									ifEntryCount = kMaxIfTableEntries;
								for (DWORD i = 0; i < ifEntryCount; i++)
								{
									int l = 0;
									DWORD adapterWalk = 0;
									paa = &piaa[0];
									while (paa && adapterWalk++ < (DWORD)kMaxTrafficEntries * 4u)
									{
										if (paa->IfType != IF_TYPE_SOFTWARE_LOOPBACK && paa->IfType != IF_TYPE_TUNNEL)
										{
											if (l >= nTraffic)
												break;
											if (paa->IfIndex == mit2->Table[i].InterfaceIndex)
											{
												traffic[l].IfIndex = paa->IfIndex;
												traffic[l].in_byte = (mit2->Table[i].InOctets >= traffic[l].in_bytes) ?
													(mit2->Table[i].InOctets - traffic[l].in_bytes) : mit2->Table[i].InOctets;
												traffic[l].out_byte = (mit2->Table[i].OutOctets >= traffic[l].out_bytes) ?
													(mit2->Table[i].OutOctets - traffic[l].out_bytes) : mit2->Table[i].OutOctets;
												traffic[l].in_bytes = mit2->Table[i].InOctets;
												traffic[l].out_bytes = mit2->Table[i].OutOctets;
												traffic[l].IP4[0] = L'\0';
													PIP_ADAPTER_UNICAST_ADDRESS pUnicast = paa->FirstUnicastAddress;
													DWORD unicastWalk = 0;
													while (pUnicast && unicastWalk++ < 64)
												{
													if (pUnicast->Address.lpSockaddr && AF_INET == pUnicast->Address.lpSockaddr->sa_family)// IPV4 地址，使用 IPV4 转换
													{
														void* pAddr = &((sockaddr_in*)pUnicast->Address.lpSockaddr)->sin_addr;
														byte* bp = (byte*)pAddr;
														wsprintf(traffic[l].IP4, L"%d.%d.%d.%d", bp[0], bp[1], bp[2], bp[3]);
														break;
													}
													//											else if (AF_INET6 == pUnicast->Address.lpSockaddr->sa_family)// IPV6 地址，使用 IPV6 转换
													//												inet_ntop(PF_INET6, &((sockaddr_in6*)pUnicast->Address.lpSockaddr)->sin6_addr, IP, sizeof(IP));
													pUnicast = pUnicast->Next;
												}
												if (paa->FriendlyName)
													lstrcpynW(traffic[l].FriendlyName, paa->FriendlyName, ARRAYSIZE(traffic[l].FriendlyName));
												else
													traffic[l].FriendlyName[0] = L'\0';
												if (lstrlen(traffic[l].FriendlyName) > 19)
												{
													traffic[l].FriendlyName[16] = L'.';
													traffic[l].FriendlyName[17] = L'.';
													traffic[l].FriendlyName[18] = L'.';
													traffic[l].FriendlyName[19] = L'\0';
												}
												if (paa->AdapterName)
													lstrcpynA(traffic[l].AdapterName, paa->AdapterName, ARRAYSIZE(traffic[l].AdapterName));
												else
													traffic[l].AdapterName[0] = '\0';
												if (TraySave.AdpterName[0] == L'\0' ||
													(traffic[l].AdapterName[0] != '\0' && lstrcmpA(traffic[l].AdapterName, TraySave.AdpterName) == 0))
												{
													m_in_bytes = SaturatingAddUlong64(m_in_bytes, mit2->Table[i].InOctets);
													m_out_bytes = SaturatingAddUlong64(m_out_bytes, mit2->Table[i].OutOctets);
												}

											}
																++l;
																paa = paa->Next;
																}
								}
								}
							}
							if (mit2)
								freeMibTable(mit2);
							mit2 = NULL;
						}
						else if (GetIfTableT)
						{
							ULONG tableSize = IsReasonableNetworkBufferSize(dwMISize, kMaxIfTableBytes) ? dwMISize : 0;
							DWORD tableStatus = GetIfTableT(mi, &tableSize, FALSE);
							if (tableStatus == ERROR_INSUFFICIENT_BUFFER &&
								IsReasonableNetworkBufferSize(tableSize, kMaxIfTableBytes))
							{
								PMIB_IFTABLE newMi = (PMIB_IFTABLE)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, tableSize);
								if (newMi)
								{
									ULONG newTableSize = tableSize;
									if (GetIfTableT(newMi, &newTableSize, FALSE) == NO_ERROR &&
										newTableSize <= tableSize && IsValidIfTableBuffer(newMi, newTableSize))
									{
										HeapFree(GetProcessHeap(), 0, mi);
										mi = newMi;
										dwMISize = newTableSize;
										newMi = NULL;
									}
									HeapFree(GetProcessHeap(), 0, newMi);
								}
							}
							if (IsValidIfTableBuffer(mi, dwMISize))
							{
								DWORD ifEntryCount = mi->dwNumEntries;
								SIZE_T maxEntriesBySize = (dwMISize - FIELD_OFFSET(MIB_IFTABLE, table)) / sizeof(MIB_IFROW);
								if ((SIZE_T)ifEntryCount > maxEntriesBySize)
									ifEntryCount = (DWORD)maxEntriesBySize;
								if (ifEntryCount > kMaxIfTableEntries)
									ifEntryCount = kMaxIfTableEntries;
								for (DWORD i = 0; i < ifEntryCount; i++)
								{
								int l = 0;
								DWORD adapterWalk = 0;
								paa = &piaa[0];
								while (paa && adapterWalk++ < (DWORD)kMaxTrafficEntries * 4u)
								{
									if (paa->IfType != IF_TYPE_SOFTWARE_LOOPBACK && paa->IfType != IF_TYPE_TUNNEL)
									{
										if (l >= nTraffic)
											break;
										if (paa->IfIndex == mi->table[i].dwIndex)
										{
											traffic[l].IfIndex = paa->IfIndex;
											traffic[l].in_byte = (mi->table[i].dwInOctets >= traffic[l].in_bytes) ?
												(mi->table[i].dwInOctets - traffic[l].in_bytes) : mi->table[i].dwInOctets;
											traffic[l].out_byte = (mi->table[i].dwOutOctets >= traffic[l].out_bytes) ?
												(mi->table[i].dwOutOctets - traffic[l].out_bytes) : mi->table[i].dwOutOctets;
											traffic[l].in_bytes = mi->table[i].dwInOctets;
											traffic[l].out_bytes = mi->table[i].dwOutOctets;

											traffic[l].IP4[0] = L'\0';
											PIP_ADAPTER_UNICAST_ADDRESS pUnicast = paa->FirstUnicastAddress;
											DWORD unicastWalk = 0;
											//							char IP[130];
											while (pUnicast && unicastWalk++ < 64)
											{
												if (pUnicast->Address.lpSockaddr && AF_INET == pUnicast->Address.lpSockaddr->sa_family)// IPV4 地址，使用 IPV4 转换
												{
													void* pAddr = &((sockaddr_in*)pUnicast->Address.lpSockaddr)->sin_addr;
													byte* bp = (byte*)pAddr;
													wsprintf(traffic[l].IP4, L"%d.%d.%d.%d", bp[0], bp[1], bp[2], bp[3]);
													break;
												}
												//								else if (AF_INET6 == pUnicast->Address.lpSockaddr->sa_family)// IPV6 地址，使用 IPV6 转换
												//									inet_ntop(PF_INET6, &((sockaddr_in6*)pUnicast->Address.lpSockaddr)->sin6_addr, IP, sizeof(IP));
												pUnicast = pUnicast->Next;
											}
											//							MultiByteToWideChar(CP_ACP, 0, IP, 15, traffic[l].IP4, 15);
											if (paa->FriendlyName)
												lstrcpynW(traffic[l].FriendlyName, paa->FriendlyName, ARRAYSIZE(traffic[l].FriendlyName));
											else
												traffic[l].FriendlyName[0] = L'\0';
											if (lstrlen(traffic[l].FriendlyName) > 19)
											{
												traffic[l].FriendlyName[16] = L'.';
												traffic[l].FriendlyName[17] = L'.';
												traffic[l].FriendlyName[18] = L'.';
												traffic[l].FriendlyName[19] = L'\0';
											}
											if (paa->AdapterName)
												lstrcpynA(traffic[l].AdapterName, paa->AdapterName, ARRAYSIZE(traffic[l].AdapterName));
											else
												traffic[l].AdapterName[0] = '\0';
											//							wcsncpy_s(traffic[l].FriendlyName, 24, paa->FriendlyName,24);
											if (TraySave.AdpterName[0] == L'\0' ||
												(traffic[l].AdapterName[0] != '\0' && lstrcmpA(traffic[l].AdapterName, TraySave.AdpterName) == 0))
											{
														m_in_bytes = SaturatingAddUlong64(m_in_bytes, mi->table[i].dwInOctets);
														m_out_bytes = SaturatingAddUlong64(m_out_bytes, mi->table[i].dwOutOctets);
											}
										}
														++l;
									paa = paa->Next;
							}
								}
							}
							}
						}
						if (TrayData->m_last_in_bytes != 0)
						{
							// Interface counters can reset when an adapter reconnects.
							// Avoid displaying an enormous wrapped value in that case.
							TrayData->s_in_byte = (m_in_bytes >= TrayData->m_last_in_bytes) ?
								(m_in_bytes - TrayData->m_last_in_bytes) : m_in_bytes;
							TrayData->s_out_byte = (m_out_bytes >= TrayData->m_last_out_bytes) ?
								(m_out_bytes - TrayData->m_last_out_bytes) : m_out_bytes;
							/*
														s_in_bytes[iBytes] = s_in_byte / 1024;
														s_out_bytes[iBytes] = s_out_byte / 1024;
														if (iBytes == rNum-1)
															iBytes = 0;
														else
															++iBytes;
							*/
						}
						TrayData->m_last_out_bytes = m_out_bytes;
						TrayData->m_last_in_bytes = m_in_bytes;
					}
				}
				ReleaseSRWLockExclusive(&g_networkLock);
			}
			/*
					else
					{
						if (hIphlpapi)
						{
							FreeLibrary(hIphlpapi);
							hIphlpapi = NULL;
						}
					}
			*/
			if (TraySave.bMonitor)
			{
				if (IsWindowVisible(hTaskTips))
					::InvalidateRect(hTaskTips, NULL, TRUE);
				// The monitor belongs to the UI thread.  Invalidate it there instead
				// of touching a modeless dialog from this worker thread; cross-thread
				// painting can leave a layered popup visible with an old/empty frame.
				if (IsWindow(hMain))
					PostMessage(hMain, WM_APP_TRAYS_MONITOR_REFRESH, 0, 0);
				DWORD dm = GetSystemUsesLightThemeSafe();
				if (dm != bThemeMode)
				{
					PostMessage(hMain, WM_APP_TRAYS_THEME_CHANGED, 0, 0);
					bThemeMode = dm;
				}

			}
		}
		DWORD dTime = GetTickCount() - dStart;
		if (dTime < 988)
			Sleep(988 - dTime);
	}
	return 0;
}
//
//   函数: InitInstance(HINSTANCE, int)
//
//   目标: 保存实例句柄并创建主窗口
//
//   注释:
//
//        在此函数中，我们在全局变量中保存实例句柄并
//        创建和显示主程序窗口。
//
BOOL InitInstance(HINSTANCE hInstance, int nCmdShow)
{
	hMain = ::CreateDialog(hInst, MAKEINTRESOURCE(IDD_MAIN), NULL, (DLGPROC)MainProc);
	if (!hMain)
	{
		TraySRuntimeLog(L"InitInstance CreateDialog(IDD_MAIN) failed");
		return FALSE;
	}
	TraySRuntimeLog(L"InitInstance main dialog created");
	////////////////////////////////////////////////////////////当前DPI
	hDesktopDC = GetDC(NULL);
	HDC hdc = GetDC(hMain);
	iDPI = GetDeviceCaps(hdc, LOGPIXELSY);
	::ReleaseDC(hMain, hdc);
//	EnableNonClientDpiScaling(hMain);
	//////////////////////////////////////////////////////////////////创建程序全屏时消息
	APPBARDATA abd{};
	abd.cbSize = sizeof(abd);
	abd.hWnd = hMain;
	abd.uCallbackMessage = MSG_APPBAR_MSGID;
	pSHAppBarMessage(ABM_NEW, &abd);
	bThemeMode = GetSystemUsesLightThemeSafe();
	//////////////////////////////////////////////////////////////////////////////////设置通知栏图标
	 nid.cbSize = sizeof(NOTIFYICONDATA);
	nid.uID = WM_IAWENTRAY;
	nid.hWnd = hMain;
	nid.hIcon = iMain;
	nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
	nid.uCallbackMessage = WM_IAWENTRAY;
	//			nid.dwInfoFlags = NIIF_INFO;
	LoadString(hInst, IDS_TIPS, nid.szTip, 88);
	if (TraySave.bTrayIcon)
		pShell_NotifyIcon(NIM_ADD, &nid);

	 MemoryStatusEx.dwLength = sizeof(MEMORYSTATUSEX);
	GlobalMemoryStatusEx(&MemoryStatusEx);
	if (TraySave.bMonitor)
	{
		AdjustWindowPos();
	}
	SetTimer(hMain, 3, TraySave.FlushTime, NULL);//自定时间处理监控窗口位置和任务栏透明
	SetTimer(hMain, 6, 1000, NULL);//每秒处理任务栏图标
	SetTimer(hMain, 11, 6000, NULL);//内存释放
	SetTimer(hMain, 3000, 3000, NULL);//每三秒重新读取系统窗口
	if (g_autoUpdateEnabled)
		SetTimer(hMain, TRAYS_UPDATE_START_TIMER, 30000, NULL);
	hGetDataThread = CreateThread(NULL, 0, GetDataThreadProc, 0, 0, 0);
	hPriceThread = CreateThread(NULL, 0, GetPriceThreadProc, 0, 0, 0);
	return TRUE;
}
BOOL Find(IAccessible* paccParent, int iRole, IAccessible** paccChild)//查找任务图标UI
{
	if (paccParent == NULL || paccChild == NULL)
		return FALSE;
	*paccChild = NULL;
	HRESULT hr;
	long numChildren = 0;
	unsigned long numFetched = 0;
	VARIANT varChild;
	int indexCount;
	IAccessible* pChild = NULL;
	IEnumVARIANT* pEnum = NULL;
	IDispatch* pDisp = NULL;
	BOOL found = false;
	//Get the IEnumVARIANT interface
	hr = paccParent->QueryInterface(IID_IEnumVARIANT, (PVOID*)&pEnum);
	if (pEnum)
		pEnum->Reset();
	// Get child count
	if (paccParent->get_accChildCount(&numChildren) != S_OK || numChildren <= 0)
	{
		if (pEnum)
			pEnum->Release();
		return FALSE;
	}
	for (indexCount = 1; indexCount <= numChildren && !found; indexCount++)
	{
		pChild = NULL;
		VariantInit(&varChild);
		if (pEnum)
		{
			hr = pEnum->Next(1, &varChild, &numFetched);
			if (hr != S_OK)
			{
				VariantClear(&varChild);
				break;
			}
		}
		else
		{
			varChild.vt = VT_I4;
			varChild.lVal = indexCount;
		}
		if (varChild.vt == VT_I4)
		{
			pDisp = NULL;
			hr = paccParent->get_accChild(varChild, &pDisp);
		}
		else
			pDisp = varChild.pdispVal;
		if (pDisp)
		{
			hr = pDisp->QueryInterface(IID_IAccessible, (void**)&pChild);
			if (varChild.vt == VT_I4)
				pDisp->Release();
		}
		if (pChild)
		{
			VARIANT self;
			VariantInit(&self);
			self.vt = VT_I4;
			self.lVal = CHILDID_SELF;
			VARIANT varState;
			VariantInit(&varState);
			if (pChild->get_accState(self, &varState) == S_OK &&
				varState.vt == VT_I4 && (varState.lVal & STATE_SYSTEM_INVISIBLE) == 0)
			{
				VARIANT varRole;
				VariantInit(&varRole);
				if (pChild->get_accRole(self, &varRole) == S_OK && varRole.vt == VT_I4 && varRole.lVal == iRole)
				{
					*paccChild = pChild;
					pChild = NULL;
					found = true;
				}
				VariantClear(&varRole);
			}
			VariantClear(&varState);
			VariantClear(&self);
		}
		if (!found && pChild)
		{
			//			found = Find(pCAcc, iRole, paccChild);
			//			if (*paccChild != pCAcc)
			pChild->Release();
		}
		VariantClear(&varChild);
	}
	if (pEnum)
		pEnum->Release();
	return found;
}
int oleft=0, otop=0;
int iIconsWidth=0;
static int GetTaskbarListInset(const RECT& taskRect, const RECT& trayRect, BOOL vertical,
	int monitorInset, BOOL monitorAtLeadingEdge)
{
	int leading = vertical ? taskRect.top - trayRect.top : taskRect.left - trayRect.left;
	int trailing = vertical ? trayRect.bottom - taskRect.bottom : trayRect.right - taskRect.right;
	if (monitorInset > 0)
	{
		if (monitorAtLeadingEdge)
			leading += monitorInset;
		else
			trailing += monitorInset;
	}
	return leading > trailing ? leading : trailing;
}

void SetTaskBarPos(HWND hTaskListWnd, HWND hTrayWnd, HWND hTaskWnd, HWND hReBarWnd, BOOL bMainTray)//设置任务栏图标位置
{
	if (!IsWindow(hTaskListWnd) || !IsWindow(hTrayWnd) || !IsWindow(hTaskWnd) || !IsWindow(hReBarWnd))
		return;
	if (hOleacc == NULL)
	{
		hOleacc = LoadSystemLibrarySafe(L"oleacc.dll");
		if (hOleacc)
		{
			AccessibleObjectFromWindowT = (pfnAccessibleObjectFromWindow)GetProcAddress(hOleacc, "AccessibleObjectFromWindow");
			AccessibleChildrenT = (pfnAccessibleChildren)GetProcAddress(hOleacc, "AccessibleChildren");
		}
	}
	if (hOleacc == NULL || AccessibleObjectFromWindowT == NULL || AccessibleChildrenT == NULL)
		return;
	IAccessible* pAcc = NULL;
	if (AccessibleObjectFromWindowT(hTaskListWnd, OBJID_WINDOW, IID_IAccessible, (void**)&pAcc) != S_OK)
		return;
	IAccessible* paccChlid = NULL;
	BOOL found = Find(pAcc, 22, &paccChlid);
	pAcc->Release();
	if (!found || paccChlid == NULL)
		return;
	long childCount;
	long returnCount = 0;
	LONG left, top, width, height;
	LONG ol = 0, ot = 0;
	int tWidth = 0;
	int tHeight = 0;
	if (paccChlid)
	{
		if (paccChlid->get_accChildCount(&childCount) != S_OK || childCount <= 0 || childCount > 4096)
		{
			paccChlid->Release();
			return;
		}
		if (childCount > 0 && childCount <= 4096)
		{
			VARIANT* pArray = (VARIANT*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(VARIANT) * childCount);
			if (pArray && AccessibleChildrenT(paccChlid, 0L, childCount, pArray, &returnCount) == S_OK)
			{
				if (returnCount < 0 || returnCount > childCount)
					returnCount = 0;
				for (int x = 0; x < returnCount; x++)
				{
					VARIANT vtChild = pArray[x];
					{

						VARIANT varState;
						VariantInit(&varState);
						if (paccChlid->get_accState(vtChild, &varState) == S_OK &&
							varState.vt == VT_I4 && (varState.lVal & STATE_SYSTEM_INVISIBLE) == 0)
						{
							VARIANT varRole;
							VariantInit(&varRole);
							if (paccChlid->get_accRole(vtChild, &varRole) == S_OK &&
								varRole.vt == VT_I4 && (varRole.lVal == 0x2b || varRole.lVal == 0x39))
							{
								if (paccChlid->accLocation(&left, &top, &width, &height, vtChild) == S_OK)
								{
									if (ol != left)
									{
										tWidth += width;
										ol = left;
									}
									if (ot != top)
									{
										tHeight += height;
										ot = top;
									}
								}
							}
							VariantClear(&varRole);
						}
						VariantClear(&varState);
					}
				}
			}
			if (pArray)
			{
				for (LONG x = 0; x < returnCount; ++x)
					VariantClear(&pArray[x]);
			}
			HeapFree(GetProcessHeap(), 0, pArray);
		}
		paccChlid->Release();
	}
	else
		return;
	if (bMainTray)
		iIconsWidth = tWidth;
	if (tWidth <= 0 || tHeight <= 0)
		return;
	RECT lrc, src, trc;
	if (!GetWindowRect(hTaskListWnd, &lrc) || !GetWindowRect(hTrayWnd, &src) || !GetWindowRect(hTaskWnd, &trc))
		return;
	BOOL Vertical = FALSE;
	if (src.right - src.left < src.bottom - src.top)
		Vertical = TRUE;
	SendMessage(hReBarWnd, WM_SETREDRAW, TRUE, 0);
	int lr, tb;
	int monitorInset = 0;
	BOOL monitorAtLeadingEdge = TraySave.bMonitorLeft;
	if (bMainTray && TraySave.bMonitor && !TraySave.bMonitorFloat)
		monitorInset = Vertical ? mHeight : mWidth;
	lr = GetTaskbarListInset(trc, src, FALSE, monitorInset, monitorAtLeadingEdge);
	tb = GetTaskbarListInset(trc, src, TRUE, monitorInset, monitorAtLeadingEdge);
	int nleft, ntop;
	if ((TraySave.iPos == 2 || (Vertical == FALSE && tWidth >= trc.right - trc.left - lr) || (Vertical && tHeight >= trc.bottom - trc.top - tb)) && TraySave.iPos != 0)
	{
		if (Vertical)
		{
			ntop = trc.bottom - trc.top - tHeight;
			if (TraySave.bMonitorLeft == FALSE && TraySave.bMonitor && bMainTray && TraySave.bMonitorFloat == FALSE)
				ntop -= mHeight + 2;
		}
		else
		{
			nleft = trc.right - trc.left - tWidth;
			if (TraySave.bMonitorLeft == FALSE && TraySave.bMonitor && bMainTray && TraySave.bMonitorFloat == FALSE)
				nleft -= mWidth + 2;
		}
	}
	else if (TraySave.iPos == 0)
	{
		if (TraySave.bMonitorLeft && TraySave.bMonitor && bMainTray && TraySave.bMonitorFloat == FALSE)
		{
			nleft = mWidth;
			ntop = mHeight;
		}
		else
		{
			nleft = 0;
			ntop = 0;
			if (TraySave.bMonitor == FALSE)
			{
				SetTimer(hMain, 11, 1000, NULL);
			}
		}
	}
	else if (TraySave.iPos == 1)
	{
		if (Vertical)
			ntop = src.top + (src.bottom - src.top) / 2 - trc.top - tHeight / 2;
		else
			nleft = src.left + (src.right - src.left) / 2 - trc.left - tWidth / 2;
		if (bMainTray)
		{
			if (Vertical)
				ntop -= 2;
			else
				nleft -= 2;
		}
	}
	if (Vertical)
	{
		if (bMainTray)
			otop = ntop;
		POINT current{ lrc.left, lrc.top };
		MapWindowPoints(NULL, GetParent(hTaskListWnd), &current, 1);
		if (current.y != ntop)
			SetWindowPos(hTaskListWnd, 0, 0, ntop, lrc.right - lrc.left, lrc.bottom - lrc.top,
				SWP_NOSIZE | SWP_ASYNCWINDOWPOS | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSENDCHANGING);
	}
	else
	{
		if (bMainTray)
			oleft = nleft;
		POINT current{ lrc.left, lrc.top };
		MapWindowPoints(NULL, GetParent(hTaskListWnd), &current, 1);
		if (current.x != nleft)
			SetWindowPos(hTaskListWnd, 0, nleft, 0, lrc.right - lrc.left, lrc.bottom - lrc.top,
				SWP_NOSIZE | SWP_ASYNCWINDOWPOS | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOSENDCHANGING);
	}
	ShowWindow(hTaskWnd, SW_SHOWNOACTIVATE);
}
int otleft, ottop;
int otwidth = -1, otheight = -1;
static int MeasureTextWidth(HDC dc, LPCWSTR text)
{
	if (!dc || !text || !text[0])
		return 0;
	SIZE size{};
	if (!GetTextExtentPoint32W(dc, text, lstrlenW(text), &size) || size.cx < 0)
		return 0;
	return size.cx;
}

static int MeasureLabelValueWidth(HDC dc, LPCWSTR label, LPCWSTR value)
{
	return MeasureTextWidth(dc, label) + MeasureTextWidth(dc, value) + wSpace;
}

void SetWH()
{
	mWidth = 0;
	mHeight = 0;
	if (!IsWindow(hMain))
		return;
	HDC mdc = GetDC(hMain);
	if (mdc == NULL)
		return;
	LOGFONT monitorFont = TraySave.TraybarFont;
	monitorFont.lfHeight = DPI(TraySave.TraybarFontSize);
	HFONT newFont = CreateFontIndirect(&monitorFont); //创建字体
	if (newFont == NULL)
	{
		ReleaseDC(hMain, mdc);
		return;
	}
	if (hFont)
		DeleteObject(hFont);
	hFont = newFont;
	HFONT oldFont = (HFONT)SelectObject(mdc, hFont);
	SIZE tSize{};
	WCHAR sz[16]=L"8";
	if (!::GetTextExtentPoint(mdc, sz, lstrlen(sz), &tSize) || tSize.cx <= 0 || tSize.cy <= 0)
	{
		tSize.cx = 8;
		tSize.cy = 16;
	}
	int measuredSpace = tSize.cx * 6 / 8;
	wSpace = measuredSpace > 0 ? measuredSpace : 1;
	wHeight = tSize.cy > 0 ? tSize.cy : 1;
	if (TraySave.bMonitorTraffic)
	{
		WCHAR maxTraffic[24] = {};
		GetTrafficStr(maxTraffic, ~(ULONG64)0, HIWORD(TraySave.iUnit), LOWORD(TraySave.iUnit));
		LPCWSTR trafficInLabel = TraySave.iMonitorSimple == 1 ? L"↓:" :
			(TraySave.iMonitorSimple == 2 ? L"" : TraySave.szTrafficIn);
		LPCWSTR trafficOutLabel = TraySave.iMonitorSimple == 1 ? L"↑:" :
			(TraySave.iMonitorSimple == 2 ? L"" : TraySave.szTrafficOut);
		wTraffic = MeasureLabelValueWidth(mdc, trafficInLabel, maxTraffic);
		int outTrafficWidth = MeasureLabelValueWidth(mdc, trafficOutLabel, maxTraffic);
		if (outTrafficWidth > wTraffic)
			wTraffic = outTrafficWidth;
		mWidth += wTraffic;
		mHeight += wHeight * 2;
	}
	else
		wTraffic = 0;
	if (TraySave.bMonitorUsage)
	{
		WCHAR cpuUsage[8] = {}, memUsage[8] = {};
		if (TraySave.iMonitorSimple == 1)
			lstrcpyW(cpuUsage, L"100%");
		else if (TraySave.iMonitorSimple == 2)
			lstrcpyW(cpuUsage, L"100");
		else
			wsprintfW(cpuUsage, L"100%s", TraySave.szUsageCPUUnit);
		if (TraySave.iMonitorSimple == 1)
			lstrcpyW(memUsage, L"100%");
		else if (TraySave.iMonitorSimple == 2)
			lstrcpyW(memUsage, L"100");
		else
			wsprintfW(memUsage, L"100%s", TraySave.szUsageMEMUnit);
		LPCWSTR cpuLabel = TraySave.iMonitorSimple == 0 ? TraySave.szUsageCPU : L"";
		LPCWSTR memLabel = TraySave.iMonitorSimple == 0 ? TraySave.szUsageMEM : L"";
		wUsage = MeasureLabelValueWidth(mdc, cpuLabel, cpuUsage);
		int memoryWidth = MeasureLabelValueWidth(mdc, memLabel, memUsage);
		if (memoryWidth > wUsage)
			wUsage = memoryWidth;
		mWidth += wUsage;
		mHeight += wHeight * 2;
	}
	else
		wUsage = 0;
	if (TraySave.bMonitorTemperature)
	{
		WCHAR cpuTemperature[16] = {}, gpuTemperature[16] = {};
		if (TraySave.iMonitorSimple == 1)
			lstrcpyW(cpuTemperature, L"255℃");
		else if (TraySave.iMonitorSimple == 2)
			lstrcpyW(cpuTemperature, L"255");
		else
			wsprintfW(cpuTemperature, L"255%s", TraySave.szTemperatureCPUUnit);
		if (TraySave.iMonitorSimple == 1)
			lstrcpyW(gpuTemperature, L"255℃");
		else if (TraySave.iMonitorSimple == 2)
			lstrcpyW(gpuTemperature, L"255");
		else
			wsprintfW(gpuTemperature, L"255%s", TraySave.szTemperatureGPUUnit);
		LPCWSTR cpuTemperatureLabel = TraySave.iMonitorSimple == 0 ? TraySave.szTemperatureCPU : L"";
		LPCWSTR gpuTemperatureLabel = TraySave.iMonitorSimple == 0 ? TraySave.szTemperatureGPU : L"";
		wTemperature = MeasureLabelValueWidth(mdc, cpuTemperatureLabel, cpuTemperature);
		int gpuTemperatureWidth = MeasureLabelValueWidth(mdc, gpuTemperatureLabel, gpuTemperature);
		if (gpuTemperatureWidth > wTemperature)
			wTemperature = gpuTemperatureWidth;
		mWidth += wTemperature;
		if (bRing0)
			mHeight += wHeight * 2;
		else
			mHeight += wHeight;
	}
	else
		wTemperature = 0;
	if (TraySave.bMonitorDisk)
	{
		LPCWSTR diskReadLabel = TraySave.iMonitorSimple == 1 ? L"R:" :
			(TraySave.iMonitorSimple == 2 ? L"" : TraySave.szDiskReadSec);
		LPCWSTR diskWriteLabel = TraySave.iMonitorSimple == 1 ? L"X:" :
			(TraySave.iMonitorSimple == 2 ? L"" : TraySave.szDiskWriteSec);
		wDisk = MeasureLabelValueWidth(mdc, diskReadLabel, L"21474836G");
		int diskWriteWidth = MeasureLabelValueWidth(mdc, diskWriteLabel, L"21474836G");
		if (diskWriteWidth > wDisk)
			wDisk = diskWriteWidth;
		if (hOHMA&&TraySave.bMonitorTemperature)
		{
			if (TraySave.bMonitorFloatVRow && TraySave.bMonitorFloat)
			{
			}
			else
				wDisk += wTemperature;
			mHeight += wHeight * 2;
		}
		mWidth += wDisk;
		mHeight += wHeight * 2;
	}
	else
		wDisk = 0;
	if (TraySave.bMonitorTime)
	{
		::GetTextExtentPoint(mdc, L"88:88:88", lstrlen(L"88:88:88"), &tSize);
		wTime = tSize.cx + wSpace;
		mWidth += wTime;
		mHeight += wHeight * 2;
	}
	else
		wTime = 0;
	if (TraySave.bMonitorPrice)
	{
		// DrawPrice can display an 8-digit last-price string and a 6-digit
		// percentage (100000%) after applying its safety clamp. Reserve enough
		// width for both fields before the first live sample arrives.
		::GetTextExtentPoint(mdc, L"99999.99 100000%", lstrlen(L"99999.99 100000%"), &tSize);
		wPrice = tSize.cx + wSpace;
		if (TraySave.bTwoFour)
		{
			if (TraySave.bMonitorFloatVRow && TraySave.bMonitorFloat)
			{
			}
			else
				wPrice += wPrice;
			mHeight += wHeight * 2;
		}
		mWidth += wPrice;
		mHeight += wHeight * 2;
	}
	else
		wPrice = 0;
//	mWidth += 4;
//	mHeight += 4;
	if (oldFont && oldFont != (HFONT)HGDI_ERROR)
		SelectObject(mdc, oldFont);
	ReleaseDC(hMain, mdc);
	ottop = -1;
	otleft = -1;
	otwidth = -1;
	otheight = -1;
}
void AdjustWindowPos()//设置信息窗口位置大小
{	
	if (IsWindow(hTray) == FALSE)//任务栏奔溃时重启
	{
		DestroyWindow(hTime);
		DestroyWindow(hTaskBar);
		bFullScreen = FALSE;
		g_appBarFullscreenRoot = NULL;
		g_appBarFullscreenMonitor = NULL;
		if (!GetShellAllWnd(FALSE))
			return;
		APPBARDATA abd{};
		abd.cbSize = sizeof(abd);
		abd.hWnd = hMain;
		abd.uCallbackMessage = MSG_APPBAR_MSGID;
		pSHAppBarMessage(ABM_NEW, &abd);
	}
	if (!IsWindow(hTray))
		return;
	RefreshBorderlessFullscreenState();
	if (ShouldHideMonitorForFullscreen())
	{
		if (IsWindow(hTaskBar))
			ShowWindow(hTaskBar, SW_HIDE);
		if (IsWindow(hTime))
			ShowWindow(hTime, SW_HIDE);
		if (IsWindow(hTaskTips))
			ShowWindow(hTaskTips, SW_HIDE);
		if (IsWindow(hPrice))
			ShowWindow(hPrice, SW_HIDE);
		return;
	}
	UINT dpi = iDPI > 0 ? (UINT)iDPI : 96;
	if (TraySave.bMonitorFloat)
		dpi = GetDpiForPoint(TraySave.dMonitorPoint, dpi);
	else
	{
		UINT trayDpi = pGetDpiForWindow(hTray);
		if (trayDpi != 0)
			dpi = trayDpi;
	}
	if (dpi != 0 && dpi != (UINT)iDPI)
	{
		iDPI = (int)dpi;
		SetWH();
		if (IsWindow(hTaskBar))
			InvalidateRect(hTaskBar, NULL, FALSE);
		if (IsWindow(hTime))
			InvalidateRect(hTime, NULL, FALSE);
	}
	if (IsWindow(hTaskBar) == FALSE)
		OpenTaskBar();
	if (!IsWindow(hTaskBar))
		return;
	ConfigureTaskBarWindowMode();
	if (TraySave.bSecond && IsWindow(hTime) == FALSE)
		OpenTimeDlg();
	if (TraySave.bMonitorFloat)
	{
		RECT ScreenRect{};
		if (!GetMonitorRectForPoint(TraySave.dMonitorPoint, &ScreenRect))
			return;
		if (TraySave.bMonitorFloatVRow)
		{
			int iWidth = wTraffic;
			if (wTime > iWidth)
				iWidth = wTime;
			if (wTemperature > iWidth)
				iWidth = wTemperature;
			if (wDisk > iWidth)
				iWidth = wDisk;
			if (wUsage > iWidth)
				iWidth = wUsage;
			if (wPrice > iWidth)
				iWidth = wPrice;
			if (iWidth <= 0)
				iWidth = 1;
			int floatHeight = mHeight > 0 ? mHeight : 1;
			int maxX = ScreenRect.right - iWidth;
			int maxY = ScreenRect.bottom - floatHeight - 8;
			if (maxX < ScreenRect.left)
				maxX = ScreenRect.left;
			if (maxY < ScreenRect.top)
				maxY = ScreenRect.top;
			if (TraySave.dMonitorPoint.x < ScreenRect.left)
				TraySave.dMonitorPoint.x = ScreenRect.left;
			if (TraySave.dMonitorPoint.x > maxX)
				TraySave.dMonitorPoint.x = maxX;
			if (TraySave.dMonitorPoint.y < ScreenRect.top)
				TraySave.dMonitorPoint.y = ScreenRect.top;
			if (TraySave.dMonitorPoint.y > maxY)
				TraySave.dMonitorPoint.y = maxY;
			SetWindowPos(hTaskBar, HWND_TOPMOST, TraySave.dMonitorPoint.x, TraySave.dMonitorPoint.y, iWidth, floatHeight, SWP_NOACTIVATE);
			VTray = TRUE;
		}
		else
		{
			int floatWidth = mWidth > 0 ? mWidth : 1;
			int floatHeight = wHeight > 0 ? wHeight * 2 : 1;
			int maxX = ScreenRect.right - floatWidth;
			int maxY = ScreenRect.bottom - floatHeight;
			if (maxX < ScreenRect.left)
				maxX = ScreenRect.left;
			if (maxY < ScreenRect.top)
				maxY = ScreenRect.top;
			if (TraySave.dMonitorPoint.x < ScreenRect.left)
				TraySave.dMonitorPoint.x = ScreenRect.left;
			if (TraySave.dMonitorPoint.x > maxX)
				TraySave.dMonitorPoint.x = maxX;
			if (TraySave.dMonitorPoint.y < ScreenRect.top)
				TraySave.dMonitorPoint.y = ScreenRect.top;
			if (TraySave.dMonitorPoint.y > maxY)
				TraySave.dMonitorPoint.y = maxY;
			SetWindowPos(hTaskBar, HWND_TOPMOST, TraySave.dMonitorPoint.x, TraySave.dMonitorPoint.y, floatWidth, floatHeight, SWP_NOACTIVATE);
			VTray = FALSE;
		}		
	}
	else
	{
		/*
			RECT src,frc;
			if (!TraySave.bMonitorTopmost)
			{
				HWND fwnd = GetForegroundWindow();
				GetWindowRect(fwnd, &frc);
				GetScreenRect(GetForegroundWindow(), &src, FALSE);
				DWORD pid1, pid2;
				GetWindowThreadProcessId(hTray, &pid1);
				GetWindowThreadProcessId(fwnd, &pid2);
				if (EqualRect(&src, &frc) && pid1 != pid2)
				{
					ShowWindow(hTaskBar, SW_HIDE);
					return;
				}
			}
		*/
		RECT trayrc{};
		if (!GetWindowRect(hTray, &trayrc))
			return;
		// Explorer may have destroyed/recreated task-list descendants during a
		// display or taskbar layout change. Keep positioning from Shell_TrayWnd's
		// rectangle while those child HWNDs are unavailable so the overlay cannot
		// remain at coordinates belonging to the previous display layout.
		if (trayrc.right - trayrc.left > trayrc.bottom - trayrc.top)
			VTray = FALSE;
		else
			VTray = TRUE;
		if (VTray == FALSE)
		{
			int nleft = trayrc.left;
			if (hWin11UI)
			{
				RECT startrc{}, tasklistrc{}, notifyrc{};
				BOOL haveAnchor = FALSE;
				if (IsWindow(hStartWnd) && IsWindow(hTaskListWnd) && GetWindowRect(hStartWnd, &startrc))
				{
					if (GetWindowRect(hTaskListWnd, &tasklistrc))
					{
						haveAnchor = TRUE;
						BOOL bLeft = TraySave.bMonitorLeft;
						if (startrc.left == trayrc.left)
							bLeft = FALSE;
						if (TraySave.bNear)
						{
							if (bLeft)
							{
						 nleft = startrc.left - mWidth;
							}
							else
							{
							nleft = tasklistrc.right;
							}
						}
						else
						{
							if (!bLeft)
							{
								RECT tnrc;
								if (IsWindow(hTrayNotifyWnd) && GetWindowRect(hTrayNotifyWnd, &tnrc))
									nleft = tnrc.left - mWidth;
							}
							else
							{
								nleft = trayrc.left;
							}
						}
					}
				}
				// Composition builds can expose neither the legacy Start nor task
				// list HWND while Explorer is rebuilding.  Anchor to the notification
				// area when available, then fall back to the right edge of the tray.
				if (!haveAnchor && IsWindow(hTrayNotifyWnd) && GetWindowRect(hTrayNotifyWnd, &notifyrc))
				{
					haveAnchor = TRUE;
					if (TraySave.bNear && TraySave.bMonitorLeft)
						nleft = trayrc.left;
					else
						nleft = notifyrc.left - mWidth;
				}
				if (!haveAnchor)
					nleft = trayrc.right - mWidth;
			}
			else
			{
				if (TraySave.bNear)
				{
					RECT tasklistrc;
					if (GetWindowRect(hTaskListWnd, &tasklistrc))
					{
						if (TraySave.bMonitorLeft)
							nleft = tasklistrc.left - mWidth;
						else
							nleft = tasklistrc.left + iIconsWidth + 2;
					}
				}
				else
				{
					RECT taskrc;
					if (GetWindowRect(hTaskWnd, &taskrc))
					{
						if (TraySave.bMonitorLeft)
							nleft = taskrc.left + 2;
						else
							nleft = taskrc.right - mWidth;
					}
				}
			}
			if (ShouldEmbedMonitorInLegacyTaskbar())
				nleft -= trayrc.left;
			nleft += GetMonitorOffsetX();
			int h = wHeight * 2;
			int ntop;
			if (IsWin11ArgbTaskBar())
			{
				// Composition popups use screen coordinates.  Anchor the bottom
				// edge to the taskbar bottom so both rows remain inside the bar;
				// the old centered calculation placed the first row above it.
				int taskbarHeight = trayrc.bottom - trayrc.top;
				if (taskbarHeight <= 0)
					taskbarHeight = 1;
				const int bottomInset = 2;
				if (h > taskbarHeight - bottomInset)
					h = taskbarHeight > bottomInset ? taskbarHeight - bottomInset : 1;
				ntop = trayrc.bottom - h - bottomInset;
				if (ntop < trayrc.top)
					ntop = trayrc.top;
			}
			else
			{
				if (trayrc.bottom - trayrc.top < h)
				{
					h = trayrc.bottom - trayrc.top - 2;
					if (h <= 0)
						h = 1;
					ntop = trayrc.top;
				}
				else
					ntop = (trayrc.bottom - trayrc.top - h) / 2 + trayrc.top;
				// Child windows use taskbar-client coordinates.
				if (ShouldEmbedMonitorInLegacyTaskbar())
					ntop -= trayrc.top;
			}
			ntop += GetMonitorOffsetY();
/*
			if (hWin11UI)
				ntop += 1;
*/
			const int windowWidth = mWidth > 0 ? mWidth : 1;
			if (nleft != otleft || ntop != ottop || windowWidth != otwidth || h != otheight)
			{
				/*
							HDC hdc = GetDC(hTaskBar);
							RECT crc;
							GetClientRect(hTaskBar, &crc);
							HBRUSH hb = CreateSolidBrush(RGB(0, 0, 0));
							FillRect(hdc, &crc, hb);
							DeleteObject(hb);
							ReleaseDC(hTaskBar, hdc);
				*/
				otleft = nleft;
				ottop = ntop;
				otwidth = windowWidth;
				otheight = h;
				//			::InvalidateRect(hTaskBar, NULL, TRUE);
				//			if (!hWin11UI)
				if (hWin11UI != NULL && !ShouldHideMonitorForFullscreen())
					SetWindowPos(hTaskBar, HWND_TOPMOST, nleft, ntop, windowWidth, h,
						SWP_NOACTIVATE | SWP_SHOWWINDOW);
				else
					MoveWindow(hTaskBar, nleft, ntop, windowWidth, h, TRUE);
				
				//			else
				//				SetWindowPos(hTaskBar, HWND_TOPMOST, nleft, ntop, mWidth, h, SWP_NOACTIVATE | SWP_NOREDRAW | SWP_SHOWWINDOW);
			}
			//		else if(hWin11UI)
			//			SetWindowPos(hTaskBar, HWND_TOPMOST, nleft, ntop, mWidth, h, SWP_NOACTIVATE|SWP_NOREDRAW|SWP_NOSIZE|SWP_NOMOVE|SWP_SHOWWINDOW);
			if (hWin11UI != NULL && !ShouldHideMonitorForFullscreen())
				SetWindowPos(hTaskBar, HWND_TOPMOST, 0, 0, 0, 0,
					SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
		}
		else
		{
			int ntop;
			// Use the taskbar rectangle when its task-list descendant is temporarily
			// absent. Explorer can replace these HWNDs while rebuilding a taskbar
			// after a topology change, and the main monitor should stay on-screen.
			RECT taskrc = trayrc;
			GetWindowRect(hTaskWnd, &taskrc);
			if (TraySave.bMonitorLeft)
				ntop = taskrc.top+2;
			else
				ntop = taskrc.bottom - mHeight;
			if (ShouldEmbedMonitorInLegacyTaskbar())
				ntop -= trayrc.top;
			int nleft = ShouldEmbedMonitorInLegacyTaskbar() ? 1 : trayrc.left + 1;
			nleft += GetMonitorOffsetX();
			ntop += GetMonitorOffsetY();
			int w = trayrc.right - trayrc.left - 2;
			if (w <= 0)
				w = 1;
			int verticalHeight = mHeight > 0 ? mHeight : 1;
			if (ntop != ottop || nleft != otleft || w != otwidth || verticalHeight != otheight)
			{
				/*
							HDC hdc = GetDC(hTaskBar);
							RECT crc;
							GetClientRect(hTaskBar, &crc);
							HBRUSH hb = CreateSolidBrush(RGB(0, 0, 0));
							FillRect(hdc, &crc, hb);
							DeleteObject(hb);
							ReleaseDC(hTaskBar, hdc);
				*/
				ottop = ntop;
				otleft = nleft;
				otwidth = w;
				otheight = verticalHeight;
				MoveWindow(hTaskBar, nleft, ntop, w, verticalHeight, TRUE);
			}
		}
	}
	// The position pass above is where a newly-created composition popup gets
	// its real size.  Repaint after that resize as well as in OpenTaskBar;
	// otherwise the first UpdateLayeredWindow call can happen while the HWND is
	// still 0x0 and the text remains absent until a mouse hover invalidates it.
	if (TraySave.bMonitor && IsWindow(hTaskBar) && !ShouldHideMonitorForFullscreen())
	{
		ShowWindow(hTaskBar, SW_SHOWNOACTIVATE);
		InvalidateRect(hTaskBar, NULL, TRUE);
		UpdateWindow(hTaskBar);
	}
	if (TraySave.bSecond && IsWindow(hTime))
	{
		if (!hWin11UI)
		{
			if (GetAncestor(hTime, GA_PARENT) != hTrayClockWnd)
			{
				DestroyWindow(hTime);
//				SetParent(hTime, hTrayClockWnd);
			}
			else
			{
				if (VTray)
				{
					ShowWindow(hTime, SW_HIDE);
				}
				else
				{
					RECT rc{};
					if (!IsWindow(hTrayClockWnd) || !GetWindowRect(hTrayClockWnd, &rc))
						return;
					SetWindowPos(hTime, 0, 0, 0, rc.right - rc.left, (rc.bottom - rc.top) / 2, SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_NOREDRAW);
				}
			}
		}
		else
		{
			if (VTray)
				ShowWindow(hTime, SW_HIDE);
			else if (GetAncestor(hTime, GA_PARENT) != hTray)
			{
				DestroyWindow(hTime);
//				SetParent(hTime, hTray);
			}
			else
			{
				RECT rc{};
				if (!GetWindowRect(hTray, &rc))
					return;
				SetWindowPos(hTime, NULL, rc.right - rc.left - ((rc.bottom - rc.top) * 153/100), 1,
					rc.bottom - rc.top, (rc.bottom - rc.top-2) / 2,
					SWP_NOACTIVATE | SWP_NOREDRAW | SWP_SHOWWINDOW);
			}
		}
	}
}
void GetTrafficStr(WCHAR* sz, ULONG64 uByte, BOOL bBit, int iUnit)
{
	if (!sz)
		return;
	if (iUnit < 0 || iUnit > 2)
		iUnit = 0;
	if (bBit)
		uByte = SaturatingMultiplyUlong64(uByte, 8);
	if (((uByte < 1024 && !bBit) || (uByte < 1000 && bBit)) && iUnit==0)
		wsprintf(sz, L"%dB", TrafficDisplayInt(uByte));
	else if (((uByte < 1048576 && !bBit) || (uByte < 1000000 && bBit)) && iUnit != 2)
	{
		ULONG64 k_byte;
		if (bBit)
			k_byte = uByte / 10;
		else
			k_byte = SaturatingMultiplyUlong64(uByte, 100) / 1024;
		if (k_byte >= 10000)
			wsprintf(sz, L"%dK", TrafficDisplayInt(k_byte / 100));
		else if (k_byte >= 1000)
		{
			k_byte /= 10;
			wsprintf(sz, L"%d.%dK", TrafficDisplayInt(k_byte / 10), TrafficDisplayInt(k_byte % 10));
		}
		else
		{
			wsprintf(sz, L"%d.%dK", TrafficDisplayInt(k_byte / 100), TrafficDisplayInt(k_byte % 100));
		}
	}
	else if ((uByte < 1073741824 && !bBit) || (uByte < 1000000000 && bBit))
	{
		ULONG64 m_byte;
		if (bBit)
			m_byte = uByte / 10000;
		else
			m_byte = SaturatingMultiplyUlong64(uByte, 100) / 1048576;
		if (m_byte >= 10000)
			wsprintf(sz, L"%dM", TrafficDisplayInt(m_byte / 100));
		else if (m_byte >= 1000)
		{
			m_byte /= 10;
			wsprintf(sz, L"%d.%dM", TrafficDisplayInt(m_byte / 10), TrafficDisplayInt(m_byte % 10));
		}
		else
			wsprintf(sz, L"%d.%dM", TrafficDisplayInt(m_byte / 100), TrafficDisplayInt(m_byte % 100));
	}
	else if ((uByte < 1099511627776 && !bBit) || (uByte < 1000000000000 && bBit))
	{
		ULONG64 g_byte;
		if (bBit)
			g_byte = uByte / 10000000;
		else
			g_byte = SaturatingMultiplyUlong64(uByte, 100) / 1073741824;
		if (g_byte >= 10000)
			wsprintf(sz, L"%dG", TrafficDisplayInt(g_byte / 100));
		else if (g_byte >= 10)
		{
			g_byte /= 10;
			wsprintf(sz, L"%d.%dG", TrafficDisplayInt(g_byte / 10), TrafficDisplayInt(g_byte % 10));
		}
		else
			wsprintf(sz, L"%d.%dG", TrafficDisplayInt(g_byte / 100), TrafficDisplayInt(g_byte % 100));
	}
	else
	{
		ULONG64 t_byte;
		if (bBit)
			t_byte = uByte / 10000000000;
		else
			t_byte = SaturatingMultiplyUlong64(uByte, 100) / 1099511627776;
		if (t_byte >= 10000)
			wsprintf(sz, L"%dT", TrafficDisplayInt(t_byte / 100));
		else if (t_byte >= 10)
		{
			t_byte /= 10;
			wsprintf(sz, L"%d.%dT", TrafficDisplayInt(t_byte / 10), TrafficDisplayInt(t_byte % 10));
		}
		else
			wsprintf(sz, L"%d.%dT", TrafficDisplayInt(t_byte / 100), TrafficDisplayInt(t_byte % 100));
	}
	if (bBit)
		lstrlwr(sz, lstrlen(sz));
}
INT_PTR CALLBACK TaskTipsProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)//提示信息窗口过程
{
	switch (message)
	{
	case WM_INITDIALOG:
		return (INT_PTR)TRUE;
	case WM_MOUSEMOVE:
	{
		AcquireSRWLockShared(&g_networkLock);
		int trafficCount = nTraffic;
		ReleaseSRWLockShared(&g_networkLock);
		if (trafficCount < 0)
			trafficCount = 0;
		if (trafficCount > kMaxTrafficEntries)
			trafficCount = kMaxTrafficEntries;
		if (wTipsHeight <= 0)
			return TRUE;
		POINT pt;
		pt.x = GET_X_LPARAM(lParam);
		pt.y = GET_Y_LPARAM(lParam);
		RECT rc;
		GetClientRect(hDlg, &rc);
		rc.top = trafficCount * wTipsHeight;
		rc.bottom = (trafficCount + 12) * wTipsHeight;
		rc.left = rc.right * 100 / 178;
		rc.right = rc.right * 100 / 145;
		if (PtInRect(&rc, pt))
		{
			AcquireSRWLockExclusive(&g_processLock);
			inTipsProcessX = TRUE;
			ReleaseSRWLockExclusive(&g_processLock);
			::InvalidateRect(hDlg, NULL, TRUE);
		}
		else
		{
			AcquireSRWLockExclusive(&g_processLock);
			inTipsProcessX = FALSE;
			ReleaseSRWLockExclusive(&g_processLock);
		}
	}
	break;
	case WM_LBUTTONDOWN:
	{
		AcquireSRWLockShared(&g_networkLock);
		int trafficCount = nTraffic;
		ReleaseSRWLockShared(&g_networkLock);
		if (trafficCount < 0)
			trafficCount = 0;
		if (trafficCount > kMaxTrafficEntries)
			trafficCount = kMaxTrafficEntries;
		if (wTipsHeight <= 0)
			return TRUE;
		POINT pt;
		pt.x = GET_X_LPARAM(lParam);
		pt.y = GET_Y_LPARAM(lParam);
		if (pt.y == 0)
			pt.y = 1;
		if (pt.y < trafficCount * wTipsHeight)
			RunProcess(NULL, szNetCpl);
		else if (pt.y < (trafficCount + 12) * wTipsHeight)
		{
			RECT rc;
			GetClientRect(hDlg, &rc);
			rc.left = rc.right * 100 / 178;
			rc.right = rc.right * 100 / 145;
			if (PtInRect(&rc, pt))
			{				
				int x = 0;
				x = (pt.y / wTipsHeight) - trafficCount;
				if (x < 0 || x >= 12)
					return TRUE;
				DWORD pid = 0;
				AcquireSRWLockShared(&g_processLock);
				if (x < 6 && ppcu[x])
					pid = ppcu[x]->dwProcessID;
				else if (x >= 6 && x - 6 < 6 && ppmu[x - 6])
					pid = ppmu[x - 6]->dwProcessID;
				ReleaseSRWLockShared(&g_processLock);
				if (pid == 0)
					return TRUE;
				rc.left = rc.right * 145 / 156;
				if (PtInRect(&rc, pt))
				{
					HANDLE hProc = OpenProcess(PROCESS_TERMINATE, FALSE, pid);
					if (hProc)
					{
						TerminateProcess(hProc, 0);
						CloseHandle(hProc);
					}
				}
				else
				{
					OpenProcessPath(pid);
				}
				inTipsProcessX = FALSE;
				GetCursorPos(&pt);
				SetCursorPos(pt.x + 88, pt.y);
			}
			else
			{
				if((pt.y / wTipsHeight) - trafficCount<6)
					RunProcess(NULL, szTaskmgr);
				else
					RunProcess(NULL, szPerfmon);
			}
		}
		else
		{
			RECT rc;
			GetClientRect(hDlg, &rc);
			if (pt.x < rc.right * 8 / 100)
			{
				ShowWindow(hDlg, SW_HIDE);
				bSetting = TRUE;
				SendMessage(hMain, WM_TRAYS, 0, 0);				
			}
			else if (pt.x > rc.right * 92 / 100)
			{
				bRealClose = TRUE;
				if (TrayData)
					TrayData->bExit = TRUE;
				SendMessage(hMain, WM_CLOSE, 0, 0);
			}
			else
			{
				if (pt.y < (trafficCount + 13) * wTipsHeight)
				{
					WCHAR wDrive[MAX_PATH];
					DWORD dwLen = GetLogicalDriveStrings(MAX_PATH, wDrive);
					if (dwLen != 0 && dwLen < ARRAYSIZE(wDrive))
					{
						DWORD driver_number = dwLen / 4;
						int driveArea = rc.right - rc.right * 8 / 100;
						int driveWidth = driver_number != 0 ? driveArea / (int)driver_number : 0;
						if (driver_number != 0 && driveWidth > 0 && pt.x >= 0)
						{
							DWORD x = (DWORD)(pt.x / driveWidth);
							if (x < driver_number)
							{
										WCHAR sz[24] = {};
								wsprintf(sz, L"o%s", &wDrive[x * 4]);
								RunProcess(NULL, sz);
							}
						}
					}
				}
				else
				{
					if(pt.x<rc.right/2)
						RunProcess(NULL, szCompmgmt);
					else
						RunProcess(NULL, szPowerCpl);
				}
			}
		}
		return TRUE;
	}
	break;
	case WM_ERASEBKGND:
		// The worker updates process data before it takes the network lock.  Keep
		// the same order for this handler, then copy the short-lived adapter
		// snapshot and release the network lock before doing any GDI or disk work.
		AcquireSRWLockExclusive(&g_processLock);
		SanitizeProcessDisplayDataUnlocked();
		HDC hdc = (HDC)wParam;//BeginPaint(hDlg, &ps);
		RECT rc{}, crc{};
		if (!hdc || !GetClientRect(hDlg, &rc) || rc.right <= rc.left || rc.bottom <= rc.top)
		{
			ReleaseSRWLockExclusive(&g_processLock);
			return TRUE;
		}
		crc = rc;
		HDC mdc = CreateCompatibleDC(hdc);
		TRAFFIC* trafficSnapshot = NULL;
		if (mdc)
		{
			HBITMAP hMemBmp = CreateCompatibleBitmap(hdc, rc.right - rc.left, rc.bottom - rc.top);
			if (!hMemBmp)
			{
				DeleteDC(mdc);
				ReleaseSRWLockExclusive(&g_processLock);
				return TRUE;
			}
			HBITMAP oldBmp = (HBITMAP)SelectObject(mdc, hMemBmp);
			if (!oldBmp || oldBmp == (HBITMAP)HGDI_ERROR)
			{
				DeleteObject(hMemBmp);
				DeleteDC(mdc);
				ReleaseSRWLockExclusive(&g_processLock);
				return TRUE;
			}
			int trafficCount = 0;
			AcquireSRWLockShared(&g_networkLock);
			trafficCount = nTraffic;
			if (trafficCount < 0)
				trafficCount = 0;
			if (trafficCount > kMaxTrafficEntries)
				trafficCount = kMaxTrafficEntries;
			if (trafficCount > 0 && traffic != NULL)
			{
				trafficSnapshot = (TRAFFIC*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
					(SIZE_T)trafficCount * sizeof(TRAFFIC));
				if (trafficSnapshot)
					CopyMemory(trafficSnapshot, traffic, (SIZE_T)trafficCount * sizeof(TRAFFIC));
				else
					trafficCount = 0;
			}
			ReleaseSRWLockShared(&g_networkLock);
			//		if (bErasebkgnd)
			{
				LOGFONT tipsFont = TraySave.TipsFont;
				tipsFont.lfHeight = gTipsDrawFontHeight > 0 ? gTipsDrawFontHeight : DPI(TraySave.TipsFontSize);
				HFONT hTipsFont = CreateFontIndirect(&tipsFont); //创建字体
				HFONT oldFont = NULL;
				if (hTipsFont)
					oldFont = (HFONT)SelectObject(mdc, hTipsFont);
				WCHAR sz[64];
				SetBkMode(mdc, TRANSPARENT);
				COLORREF rgb;
				rgb = RGB(192, 192, 192);
				SetTextColor(mdc, rgb);
				rc.bottom = wTipsHeight;
				HBRUSH hb = CreateSolidBrush(RGB(24, 24, 24));
				for (int i = 0; hb && i < trafficCount / 2 + 8; i++)
				{
					FillRect(mdc, &rc, hb);
					OffsetRect(&rc, 0, wTipsHeight * 2);
				}
				if (hb)
					DeleteObject(hb);
				HPEN hp = CreatePen(PS_DOT, 1, RGB(98, 98, 98));
				HPEN oldpen = NULL;
				BOOL penSelected = FALSE;
				if (hp)
				{
					oldpen = (HPEN)SelectObject(mdc, hp);
					if (oldpen && oldpen != (HPEN)HGDI_ERROR)
						penSelected = TRUE;
					else
					{
						DeleteObject(hp);
						hp = NULL;
					}
				}
				if (penSelected)
				{
				MoveToEx(mdc, crc.right * 10 / 31, 0, NULL);
				LineTo(mdc, crc.right * 10 / 31, wTipsHeight * trafficCount);

				MoveToEx(mdc, crc.right * 57 / 100, 0, NULL);
				LineTo(mdc, crc.right * 57 / 100, wTipsHeight* trafficCount);
				MoveToEx(mdc, crc.right * 66 / 100, 0, NULL);
				LineTo(mdc, crc.right * 66 / 100, wTipsHeight* trafficCount);
				MoveToEx(mdc, crc.right * 78 / 100, 0, NULL);
				LineTo(mdc, crc.right * 78 / 100, wTipsHeight * trafficCount);
				MoveToEx(mdc, crc.right * 87 / 100, 0, NULL);
				LineTo(mdc, crc.right * 87 / 100, wTipsHeight * trafficCount);

				MoveToEx(mdc, crc.right * 100 / 122, wTipsHeight * trafficCount, NULL);
				LineTo(mdc, crc.right * 100 / 122, wTipsHeight * (trafficCount + 12));
				MoveToEx(mdc, crc.right * 100 / 145, wTipsHeight * trafficCount, NULL);
				LineTo(mdc, crc.right * 100 / 145, wTipsHeight * (trafficCount + 12));
				MoveToEx(mdc, crc.right * 100 / 156, wTipsHeight * trafficCount, NULL);
				LineTo(mdc, crc.right * 100 / 156, wTipsHeight * (trafficCount + 12));
				MoveToEx(mdc, crc.right * 100 / 178, wTipsHeight* trafficCount, NULL);
				LineTo(mdc, crc.right * 100 / 178, wTipsHeight* (trafficCount + 12));


				MoveToEx(mdc, 0, wTipsHeight * trafficCount, NULL);
				LineTo(mdc, crc.right, wTipsHeight * trafficCount);
				MoveToEx(mdc, 0, wTipsHeight * (trafficCount + 6), NULL);
				LineTo(mdc, crc.right, wTipsHeight * (trafficCount + 6));
				MoveToEx(mdc, 0, wTipsHeight * (trafficCount + 12), NULL);
				LineTo(mdc, crc.right, wTipsHeight * (trafficCount + 12));
				MoveToEx(mdc, crc.right * 8 / 100, wTipsHeight * (trafficCount + 12), NULL);
				LineTo(mdc, crc.right * 8 / 100, wTipsHeight * (trafficCount + 12 + 2));
				MoveToEx(mdc, crc.right * 92 / 100, wTipsHeight * (trafficCount + 12), NULL);
				LineTo(mdc, crc.right * 92 / 100, wTipsHeight * (trafficCount + 12 + 2));
				}

				/*
							DeleteObject(hp);
							rc.bottom = wTipsHeight*trafficCount;
							rc.top = 1;
							rc.left = 5;
							rc.right = crc.right-5;
							DWORD max = 0;
							for (int in=0;in<rNum;in++)
							{
								if (max < s_in_bytes[in])
									max = s_in_bytes[in];
							}
							for (int out = 0; out < rNum; out++)
							{
								if (max < s_out_bytes[out])
									max = s_out_bytes[out];
							}
							if (max == 0)
								max = 100;
							hp = CreatePen(PS_DOT, 1, RGB(128, 255, 0));
							oldpen = (HPEN)SelectObject(mdc, hp);
							MoveToEx(mdc, rc.left, rc.bottom, NULL);
							for (int e=1;e<= rNum;e++)
							{
								int x = iBytes + e-1;
								if (x >= rNum)
									x -= rNum;
								LineTo(mdc, rc.left + (rc.right - rc.left) * e / rNum, rc.bottom - double((rc.bottom - rc.top) * s_out_bytes[x] / max ));
							}
							SelectObject(mdc, oldpen);
							DeleteObject(hp);

							hp = CreatePen(PS_SOLID, 1, RGB(255, 128, 0));
							oldpen = (HPEN)SelectObject(mdc, hp);
							MoveToEx(mdc, rc.left, rc.bottom, NULL);
							for (int e = 1; e <= rNum; e++)
							{
								int x = iBytes + e - 1;
								if (x >= rNum)
									x -= rNum;
								LineTo(mdc, rc.left + (rc.right - rc.left) *e / rNum, rc.bottom - double((rc.bottom - rc.top) * s_in_bytes[x] / max ));
							}
				*/

				if (penSelected)
					SelectObject(mdc, oldpen);
				if (hp)
					DeleteObject(hp);
				rc.top = 0;
				/*
							int cx;
							if (wTipsHeight < 24)
								cx = 16;
							else if (wTipsHeight < 32)
								cx = 24;
							else if (wTipsHeight < 48)
								cx = 32;
							else if (wTipsHeight < 64)
								cx = 48;
							else if (wTipsHeight < 128)
								cx = 64;
							else
								cx = 128;
				*/
				//			OffsetRect(&rc, 0, DPI(16)*3);
							//PIP_ADAPTER_INFO pai = &ipinfo[0];
				//			PIP_ADAPTER_ADDRESSES paa = &piaa[0];
				rc.bottom = wTipsHeight;
				for (int i = 0; i < trafficCount && trafficSnapshot != NULL; i++)
				{
					rc.left = 5;// +wTipsHeight;
					DrawText(mdc, trafficSnapshot[i].FriendlyName, lstrlen(trafficSnapshot[i].FriendlyName), &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
					/*
									HICON hIcon = GetIconForCSIDL(CSIDL_CONNECTIONS);

									UINT size = MAKELPARAM(cx, cx);
									WCHAR szGuid[64];// = L":::";
									MultiByteToWideChar(CP_ACP, 0, traffic[i].AdapterName, 64, szGuid , 64);
									SHFILEINFO shfi;
									SHGetFileInfo(szGuid, 0, &shfi, sizeof(shfi), SHGFI_ICON | SHGFI_USEFILEATTRIBUTES);
									hIcon = shfi.hIcon;

									if (wTipsHeight >= 16)
										DrawIconEx(mdc, 2, rc.top + (rc.bottom - rc.top - cx) / 2, hIcon, cx, cx, 0, NULL, DI_NORMAL);
									else
										DrawIconEx(mdc, 1, rc.top + 1, hIcon, wTipsHeight - 2, wTipsHeight - 2, 0, NULL, DI_NORMAL);
									DestroyIcon(hIcon);
					*/					
					rc.left = crc.right * 10 / 31;
					rc.right = crc.right * 57 / 100;
					DrawText(mdc, trafficSnapshot[i].IP4, lstrlen(trafficSnapshot[i].IP4), &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
					rc.left = crc.right * 57 / 100;
					rc.right = crc.right * 66 / 100 - 2;
					GetTrafficStr(sz, trafficSnapshot[i].in_bytes, HIWORD(TraySave.iUnit));
					DrawText(mdc, sz, lstrlen(sz), &rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
					GetTrafficStr(sz, trafficSnapshot[i].in_byte, HIWORD(TraySave.iUnit));
					rc.left = crc.right * 66 / 100 + 2;
					rc.right = crc.right * 78 / 100-2;
					DrawText(mdc, L"↓:", 2, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
					DrawText(mdc, sz, lstrlen(sz), &rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
					rc.left = crc.right * 78 / 100 + 2;
					rc.right = crc.right * 87 / 100 - 2;
					GetTrafficStr(sz, trafficSnapshot[i].out_bytes, HIWORD(TraySave.iUnit));
					DrawText(mdc, sz, lstrlen(sz), &rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
					GetTrafficStr(sz, trafficSnapshot[i].out_byte, HIWORD(TraySave.iUnit));
					rc.left = crc.right * 87 / 100 + 2;
					rc.right = crc.right - 5;
					DrawText(mdc, L"↑:", 2, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
					DrawText(mdc, sz, lstrlen(sz), &rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
					OffsetRect(&rc, 0, wTipsHeight);
				}
				rc.left = 5;// +wTipsHeight;
				rc.right = crc.right - 5;
				POINT pt;
				GetCursorPos(&pt);
				ScreenToClient(hDlg, &pt);
				for (int i = 0; i < 6; i++)
				{
					SetTextColor(mdc, RGB(192, 192, 0));
					DrawText(mdc, ppcu[i]->szExe, lstrlen(ppcu[i]->szExe), &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
					/*
									HICON hIcon = OpenProcessIcon(ppcu[i]->dwProcessID,cx);
									if(wTipsHeight>=16)
										DrawIconEx(mdc, 2, rc.top + (rc.bottom - rc.top - cx) / 2, hIcon, cx, cx, 0, NULL, DI_NORMAL);
									else
										DrawIconEx(mdc, 1, rc.top+1, hIcon, wTipsHeight-2, wTipsHeight-2, 0, NULL, DI_NORMAL);
									DestroyIcon(hIcon);
					*/
					int iCpuUsage = int(ppcu[i]->fCpuUsage * 100);
					wsprintf(sz, L"%d.%.2d%%", iCpuUsage / 100, iCpuUsage % 100);
					DrawText(mdc, sz, lstrlen(sz), &rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
					RECT cr = rc;
					cr.left = crc.right * 100 / 145;
					cr.right = crc.right * 100 / 122;
					wsprintf(sz, L"%d", ppcu[i]->dwProcessID);
					DrawText(mdc, sz, lstrlen(sz), &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
					cr.left = crc.right * 100 / 156;
					cr.right = crc.right * 100 / 145;
					if (PtInRect(&cr, pt))
						SetTextColor(mdc, RGB(255, 255, 255));
					DrawText(mdc, L"X", 1, &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
					SetTextColor(mdc, RGB(192, 192, 0));
					cr.left = crc.right * 100 / 178;
					cr.right = crc.right * 100 / 156;
					if (PtInRect(&cr, pt))
						SetTextColor(mdc, RGB(255, 255, 255));
					DrawText(mdc, L"路径", 2, &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
					OffsetRect(&rc, 0, wTipsHeight);
				}
				for (int i = 0; i < 6; i++)
				{
					SetTextColor(mdc, RGB(0, 192, 192));
					DrawText(mdc, ppmu[i]->szExe, lstrlen(ppmu[i]->szExe), &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
					/*
									HICON hIcon = OpenProcessIcon(ppmu[i]->dwProcessID,cx);
									if(wTipsHeight>=16)
										DrawIconEx(mdc, 2, rc.top+(rc.bottom-rc.top-cx)/2, hIcon, cx, cx, 0, NULL, DI_NORMAL);
									else
										DrawIconEx(mdc, 1, rc.top+1, hIcon, wTipsHeight-2, wTipsHeight-2, 0, NULL, DI_NORMAL);
									DestroyIcon(hIcon);
					*/
					if (ppmu[i]->dwMemUsage >= 1048576000)
					{
						SIZE_T iMemUsage = (ppmu[i]->dwMemUsage * 100 / 1073741824);
						wsprintf(sz, L"%d.%.2dGB", iMemUsage / 100, iMemUsage % 100);
					}
					else
					{
						SIZE_T iMemUsage = (ppmu[i]->dwMemUsage * 100 / 1048576);
						wsprintf(sz, L"%d.%.2dMB", iMemUsage / 100, iMemUsage % 100);
					}
					DrawText(mdc, sz, lstrlen(sz), &rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
					RECT cr = rc;
					cr.left = crc.right * 100 / 145;
					cr.right = crc.right * 100 / 122;
					wsprintf(sz, L"%d", ppmu[i]->dwProcessID);
					DrawText(mdc, sz, lstrlen(sz), &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
					cr.left = crc.right * 100 / 156;
					cr.right = crc.right * 100 / 145;
					if (PtInRect(&cr, pt))
						SetTextColor(mdc, RGB(255, 255, 255));
					DrawText(mdc, L"X", 1, &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
					SetTextColor(mdc, RGB(0, 192, 192));
					cr.left = crc.right * 100 / 178;
					cr.right = crc.right * 100 / 156;
					if (PtInRect(&cr, pt))
						SetTextColor(mdc, RGB(255, 255, 255));
					DrawText(mdc, L"路径", 2, &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
					OffsetRect(&rc, 0, wTipsHeight);
				}

				HBRUSH hb1 = NULL, hb2 = NULL, hb3 = NULL, hb4 = NULL;
				hb1 = CreateSolidBrush(RGB(168, 168, 168));
				hb2 = CreateSolidBrush(RGB(128, 0, 0));
				hb3 = CreateSolidBrush(RGB(0, 128, 198));
				hb4 = CreateSolidBrush(RGB(0, 148, 0));
				SetTextColor(mdc, RGB(255, 255, 255));
				/*
							HBRUSH hb;
							hb=CreateSolidBrush(RGB(0,38,0));
							FillRect(mdc, &rc, hb);
							DeleteObject(hb);
				*/
				WCHAR wDrive[MAX_PATH];
				DWORD dwLen = GetLogicalDriveStrings(MAX_PATH, wDrive);
				if (dwLen != 0 && dwLen < ARRAYSIZE(wDrive))
				{
					DWORD driver_number = dwLen / 4;
					if (driver_number == 0)
						driver_number = 1;
					rc.left = crc.right * 8 / 100 + 3;
					int dw = crc.right * 84 / 100 / (int)driver_number - 2;
					if (dw <= 0)
						dw = 1;
					rc.right = rc.left + dw;
					rc.top += 3;
					rc.bottom -= 1;
					for (DWORD nIndex = 0; nIndex < driver_number; nIndex++)
					{
						LPWSTR dName = wDrive + nIndex * 4;
						UINT64 lpFreeBytesAvailable = 0;
						UINT64 lpTotalNumberOfBytes = 0;
						UINT64 lpTotalNumberOfFreeBytes = 0;
						if (GetDriveType(dName) != DRIVE_CDROM && dName[0] != L'A')
						{
							if (GetDiskFreeSpaceEx(dName, (PULARGE_INTEGER)&lpFreeBytesAvailable, (PULARGE_INTEGER)&lpTotalNumberOfBytes, (PULARGE_INTEGER)&lpTotalNumberOfFreeBytes) && lpTotalNumberOfBytes != 0)
							{
								RECT frc = rc;
								if (nIndex + 1 == driver_number)
									rc.right = crc.right * 92 / 100 - 2;
								frc.right = ScaleRectFill(rc.left, rc.right,
									lpTotalNumberOfBytes - lpTotalNumberOfFreeBytes,
									lpTotalNumberOfBytes);
								if (hb1)
									FillRect(mdc, &rc, hb1);
								if (lpTotalNumberOfFreeBytes < lpTotalNumberOfBytes * 1 / 10)
								{
									if (hb2)
										FillRect(mdc, &frc, hb2);
								}
								else if (hb3)
									FillRect(mdc, &frc, hb3);
							}
							dName[2] = 0;
						}
						DrawText(mdc, dName, lstrlen(dName), &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
						OffsetRect(&rc, dw + 2, 0);
						if (rc.right - 3 > crc.right * 92 / 100)
							break;
					}
				}
				rc.top -= 2;
				rc.bottom -= 2;
				OffsetRect(&rc, 0, wTipsHeight);
				rc.left = crc.right * 50 / 100 + 1;
				rc.right = crc.right * 92 / 100 - 2;
				if (hb1)
					FillRect(mdc, &rc, hb1);

				rc.left = crc.right * 8 / 100 + 3;
				rc.right = crc.right * 50 / 100 - 1;
				if (hb1)
					FillRect(mdc, &rc, hb1);
				/*
							PROCESSOR_POWER_INFORMATION* pi = (PROCESSOR_POWER_INFORMATION*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof PROCESSOR_POWER_INFORMATION*dNumProcessor);
							if (pCallNtPowerInformation(ProcessorInformation, NULL, 0, &pi[0], sizeof PROCESSOR_POWER_INFORMATION * dNumProcessor) == 0)
							{
								int iCGhz = pi[0].CurrentMhz / 10;
								int iMGhz = pi[0].MaxMhz / 10;
								wsprintf(sz,  L"%d个逻辑处理器 当前频率%d.%.2dGHz 最大频率%d.%.2dGHz", dNumProcessor, iCGhz/100,iCGhz%100, iMGhz / 100, iMGhz % 100);
							}
							HeapFree(GetProcessHeap(), 0,pi);
							DrawText(mdc, sz, lstrlen(sz), &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
				*/

				DWORDLONG iaPage = MemoryStatusEx.ullAvailPageFile * 100 / 1073741824;
				DWORDLONG itPage = MemoryStatusEx.ullTotalPageFile * 100 / 1073741824;
				DWORDLONG ia = MemoryStatusEx.ullAvailPhys * 100 / 1073741824;
				DWORDLONG it = MemoryStatusEx.ullTotalPhys * 100 / 1073741824;

				RECT frc = rc;
				frc.right = frc.left;
				if (itPage != 0)
					frc.right = ScaleRectFill(rc.left, rc.right,
						itPage > iaPage ? itPage - iaPage : 0, itPage);
				if (iaPage < itPage * 2 / 10)
				{
					if (hb2)
						FillRect(mdc, &frc, hb2);
				}
				else if (hb4)
					FillRect(mdc, &frc, hb4);
				wsprintf(sz, L"虚拟内存:%d.%.2d/%d.%.2dGB", iaPage / 100, iaPage % 100, itPage / 100, itPage % 100);
				DrawText(mdc, sz, lstrlen(sz), &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
				rc.left = crc.right * 50 / 100 + 1;
				rc.right = crc.right * 92 / 100 - 2;
				frc = rc;
				frc.right = frc.left;
				if (it != 0)
					frc.right = ScaleRectFill(rc.left, rc.right,
						it > ia ? it - ia : 0, it);
				if (ia < it * 2 / 10)
				{
					if (hb2)
						FillRect(mdc, &frc, hb2);
				}
				else if (hb4)
					FillRect(mdc, &frc, hb4);
				if (hb1)
					DeleteObject(hb1);
				if (hb2)
					DeleteObject(hb2);
				if (hb3)
					DeleteObject(hb3);
				if (hb4)
					DeleteObject(hb4);
				wsprintf(sz, L"物理内存:%d.%.2d/%d.%.2dGB", ia / 100, ia % 100, it / 100, it % 100);
				DrawText(mdc, sz, lstrlen(sz), &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

				WCHAR set[] = L"设置";
				WCHAR sexit[] = L"退出";
				rc.top -= wTipsHeight;
				rc.right = crc.right * 8 / 100;
				rc.left = 0;
				DrawText(mdc, set, lstrlen(set), &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
				rc.right = crc.right;
				rc.left = crc.right * 92 / 100;
				DrawText(mdc, sexit, lstrlen(sexit), &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
				if (oldFont && oldFont != (HFONT)HGDI_ERROR)
					SelectObject(mdc, oldFont);
				if (hTipsFont)
					DeleteObject(hTipsFont);
			}
			GetClientRect(hDlg, &rc);
			BitBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, mdc, 0, 0, SRCCOPY);
			if (oldBmp && oldBmp != (HBITMAP)HGDI_ERROR)
				SelectObject(mdc, oldBmp);
			DeleteObject(hMemBmp);
			DeleteDC(mdc);
		}
		if (trafficSnapshot)
			HeapFree(GetProcessHeap(), 0, trafficSnapshot);
		ReleaseSRWLockExclusive(&g_processLock);
		return TRUE;
		break;
	}
	return (INT_PTR)FALSE;
}
void GetProcessCpuUsage()//获取进程CPU占用前五
{
	AcquireSRWLockExclusive(&g_processLock);
	if (!pProcessTime || pProcessTimeCapacity == 0 || dNumProcessor == 0)
	{
		ReleaseSRWLockExclusive(&g_processLock);
		return;
	}
	if (!inTipsProcessX)
	{
		ppcu[0] = &pcu[0];
		ppcu[1] = &pcu[1];
		ppcu[2] = &pcu[2];
		ppcu[3] = &pcu[3];
		ppcu[4] = &pcu[4];
		ppcu[5] = &pcu[5];
		memset(pcu, 0, sizeof pcu);
		pcu[0].fCpuUsage = 0;
		pcu[1].fCpuUsage = 0;
		pcu[2].fCpuUsage = 0;
		pcu[3].fCpuUsage = 0;
		pcu[4].fCpuUsage = 0;
		pcu[5].fCpuUsage = 0;
	}
	DWORD dCurID = GetCurrentProcessId();
	PROCESSENTRY32 pe;
	pe.dwSize = sizeof(PROCESSENTRY32);
	HANDLE hs = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (hs != INVALID_HANDLE_VALUE)
	{
		BOOL ret = Process32First(hs, &pe);
		while (ret)
		{
			if (pe.th32ProcessID != dCurID)
			{
				HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
				if (hProc)
				{
					int n = -1;
					for (SIZE_T i = 0; i < pProcessTimeCapacity; ++i)
					{
						if (pProcessTime[i].dwProcessID == pe.th32ProcessID)
						{
							n = (int)i;
							break;
						}
						if (n == -1 && pProcessTime[i].dwProcessID == 0)
							n = (int)i;
					}
					FILETIME createTime{}, exitTime{}, kernelTime{}, userTime{};
					if (n >= 0 && GetProcessTimes(hProc, &createTime, &exitTime, &kernelTime, &userTime))
					{
						ULARGE_INTEGER kernelTicks{};
						ULARGE_INTEGER userTicks{};
						kernelTicks.HighPart = kernelTime.dwHighDateTime;
						kernelTicks.LowPart = kernelTime.dwLowDateTime;
						userTicks.HighPart = userTime.dwHighDateTime;
						userTicks.LowPart = userTime.dwLowDateTime;
						float nProcCpuPercent = 0.0f;
						if (kernelTicks.QuadPart <= ~(ULONGLONG)0 - userTicks.QuadPart)
						{
							ULONGLONG totalTicks = kernelTicks.QuadPart + userTicks.QuadPart;
							ULONGLONG currentMilliseconds = totalTicks / 10000ULL;
							FILETIME previousCreateTime = pProcessTime[n].CreateTime;
							BOOL reusedPid = previousCreateTime.dwHighDateTime != createTime.dwHighDateTime ||
								previousCreateTime.dwLowDateTime != createTime.dwLowDateTime;
							LONGLONG previousMilliseconds = pProcessTime[n].g_slgProcessTimeOld.QuadPart;
							if (reusedPid || previousMilliseconds <= 0 || currentMilliseconds <= (ULONGLONG)previousMilliseconds)
							{
								nProcCpuPercent = 0.0f;
							}
							else
							{
								ULONGLONG elapsedMilliseconds = currentMilliseconds - (ULONGLONG)previousMilliseconds;
								nProcCpuPercent = (float)(((double)elapsedMilliseconds * 100.0) /
									(1000.0 * (double)dNumProcessor));
							}
							pProcessTime[n].CreateTime = createTime;
							pProcessTime[n].g_slgProcessTimeOld.QuadPart =
								currentMilliseconds <= (ULONGLONG)LLONG_MAX ? (LONGLONG)currentMilliseconds : 0;
							pProcessTime[n].dwProcessID = pe.th32ProcessID;
						}
						if (!std::isfinite(nProcCpuPercent) || nProcCpuPercent < 0.0f || nProcCpuPercent > 100.0f)
							nProcCpuPercent = 0.0f;
						if (!inTipsProcessX)
						{
							PROCESSCPUUSAGE* ppc;
							if (ppcu[0]->fCpuUsage <= nProcCpuPercent)
							{
								ppc = ppcu[5]; ppcu[5] = ppcu[4]; ppcu[4] = ppcu[3]; ppcu[3] = ppcu[2];
								ppcu[2] = ppcu[1]; ppcu[1] = ppcu[0]; ppcu[0] = ppc;
								ppcu[0]->dwProcessID = pe.th32ProcessID; ppcu[0]->fCpuUsage = nProcCpuPercent;
								lstrcpyn(ppcu[0]->szExe, pe.szExeFile, ARRAYSIZE(ppcu[0]->szExe));
							}
							else if (ppcu[1]->fCpuUsage <= nProcCpuPercent)
							{
								ppc = ppcu[5]; ppcu[5] = ppcu[4]; ppcu[4] = ppcu[3]; ppcu[3] = ppcu[2]; ppcu[2] = ppc;
								ppcu[1]->dwProcessID = pe.th32ProcessID; ppcu[1]->fCpuUsage = nProcCpuPercent;
								lstrcpyn(ppcu[1]->szExe, pe.szExeFile, ARRAYSIZE(ppcu[1]->szExe));
							}
							else if (ppcu[2]->fCpuUsage <= nProcCpuPercent)
							{
								ppc = ppcu[5]; ppcu[5] = ppcu[4]; ppcu[4] = ppcu[3]; ppcu[3] = ppc;
								ppcu[2]->dwProcessID = pe.th32ProcessID; ppcu[2]->fCpuUsage = nProcCpuPercent;
								lstrcpyn(ppcu[2]->szExe, pe.szExeFile, ARRAYSIZE(ppcu[2]->szExe));
							}
							else if (ppcu[3]->fCpuUsage <= nProcCpuPercent)
							{
								ppc = ppcu[5]; ppcu[5] = ppcu[4]; ppcu[4] = ppcu[3]; ppcu[3] = ppc;
								ppcu[3]->dwProcessID = pe.th32ProcessID; ppcu[3]->fCpuUsage = nProcCpuPercent;
								lstrcpyn(ppcu[3]->szExe, pe.szExeFile, ARRAYSIZE(ppcu[3]->szExe));
							}
							else if (ppcu[4]->fCpuUsage <= nProcCpuPercent)
							{
								ppc = ppcu[5]; ppcu[5] = ppcu[4]; ppcu[4] = ppc;
								ppcu[4]->dwProcessID = pe.th32ProcessID; ppcu[4]->fCpuUsage = nProcCpuPercent;
								lstrcpyn(ppcu[4]->szExe, pe.szExeFile, ARRAYSIZE(ppcu[4]->szExe));
							}
							else if (ppcu[5]->fCpuUsage <= nProcCpuPercent)
							{
								ppcu[5]->dwProcessID = pe.th32ProcessID; ppcu[5]->fCpuUsage = nProcCpuPercent;
								lstrcpyn(ppcu[5]->szExe, pe.szExeFile, ARRAYSIZE(ppcu[5]->szExe));
							}
						}
					}
					CloseHandle(hProc);
				}
			}
			ret = Process32Next(hs, &pe);
		}
		CloseHandle(hs);
	}
	ReleaseSRWLockExclusive(&g_processLock);
}
int GetProcessMemUsage()//获取进程内存占用前五
{
	AcquireSRWLockExclusive(&g_processLock);
	if (!inTipsProcessX)
	{
		ppmu[0] = &pmu[0];
		ppmu[1] = &pmu[1];
		ppmu[2] = &pmu[2];
		ppmu[3] = &pmu[3];
		ppmu[4] = &pmu[4];
		ppmu[5] = &pmu[5];
		memset(pmu, 0, sizeof pmu);
		pmu[0].dwMemUsage = 0;
		pmu[1].dwMemUsage = 0;
		pmu[2].dwMemUsage = 0;
		pmu[3].dwMemUsage = 0;
		pmu[4].dwMemUsage = 0;
		pmu[5].dwMemUsage = 0;
	}
	PROCESSENTRY32 pe;
	pe.dwSize = sizeof(PROCESSENTRY32);
	int n = 0;
	HANDLE hs = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (hs != INVALID_HANDLE_VALUE)
	{
		BOOL ret = Process32First(hs, &pe);
		while (ret)
		{
			if (n < INT_MAX)
				++n;
			if (lstrcmp(pe.szExeFile, L"Memory Compression") != 0 && !inTipsProcessX)
			{
				HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
				if (hProc)
				{
					PROCESS_MEMORY_COUNTERS_EX pmc{};
					if (GetProcessMemoryInfo(hProc, (PPROCESS_MEMORY_COUNTERS)&pmc, sizeof(pmc)))
					{
						//QueryWorkingSet()
						PROCESSMEMORYUSAGE* ppm;
						if (ppmu[0]->dwMemUsage <= pmc.WorkingSetSize)
						{
							ppm = ppmu[5];
							ppmu[5] = ppmu[4];
							ppmu[4] = ppmu[3];
							ppmu[3] = ppmu[2];
							ppmu[2] = ppmu[1];
							ppmu[1] = ppmu[0];
							ppmu[0] = ppm;
							ppmu[0]->dwProcessID = pe.th32ProcessID;
							ppmu[0]->dwMemUsage = pmc.WorkingSetSize;
							lstrcpyn(ppmu[0]->szExe, pe.szExeFile, 36);

						}
						else if (ppmu[1]->dwMemUsage <= pmc.WorkingSetSize)
						{
							ppm = ppmu[5];
							ppmu[5] = ppmu[4];
							ppmu[4] = ppmu[3];
							ppmu[3] = ppmu[2];
							ppmu[2] = ppmu[1];
							ppmu[1] = ppm;
							ppmu[1]->dwProcessID = pe.th32ProcessID;
							ppmu[1]->dwMemUsage = pmc.WorkingSetSize;
							lstrcpyn(ppmu[1]->szExe, pe.szExeFile, 36);

						}
						else if (ppmu[2]->dwMemUsage <= pmc.WorkingSetSize)
						{
							ppm = ppmu[5];
							ppmu[5] = ppmu[4];
							ppmu[4] = ppmu[3];
							ppmu[3] = ppmu[2];
							ppmu[2] = ppm;
							ppmu[2]->dwProcessID = pe.th32ProcessID;
							ppmu[2]->dwMemUsage = pmc.WorkingSetSize;
							lstrcpyn(ppmu[2]->szExe, pe.szExeFile, 36);

						}
						else if (ppmu[3]->dwMemUsage <= pmc.WorkingSetSize)
						{
							ppm = ppmu[5];
							ppmu[5] = ppmu[4];
							ppmu[4] = ppmu[3];
							ppmu[3] = ppm;
							ppmu[3]->dwProcessID = pe.th32ProcessID;
							ppmu[3]->dwMemUsage = pmc.WorkingSetSize;
							lstrcpyn(ppmu[3]->szExe, pe.szExeFile, 36);
						}
						else if (ppmu[4]->dwMemUsage <= pmc.WorkingSetSize)
						{
							ppm = ppmu[5];
							ppmu[5] = ppmu[4];
							ppmu[4] = ppm;
							ppmu[4]->dwProcessID = pe.th32ProcessID;
							ppmu[4]->dwMemUsage = pmc.WorkingSetSize;
							lstrcpyn(ppmu[4]->szExe, pe.szExeFile, 36);
						}
						else if (ppmu[5]->dwMemUsage <= pmc.WorkingSetSize)
						{
							ppmu[5]->dwProcessID = pe.th32ProcessID;
							ppmu[5]->dwMemUsage = pmc.WorkingSetSize;
							lstrcpyn(ppmu[5]->szExe, pe.szExeFile, 36);
						}
					}
					CloseHandle(hProc);
				}
			}
			ret = Process32Next(hs, &pe);
		}
		CloseHandle(hs);
	}
	nProcess = n;
	ReleaseSRWLockExclusive(&g_processLock);
	return n;
}
void DrawDisk(HDC mdc, LPRECT lpRect, double dwByte,BOOL bReadWrite)
{
	if (!mdc || !lpRect)
		return;
	// PDH values are floating point data from a provider boundary.  Reject
	// NaN/inf and clamp before converting f_byte*100 to int; an out-of-range
	// floating-point conversion is undefined and could corrupt the varargs
	// call below on a malformed counter response.
	if (!std::isfinite(dwByte) || dwByte < 0.0)
		dwByte = 0.0;
	const double maxDisplayBytes = ((double)INT_MAX - 1.0) * 1073741824.0 / 100.0;
	if (dwByte > maxDisplayBytes)
		dwByte = maxDisplayBytes;
	WCHAR szWriteS[] = L"X:";
	WCHAR szWriteS2[] = L"";
	WCHAR szReadS[] = L"R:";
	WCHAR szReadS2[] = L"";
	WCHAR* szT;
	if (bReadWrite)
	{
		if (TraySave.iMonitorSimple == 1)
			szT = szWriteS;
		else if (TraySave.iMonitorSimple == 2)
			szT = szWriteS2;
		else
			szT = TraySave.szDiskWriteSec;
	}
	else
	{
		if (TraySave.iMonitorSimple == 1)
			szT = szReadS;
		else if (TraySave.iMonitorSimple == 2)
			szT = szReadS2;
		else
			szT = TraySave.szDiskReadSec;
	}
	WCHAR sz[24];
	COLORREF rgb;
	if (dwByte/1024/1024 < TraySave.dNumValues2[0])
		rgb = TraySave.cMonitorColor[1];
	else if (dwByte/1024/1024 < TraySave.dNumValues2[1])
		rgb = TraySave.cMonitorColor[2];
	else
		rgb = TraySave.cMonitorColor[3];
	SetTextColor(mdc, rgb);
	double f_byte = dwByte;
	if (dwByte < 1048576000)
	{		
		f_byte /= 1048576;
		int m_byte = int(f_byte * 100);
		if (f_byte >= 100)
			wsprintf(sz, L"%dM",  m_byte / 100);
		else if (f_byte >= 10)
			wsprintf(sz, L"%d.%.1dM", m_byte / 100, (m_byte / 10) % 10);
		else
			wsprintf(sz, L"%d.%.2dM", m_byte / 100, m_byte % 100);
	}
	else
	{
		f_byte /= 1073741824;
		int g_byte = int(f_byte * 100);
		if (f_byte >= 100)
			wsprintf(sz, L"%dG", g_byte / 100);
		else if (f_byte >= 10)
			wsprintf(sz, L"%d.%.1dG", g_byte / 100, (g_byte / 10) % 10);
		else
			wsprintf(sz, L"%d.%.2dG", g_byte / 100, g_byte % 100);
	}
	DrawShadowText(mdc, szT, lstrlen(szT), lpRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
	DrawShadowText(mdc, sz, lstrlen(sz), lpRect, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
}
void DrawTraffic(HDC mdc, LPRECT lpRect, ULONG64 dwByte, BOOL bInOut)
{
	WCHAR szInS[] = L"↓:";
	WCHAR szInS2[] = L"";
	WCHAR szOutS[] = L"↑:";
	WCHAR szOutS2[] = L"";
	WCHAR* szT;
	if (bInOut)
	{
		if (TraySave.iMonitorSimple == 1)
			szT = szInS;
		else if (TraySave.iMonitorSimple == 2)
			szT = szInS2;
		else
			szT = TraySave.szTrafficIn;
	}
	else
	{
		if (TraySave.iMonitorSimple == 1)
			szT = szOutS;
		else if (TraySave.iMonitorSimple == 2)
			szT = szOutS2;
		else
			szT = TraySave.szTrafficOut;
	}
	WCHAR sz[24];
	COLORREF rgb;
	if (dwByte < TraySave.dNumValues[0])
		rgb = TraySave.cMonitorColor[1];
	else if (dwByte < TraySave.dNumValues[1])
		rgb = TraySave.cMonitorColor[2];
	else
		rgb = TraySave.cMonitorColor[3];
	SetTextColor(mdc, rgb);
	GetTrafficStr(sz, dwByte, HIWORD(TraySave.iUnit),LOWORD(TraySave.iUnit));
	DrawShadowText(mdc, szT, lstrlen(szT), lpRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
	DrawShadowText(mdc, sz, lstrlen(sz), lpRect, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
}
//extern "C" WINUSERAPI BOOL WINAPI TrackMouseEvent(LPTRACKMOUSEEVENT lpEventTrack);
BOOL bEvent = FALSE;//
BOOL SetTrackMouseEvent(HWND hWnd, DWORD dwFlags)
{
	TRACKMOUSEEVENT csTME;
	csTME.cbSize = sizeof(csTME);
	csTME.dwFlags = dwFlags;
	csTME.hwndTrack = hWnd;// 指定要 追踪 的窗口
	csTME.dwHoverTime = 300;  // 鼠标在按钮上停留超过 300ms ，才认为状态为 HOVER
	return TrackMouseEvent(&csTME);
}
INT_PTR CALLBACK TimeProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)//任务栏信息窗口过程
{
	switch (message)
	{
	case WM_INITDIALOG:
		return (INT_PTR)TRUE;
	case WM_ERASEBKGND:
	{
		//		PAINTSTRUCT ps;
		HDC hdc = (HDC)wParam;//BeginPaint(hDlg, &ps);		
		RECT rc{};
		if (!hdc || !GetClientRect(hDlg, &rc) || rc.right <= rc.left || rc.bottom <= rc.top)
			return TRUE;
		HDC mdc = CreateCompatibleDC(hdc);
		if (mdc)
		{
			HBITMAP hMemBmp = CreateCompatibleBitmap(hdc, rc.right - rc.left, rc.bottom - rc.top);
			if (!hMemBmp)
			{
				DeleteDC(mdc);
				return TRUE;
			}
			HBITMAP oldBmp = (HBITMAP)SelectObject(mdc, hMemBmp);
			if (!oldBmp || oldBmp == (HBITMAP)HGDI_ERROR)
			{
				DeleteObject(hMemBmp);
				DeleteDC(mdc);
				return TRUE;
			}

			COLORREF rgb(RGB(255, 255, 255));
			COLORREF cBack = RGB(0, 0, 1);
			if (bThemeMode != 0)
			{
				rgb = RGB(8, 8, 8);
				//			if(rovi.dwBuildNumber>22000)
				//				cBack = RGB(254, 254, 255);
			}
			if (hWin11UI)
			{
				HBRUSH hb = CreateSolidBrush(cBack);
				if (hb)
				{
					FillRect(mdc, &rc, hb);
					DeleteObject(hb);
				}
			}
			SYSTEMTIME systm;
			GetLocalTime(&systm);
			WCHAR sz[16];
			TCHAR szWeek[7][2] = { L"日",L"一",L"二",L"三",L"四",L"五",L"六" };

			int fsize;
			if (hWin11UI)
			{
				fsize = DPI(-11);
				wsprintf(sz, L"%.2d'%s", systm.wSecond, szWeek[systm.wDayOfWeek]);
			}
			else
			{
				fsize = DPI(-12);
				wsprintf(sz, L"%s%.2d:%.2d:%.2d", szWeek[systm.wDayOfWeek], systm.wHour, systm.wMinute, systm.wSecond);
			}
			HFONT hFont = CreateFont(fsize, 0, 0, 0, 0, false, false, false,
				DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
				CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY,
				DEFAULT_PITCH, L"微软雅黑");
			HFONT oldFont = NULL;
			if (hFont)
				oldFont = (HFONT)SelectObject(mdc, hFont);
			SetBkMode(mdc, TRANSPARENT);
			SetTextColor(mdc, rgb);
			if (!hWin11UI)
				DrawText(mdc, sz, lstrlen(sz), &rc, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
			else
				DrawText(mdc, sz, 4, &rc, DT_LEFT | DT_SINGLELINE | DT_BOTTOM);
			if (oldFont && oldFont != (HFONT)HGDI_ERROR)
				SelectObject(mdc, oldFont);
			if (hFont)
				DeleteObject(hFont);

			if (!hWin11UI)
			{
				BYTE* lpvBits = NULL;
				BITMAPINFO binfo;
				memset(&binfo, 0, sizeof(BITMAPINFO));
				binfo.bmiHeader.biBitCount = 32;     //每个像素多少位，也可直接写24(RGB)或者32(RGBA)
				binfo.bmiHeader.biCompression = 0;
				binfo.bmiHeader.biHeight = rc.bottom - rc.top;
				binfo.bmiHeader.biPlanes = 1;
				DWORD imageSize = 0;
				if (ComputeDibImageSize(rc.right - rc.left, rc.bottom - rc.top, &imageSize))
					binfo.bmiHeader.biSizeImage = imageSize;
				binfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				binfo.bmiHeader.biWidth = rc.right - rc.left;
				if (binfo.bmiHeader.biSizeImage != 0)
					lpvBits = (BYTE*)HeapAlloc(GetProcessHeap(), 0, binfo.bmiHeader.biSizeImage);
				//		GetDIBits(mdc, hMemBmp, 0, rc.bottom - rc.top, lpvBits, &bmpInfo, DIB_RGB_COLORS);
				if (lpvBits && binfo.bmiHeader.biSizeImage >= 4)
				{
					if (GetDIBits(mdc, hMemBmp, 0, rc.bottom - rc.top, lpvBits, &binfo, DIB_RGB_COLORS) != 0)
					{
						for (DWORD i = 0; i + 4 <= binfo.bmiHeader.biSizeImage; i += 4)
						{
							if (lpvBits[i] > 3 || lpvBits[i + 1] != 0 || lpvBits[i + 2] != 0)
								lpvBits[i + 3] = 0x80;
						}
						SetDIBits(mdc, hMemBmp, 0, rc.bottom - rc.top, lpvBits, &binfo, DIB_RGB_COLORS);
					}
				}
				if (lpvBits)
					HeapFree(GetProcessHeap(), 0, lpvBits);
			}
			BitBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, mdc, 0, 0, SRCCOPY);
			if (oldBmp && oldBmp != (HBITMAP)HGDI_ERROR)
				SelectObject(mdc, oldBmp);
			DeleteObject(hMemBmp);
			DeleteDC(mdc);
		}
		return TRUE;
	}
	break;
	}
	return FALSE;
}

static DWORD GetSecondaryMonitorDisplayValue(const TRAYDATA* data, BOOL displayDiskActivity)
{
	if (!data)
		return 0;
	return displayDiskActivity ? data->disktime : data->iTemperature2;
}

INT_PTR CALLBACK TaskBarProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)//任务栏信息窗口过程
{
	switch (message)
	{
	case WM_INITDIALOG:		
		return (INT_PTR)TRUE;
	case WM_NCDESTROY:
		if (hTaskBar == hDlg)
			hTaskBar = NULL;
		EndArgbTextRender();
		return FALSE;
	case WM_COMMAND:
		if (LOWORD(wParam) == kMenuSettingCommand)
		{
			OpenSetting();
			return TRUE;
		}
		if (LOWORD(wParam) >= IDC_SELECT_ALL && LOWORD(wParam) <= IDC_SELECT_ALL + 99)
		{
			if (LOWORD(wParam) == IDC_SELECT_ALL)
				TraySave.AdpterName[0] = L'\0';
			else
			{
				int x = LOWORD(wParam) - IDC_SELECT_ALL;
				AcquireSRWLockShared(&g_networkLock);
				PIP_ADAPTER_ADDRESSES paa = piaa;
				int n = 1;
				DWORD adapterWalk = 0;
				while (paa && adapterWalk++ < (DWORD)kMaxTrafficEntries * 4u)
				{
					if (paa->IfType != IF_TYPE_SOFTWARE_LOOPBACK && paa->IfType != IF_TYPE_TUNNEL)
					{
						if (n == x)
						{
							if (paa->AdapterName)
								lstrcpynA(TraySave.AdpterName, paa->AdapterName, ARRAYSIZE(TraySave.AdpterName));
							break;
						}
						n++;
					}
					paa = paa->Next;
				}
				ReleaseSRWLockShared(&g_networkLock);
			}
			WriteReg();
			AcquireSRWLockExclusive(&g_networkLock);
			if (TrayData)
			{
				TrayData->m_last_in_bytes = 0;
				TrayData->m_last_out_bytes = 0;
				TrayData->s_in_byte = 0;
				TrayData->s_out_byte = 0;
			}
			ReleaseSRWLockExclusive(&g_networkLock);
		}
		else if (LOWORD(wParam) >= IDC_DISK_ALL && LOWORD(wParam) <= IDC_DISK_ALL + 99)
		{
			if (LOWORD(wParam) == IDC_DISK_ALL)
				TraySave.szDisk = L'\0';
			else
			{
				TraySave.szDisk = LOWORD(wParam) - IDC_DISK_ALL;
			}
			WriteReg();
			SwitchPDH(FALSE);
			SwitchPDH(TRUE);
			if (TrayData)
			{
				TrayData->diskreadbyte = 0;
				TrayData->diskwritebyte = 0;
				TrayData->disktime = 0;
			}
		}
		break;
	case WM_MOUSEMOVE:
		if (gMonitorCalibrating && (GetKeyState(VK_LBUTTON) & 0x8000))
		{
			POINT cursor{};
			if (GetCursorPos(&cursor))
			{
				int dx = cursor.x - gMonitorDragStartCursor.x;
				int dy = cursor.y - gMonitorDragStartCursor.y;
				SetMonitorOffset(gMonitorDragStartOffsetX + dx, gMonitorDragStartOffsetY + dy);
				AdjustWindowPos();
			}
			return TRUE;
		}
		if (bEvent == FALSE && (TraySave.bMonitorTips||TraySave.bMonitorPrice))
		{
			SetTrackMouseEvent(hTaskBar, TME_LEAVE | TME_HOVER);
			bEvent = TRUE;
		}
		break;
	case WM_MOUSEHOVER:
	{
		if (!IsWindowVisible(hTaskBar) || ShouldHideMonitorForFullscreen())
			break;
		POINT pt;
		RECT rc;
		GetCursorPos(&pt);
		GetWindowRect(hTaskBar,&rc);
		BOOL bV = FALSE;
		if (rc.bottom - rc.top > rc.right - rc.left)
			bV = TRUE;
		if (TraySave.bMonitorPrice&&((pt.x > rc.right - wPrice&&!bV)||(pt.y>rc.bottom-wHeight*2-(TraySave.bTwoFour*wHeight*2) && bV)))
		{
			if (IsWindow(hTaskTips))
			{
				AcquireSRWLockExclusive(&g_processLock);
				ClearProcessSnapshotUnlocked();
				ReleaseSRWLockExclusive(&g_processLock);
				DestroyWindow(hTaskTips);
			}
			if (!IsWindow(hPrice))
			{
				hPrice = ::CreateDialog(hInst, MAKEINTRESOURCE(IDD_PRICE), NULL, (DLGPROC)PriceProc);
				if (hPrice && TraySave.bTwoFour)
				{
					RECT rc;
					GetWindowRect(hPrice, &rc);
					SetWindowPos(hPrice, HWND_TOPMOST, 0, 0, (rc.right - rc.left) * 2, rc.bottom - rc.top, SWP_NOMOVE);
				}
				if (hPrice)
					SendMessage(hPrice, WM_COMMAND, IDC_TWOFOUR, 888);
			}
		}
		else if (!IsWindowVisible(hTaskTips)&&TraySave.bMonitorTips)
		{
/*
			if (s_in_byte == 0)
				return FALSE;
*/			
			if (IsWindow(hPrice))
				DestroyWindow(hPrice);
			if (!IsWindow(hTaskTips))
			{
				hTaskTips = ::CreateDialog(hInst, MAKEINTRESOURCE(IDD_TIPS), NULL, (DLGPROC)TaskTipsProc);
				if (hTaskTips)
					SetLayeredWindowAttributes(hTaskTips, 0, 255, LWA_ALPHA);
			}
			if (!IsWindow(hTaskTips))
				break;
			AcquireSRWLockShared(&g_networkLock);
			int trafficCount = nTraffic;
			ReleaseSRWLockShared(&g_networkLock);
			int processCount = GetProcessMemUsage();
			AcquireSRWLockExclusive(&g_processLock);
			EnsureProcessTimeBufferUnlocked(processCount);
			ReleaseSRWLockExclusive(&g_processLock);
			GetProcessCpuUsage();
			HDC mdc = GetDC(hMain);
			SIZE tSize = { 160, 16 };
			gTipsDrawFontHeight = DPI(TraySave.TipsFontSize);
			if (mdc)
			{
				LOGFONT tipsFont = TraySave.TipsFont;
				tipsFont.lfHeight = gTipsDrawFontHeight;
				HFONT hTipsFont = CreateFontIndirect(&tipsFont); //创建字体
				HFONT oldFont = NULL;
				if (hTipsFont)
					oldFont = (HFONT)SelectObject(mdc, hTipsFont);
				if (!GetTextExtentPoint(mdc, L"虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存", 36, &tSize) ||
					tSize.cx <= 0 || tSize.cy <= 0)
					tSize = { 160, 16 };
				if (oldFont && oldFont != (HFONT)HGDI_ERROR)
					SelectObject(mdc, oldFont);
				if (hTipsFont)
					DeleteObject(hTipsFont);
				ReleaseDC(hMain, mdc);
			}
			int x, y, w, h;
			w = tSize.cx > 0 ? tSize.cx : 160;
			wTipsHeight = tSize.cy > 0 ? tSize.cy : 16;
			if (trafficCount < 0)
				trafficCount = 0;
			if (trafficCount > kMaxTrafficEntries)
				trafficCount = kMaxTrafficEntries;
			SIZE_T tipHeight = (SIZE_T)wTipsHeight * (SIZE_T)(trafficCount + 14);
			RECT wrc{}, src{};
			if (!GetWindowRect(hDlg, &wrc) || !GetScreenRectSafe(hDlg, &src, TRUE))
				return TRUE;
			// A 150%/200% display scale can make the complete tips panel taller
			// than the usable desktop.  Re-measure it with a temporary smaller font
			// so all rows and the Settings/Exit buttons remain on-screen.
			int workHeight = src.bottom - src.top;
			int maxTipHeight = workHeight > 0 ? (workHeight * 85 / 100) : 0;
			int rowCount = trafficCount + 14;
			if (maxTipHeight > 0 && rowCount > 0 && tipHeight > (SIZE_T)maxTipHeight)
			{
				int scaledFontHeight = maxTipHeight / rowCount;
				if (scaledFontHeight < 12)
					scaledFontHeight = 12;
				if (scaledFontHeight < gTipsDrawFontHeight)
				{
					gTipsDrawFontHeight = scaledFontHeight;
					HDC measureDC = GetDC(hMain);
					if (measureDC)
					{
						LOGFONT tipsFont = TraySave.TipsFont;
						tipsFont.lfHeight = gTipsDrawFontHeight;
						HFONT hTipsFont = CreateFontIndirect(&tipsFont);
						HFONT oldFont = NULL;
						if (hTipsFont)
							oldFont = (HFONT)SelectObject(measureDC, hTipsFont);
						if (!GetTextExtentPoint(measureDC, L"虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存虚拟内存", 36, &tSize) ||
							tSize.cx <= 0 || tSize.cy <= 0)
							tSize = { 160, 16 };
						if (oldFont && oldFont != (HFONT)HGDI_ERROR)
							SelectObject(measureDC, oldFont);
						if (hTipsFont)
							DeleteObject(hTipsFont);
						ReleaseDC(hMain, measureDC);
					}
					w = tSize.cx > 0 ? tSize.cx : 160;
					wTipsHeight = tSize.cy > 0 ? tSize.cy : 16;
					tipHeight = (SIZE_T)wTipsHeight * (SIZE_T)rowCount;
				}
			}
			int workWidth = src.right - src.left;
			if (workWidth > 0 && w > workWidth * 92 / 100)
				w = workWidth * 92 / 100;
			if (tipHeight == 0 || tipHeight > INT_MAX || w > INT_MAX)
			{
				ShowWindow(hTaskTips, SW_HIDE);
				return TRUE;
			}
			h = (int)tipHeight;
			if (wrc.bottom + h > src.bottom)
				y = wrc.top - h;
			else
				y = wrc.bottom;
			if (wrc.right - (wrc.right - wrc.left) / 2 + w / 2 > src.right)
				x = src.right - w;
			else if (wrc.right - (wrc.right - wrc.left) / 2 - w / 2 < src.left)
				x = src.left;
			else
				x = wrc.right - (wrc.right - wrc.left) / 2 - w / 2;
			SetWindowPos(hTaskTips, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
			HRGN hRgn = CreateRoundRectRgn(0, 0, w + 1, h + 1, 11, 11);
			if (hRgn)
			{
				if (!SetWindowRgn(hTaskTips, hRgn, FALSE))
					DeleteObject(hRgn);
			}
//			SetCursorPos(2498, 1398);
//			mouse_event(MOUSEEVENTF_MOVE, 2380, 1398, 0, 0);
//			mouse_event(MOUSEEVENTF_LEFTDOWN, 2500, 1398, 0, 0);
//			mouse_event(MOUSEEVENTF_LEFTUP, 2500, 1398, 0, 0);
		}
	}
	break;
	case WM_MOUSELEAVE:
		bEvent = FALSE;
		break;
	case  WM_RBUTTONDOWN:
	{
		POINT pt;
		RECT rc;
		GetCursorPos(&pt);
		ScreenToClient(hDlg, &pt);
		GetClientRect(hTaskBar, &rc);
		BOOL bV = FALSE;
		if (rc.bottom - rc.top > rc.right - rc.left)
		{
			bV = TRUE;
			rc.bottom = wHeight * 2;
		}
		else
			rc.right = wTraffic;
		if (TraySave.bMonitorTraffic&&PtInRect(&rc,pt))
		{
			ShowSelectMenu(TRUE);
			return true;
		}
		if (bV)
		{
			OffsetRect(&rc, 0, (TraySave.bMonitorTraffic + TraySave.bMonitorUsage + TraySave.bMonitorTemperature) * 2 * wHeight);
			if (!bRing0)
				OffsetRect(&rc, 0, -wHeight);
			if (hOHMA && TraySave.bMonitorTemperature)
				rc.bottom += wHeight * 2;
		}
		else
		{
			OffsetRect(&rc, wTraffic + wUsage + wTemperature, 0);
			rc.right = rc.left + wDisk;
		}
		if (TraySave.bMonitorDisk && PtInRect(&rc, pt))
		{
			ShowSelectMenu(FALSE);
			return true;
		}
		if (bV)
		{
			OffsetRect(&rc, 0, wHeight*2);
		}
		else
		{
			OffsetRect(&rc, wDisk, 0);
			rc.right = rc.left + wTime;
		}
		if (TraySave.bMonitorTime && PtInRect(&rc, pt))
			RunProcess(NULL, szTimeDateCpl);
		else
			OpenSetting();
		return TRUE;
	}
	break;
	case WM_PAINT:
	{
		PAINTSTRUCT ps{};
		gTaskBarRasterizedDuringPaintBegin = FALSE;
		gTaskBarPaintBeginActive = TRUE;
		HDC paintDC = BeginPaint(hDlg, &ps);
		gTaskBarPaintBeginActive = FALSE;
		if (paintDC)
		{
			LONG paintCount = InterlockedIncrement(&gTaskBarPaintCount);
			if (paintCount <= 12 || (paintCount % 60) == 0)
				TraySRuntimeLogFormat(L"TaskBar WM_PAINT hwnd=%p count=%ld rect=%ld,%ld,%ld,%ld",
					hDlg, paintCount, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right, ps.rcPaint.bottom);
			// BeginPaint may already have synchronously rendered WM_ERASEBKGND.
			// Reuse that frame instead of uploading a second copy. When the update
			// region did not request an erase, render once here as a fallback.
			if (!gTaskBarRasterizedDuringPaintBegin)
				SendMessage(hDlg, WM_ERASEBKGND, (WPARAM)paintDC, 0);
		}
		EndPaint(hDlg, &ps);
		return TRUE;
	}
	case WM_CONTEXTMENU:
		// Composition popups can deliver a context-menu message without a
		// preceding WM_RBUTTONDOWN. Treat it as the settings gesture.
		OpenSetting();
		return TRUE;
	case WM_LBUTTONDOWN:
	{
		if (!TraySave.bMonitorFloat && (GetKeyState(VK_CONTROL) & 0x8000))
		{
			// Ctrl+drag provides an immediate calibration mode for the anchored
			// taskbar overlay.  The offset is stored in the two reserved config
			// slots, so it survives Explorer restarts and DPI changes.
			if (GetCursorPos(&gMonitorDragStartCursor))
			{
				gMonitorDragStartOffsetX = GetMonitorOffsetX();
				gMonitorDragStartOffsetY = GetMonitorOffsetY();
				gMonitorCalibrating = TRUE;
				SetCapture(hDlg);
			}
			return TRUE;
		}
		if (TraySave.bMonitorFloat)
		{
			bTaskBarMoveing = TRUE;
			PostMessage(hDlg, WM_NCLBUTTONDOWN, HTCAPTION, lParam);
			SetTimer(hDlg, 11, 1000, NULL);
		}
		return TRUE;
		/*
				else
					RunProcess(szNetCpl);
		*/
	}
	break;
	case WM_LBUTTONUP:
		if (gMonitorCalibrating)
		{
			FinishMonitorCalibration(hDlg);
			return TRUE;
		}
		if (!TraySave.bMonitorFloat)
		{
			// The monitor is an overlay, so a click must be handled here instead
			// of being passed through to Explorer.  The old code had an empty
			// non-floating branch, which made the visible monitor appear inert.
			if (IsWindow(hTaskTips))
				ShowWindow(hTaskTips, SW_HIDE);
			if (IsWindow(hPrice))
				ShowWindow(hPrice, SW_HIDE);
			OpenSetting();
			return TRUE;
		}
		break;
	case WM_CANCELMODE:
	case WM_CAPTURECHANGED:
	case WM_DESTROY:
		FinishMonitorCalibration(hDlg);
		break;
	case WM_TIMER:
		if (wParam == 11)
		{
			if (!KEYDOWN(VK_LBUTTON))
			{
				if (TraySave.bMonitorFloat && bTaskBarMoveing)
				{
					RECT wrc;
					GetWindowRect(hDlg, &wrc);
					TraySave.dMonitorPoint.x = wrc.left;
					TraySave.dMonitorPoint.y = wrc.top;
					WriteReg();
					bTaskBarMoveing = FALSE;
					KillTimer(hDlg, wParam);
				}
			}
		}
		else if (wParam == 9)
		{
			KillTimer(hDlg, wParam);
			ShowWindow(hDlg, SW_SHOWNOACTIVATE);
		}
		else if (wParam == 5)////////////////////////////////////////////////光标移出弹出式菜单自动隐藏菜单
		{

			HWND hMenu = FindWindow(L"#32768", NULL);
			POINT pt;
			GetCursorPos(&pt);
			if (WindowFromPoint(pt) != hMenu)
			{
				KillTimer(hDlg, wParam);
				PostMessage(hMenu, WM_CLOSE, NULL, NULL);
			}
		}
		else if (wParam == 3)
		{
			if (TraySave.bSecond)
			{
				if (IsWindow(hTime))
					::InvalidateRect(hTime, NULL, TRUE);
			}
			if (IsWindow(hTaskBar))
			{
				::InvalidateRect(hTaskBar, NULL, TRUE);
				UpdateWindow(hTaskBar);
			}
			if (TraySave.bMonitorPrice)
			{
				TrayData->iPriceUpDown[0] = 0;
				TrayData->iPriceUpDown[1] = 0;
				if (TrayData->fLastPrice1 != 0)
				{

					if (TraySave.HighRemind[0] != 0 && TraySave.HighRemind[0] < TrayData->fLastPrice1 && TraySave.bCheckHighRemind[0])
						TrayData->iPriceUpDown[0] = MB_ICONHAND;
					if (TraySave.HighRemind[1]!=0&&TraySave.HighRemind[1] < TrayData->fLastPrice1 && TraySave.bCheckHighRemind[1])
						TrayData->iPriceUpDown[0] = MB_ICONHAND;
					if (TraySave.HighRemind[2] != 0 && TraySave.HighRemind[2] < TrayData->fLastPrice1 && TraySave.bCheckHighRemind[2])
						TrayData->iPriceUpDown[0] = MB_ICONHAND;
					if (TraySave.LowRemind[0] != 0 && TraySave.LowRemind[0] > TrayData->fLastPrice1 && TraySave.bCheckLowRemind[0])
						TrayData->iPriceUpDown[0] = MB_ICONWARNING;
					if (TraySave.LowRemind[1] != 0 && TraySave.LowRemind[1] > TrayData->fLastPrice1 && TraySave.bCheckLowRemind[1])
						TrayData->iPriceUpDown[0] = MB_ICONWARNING;
					if (TraySave.LowRemind[2] != 0 && TraySave.LowRemind[2] > TrayData->fLastPrice1 && TraySave.bCheckLowRemind[2])
						TrayData->iPriceUpDown[0] = MB_ICONWARNING;
					if (TrayData->iPriceUpDown[0] != 0)
						MessageBeep(TrayData->iPriceUpDown[0]);
				}
				if (TrayData->fLastPrice2 != 0)
				{
					if (TraySave.HighRemind[3]!=0&&TraySave.HighRemind[3] < TrayData->fLastPrice2 && TraySave.bCheckHighRemind[3])
						TrayData->iPriceUpDown[1] = MB_ICONHAND;
					if (TraySave.HighRemind[4] != 0 && TraySave.HighRemind[4] < TrayData->fLastPrice2 && TraySave.bCheckHighRemind[4])
						TrayData->iPriceUpDown[1] = MB_ICONHAND;
					if (TraySave.HighRemind[5] != 0 && TraySave.HighRemind[5] < TrayData->fLastPrice2 && TraySave.bCheckHighRemind[5])
						TrayData->iPriceUpDown[1] = MB_ICONHAND;
					if (TraySave.LowRemind[3]!=0&&TraySave.LowRemind[3] > TrayData->fLastPrice2 && TraySave.bCheckLowRemind[3])
						TrayData->iPriceUpDown[1] = MB_ICONWARNING;
					if (TraySave.LowRemind[4] != 0 && TraySave.LowRemind[4] > TrayData->fLastPrice2 && TraySave.bCheckLowRemind[4])
						TrayData->iPriceUpDown[1] = MB_ICONWARNING;
					if (TraySave.LowRemind[5] != 0 && TraySave.LowRemind[5] > TrayData->fLastPrice2 && TraySave.bCheckLowRemind[5])
						TrayData->iPriceUpDown[1] = MB_ICONWARNING;
					if (TrayData->iPriceUpDown[1] != 0)
						MessageBeep(TrayData->iPriceUpDown[1]);
				}
				if (TraySave.bTwoFour)
				{
					TrayData->iPriceUpDown[2] = 0;
					TrayData->iPriceUpDown[3] = 0;
					if (TrayData->fLastPrice3 != 0)
					{

						if (TraySave.HighRemind[6] != 0 && TraySave.HighRemind[6] < TrayData->fLastPrice3 && TraySave.bCheckHighRemind[6])
							TrayData->iPriceUpDown[2] = MB_ICONHAND;
						if (TraySave.HighRemind[7] != 0 && TraySave.HighRemind[7] < TrayData->fLastPrice3 && TraySave.bCheckHighRemind[7])
							TrayData->iPriceUpDown[2] = MB_ICONHAND;
						if (TraySave.HighRemind[8] != 0 && TraySave.HighRemind[8] < TrayData->fLastPrice3 && TraySave.bCheckHighRemind[8])
							TrayData->iPriceUpDown[2] = MB_ICONHAND;
						if (TraySave.LowRemind[6] != 0 && TraySave.LowRemind[6] > TrayData->fLastPrice3 && TraySave.bCheckLowRemind[6])
							TrayData->iPriceUpDown[2] = MB_ICONWARNING;
						if (TraySave.LowRemind[7] != 0 && TraySave.LowRemind[7] > TrayData->fLastPrice3 && TraySave.bCheckLowRemind[7])
							TrayData->iPriceUpDown[2] = MB_ICONWARNING;
						if (TraySave.LowRemind[8] != 0 && TraySave.LowRemind[8] > TrayData->fLastPrice3 && TraySave.bCheckLowRemind[8])
							TrayData->iPriceUpDown[2] = MB_ICONWARNING;
						if (TrayData->iPriceUpDown[2] != 0)
							MessageBeep(TrayData->iPriceUpDown[2]);
					}
					if (TrayData->fLastPrice4 != 0)
					{
						if (TraySave.HighRemind[9] != 0 && TraySave.HighRemind[9] < TrayData->fLastPrice4 && TraySave.bCheckHighRemind[9])
							TrayData->iPriceUpDown[3] = MB_ICONHAND;
						if (TraySave.HighRemind[10] != 0 && TraySave.HighRemind[10] < TrayData->fLastPrice4 && TraySave.bCheckHighRemind[10])
							TrayData->iPriceUpDown[3] = MB_ICONHAND;
						if (TraySave.HighRemind[11] != 0 && TraySave.HighRemind[11] < TrayData->fLastPrice4 && TraySave.bCheckHighRemind[11])
							TrayData->iPriceUpDown[3] = MB_ICONHAND;
						if (TraySave.LowRemind[9] != 0 && TraySave.LowRemind[9] > TrayData->fLastPrice4 && TraySave.bCheckLowRemind[9])
							TrayData->iPriceUpDown[3] = MB_ICONWARNING;
						if (TraySave.LowRemind[10] != 0 && TraySave.LowRemind[10] > TrayData->fLastPrice4 && TraySave.bCheckLowRemind[10])
							TrayData->iPriceUpDown[3] = MB_ICONWARNING;
						if (TraySave.LowRemind[11] != 0 && TraySave.LowRemind[11] > TrayData->fLastPrice4 && TraySave.bCheckLowRemind[11])
							TrayData->iPriceUpDown[3] = MB_ICONWARNING;
						if (TrayData->iPriceUpDown[3] != 0)
							MessageBeep(TrayData->iPriceUpDown[3]);
					}
				}
			}
			if (TraySave.bSound)
			{
				if (TraySave.bMonitorTraffic)
					if (TraySave.dNumValues[8] != 0 && (TrayData->s_in_byte > TraySave.dNumValues[8] || TrayData->s_out_byte > TraySave.dNumValues[8]))
						MessageBeep(MB_ICONHAND);
				if (TraySave.bMonitorTemperature)
					if (TraySave.dNumValues[9] != 0 && ((DWORD)TrayData->iTemperature1 > TraySave.dNumValues[9] || (DWORD)TrayData->iTemperature2 > TraySave.dNumValues[9]))
						MessageBeep(MB_ICONHAND);
				if (TraySave.bMonitorUsage)
					if ((TraySave.dNumValues[10] != 0 && (DWORD)iCPU > TraySave.dNumValues[10]) || (TraySave.dNumValues[11] != 0 && MemoryStatusEx.dwMemoryLoad > TraySave.dNumValues[11]))
						MessageBeep(MB_ICONHAND);
				if (TraySave.bMonitorDisk)
					if (TraySave.dNumValues2[2] != 0 && (TrayData->diskreadbyte / 1024 / 1024 > TraySave.dNumValues2[2] || TrayData->diskwritebyte / 1024 / 1024 > TraySave.dNumValues2[2]))
						MessageBeep(MB_ICONHAND);
			}
			if (ShouldHideMonitorForFullscreen())
			{
				if (IsWindow(hTaskBar))
					ShowWindow(hTaskBar, SW_HIDE);
				if (IsWindow(hTime))
					ShowWindow(hTime, SW_HIDE);
				if (IsWindow(hTaskTips))
					ShowWindow(hTaskTips, SW_HIDE);
				if (IsWindow(hPrice))
					ShowWindow(hPrice, SW_HIDE);
				break;
			}
			if (!IsWindowVisible(hTaskBar))
				break;
			POINT pt;
			GetCursorPos(&pt);
			RECT brc;
			GetWindowRect(hTaskBar, &brc);
			if (PtInRect(&brc, pt))
			{
				if (rovi.dwBuildNumber >= 22000 && !TraySave.bMonitorFloat)//&&TraySave.cMonitorColor[0]==RGB(0,0,1))
				{
					if (!ShouldHideMonitorForFullscreen())
					{

						if (!KEYDOWN(VK_LBUTTON) && !IsWindow(hTaskTips) && !IsWindow(hPrice))
						{
							SendMessage(hTaskBar, WM_MOUSEHOVER, 0, 0);
						}
					}
				}
				break;
			}
			if (TraySave.bMonitorTips)
			{
				if (IsWindow(hTaskTips))
				{
					GetWindowRect(hTaskTips, &brc);
					if (!PtInRect(&brc, pt))
					{
						DestroyWindow(hTaskTips);
					}
				}
			}
			if (TraySave.bMonitorPrice)
			{
				if (IsWindow(hPrice))
				{
					GetWindowRect(hPrice, &brc);
					if (!PtInRect(&brc, pt))
						DestroyWindow(hPrice);
				}
		}
		}
		break;
	case WM_ERASEBKGND:
	{
		//		PAINTSTRUCT ps;
		HDC hdc = (HDC)wParam;//BeginPaint(hDlg, &ps);		
		RECT initialRect{};
		if (!hdc || !GetClientRect(hDlg, &initialRect) || initialRect.right <= initialRect.left || initialRect.bottom <= initialRect.top)
			return TRUE;
		HDC mdc = CreateCompatibleDC(hdc);
		if (mdc)
		{
			RECT rc = initialRect;
			const int surfaceWidth = rc.right - rc.left;
			const int surfaceHeight = rc.bottom - rc.top;
			BOOL argbSurface = IsWin11ArgbTaskBar();
			BOOL preserveExistingArgbSurface = FALSE;
			BYTE* argbBits = NULL;
			HBITMAP hMemBmp = NULL;
			if (argbSurface)
			{
				BITMAPINFO argbInfo{};
				argbInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				argbInfo.bmiHeader.biWidth = surfaceWidth;
				argbInfo.bmiHeader.biHeight = -surfaceHeight;
				argbInfo.bmiHeader.biPlanes = 1;
				argbInfo.bmiHeader.biBitCount = 32;
				argbInfo.bmiHeader.biCompression = BI_RGB;
				hMemBmp = CreateDIBSection(hdc, &argbInfo, DIB_RGB_COLORS, (void**)&argbBits, NULL, 0);
			}
			if (!hMemBmp)
			{
				argbSurface = FALSE;
				hMemBmp = CreateCompatibleBitmap(hdc, surfaceWidth, surfaceHeight);
			}
			if (!hMemBmp)
			{
				DeleteDC(mdc);
				return TRUE;
			}
			HBITMAP oldBmp = (HBITMAP)SelectObject(mdc, hMemBmp);
			if (!oldBmp || oldBmp == (HBITMAP)HGDI_ERROR)
			{
				DeleteObject(hMemBmp);
				DeleteDC(mdc);
				return TRUE;
			}
			// Count completed frame setup for every render path, including the
			// explicit WM_ERASEBKGND fallback used when BeginPaint did not request
			// an erase. BeginPaint only needs the flag to avoid rendering this same
			// update region a second time.
			if (gTaskBarPaintBeginActive)
				gTaskBarRasterizedDuringPaintBegin = TRUE;
			InterlockedIncrement(&gTaskBarRasterCount);
			if (argbSurface && argbBits)
			{
				DWORD imageSize = 0;
				if (!ComputeDibImageSize(surfaceWidth, surfaceHeight, &imageSize))
					argbSurface = FALSE;
				else
				{
					ZeroMemory(argbBits, imageSize);
					BeginArgbTextRender(argbBits, surfaceWidth, surfaceHeight, surfaceWidth * 4);
					if (!g_argbTextSurface.active)
						argbSurface = FALSE;
				}
			}
			if (!argbSurface && IsWin11ArgbTaskBar())
			{
				// A transient DIB allocation/initialization failure must not switch a
				// composition popup to color-key mode. That permanently invalidates
				// the next UpdateLayeredWindow call and can leave a black rectangle.
				// Keep the last submitted ARGB frame until the next successful pass.
				preserveExistingArgbSurface = TRUE;
			}
			//		if (TraySave.cMonitorColor[0] != 0)
			if (!argbSurface)
			{
				HBRUSH hb = NULL;
				// Win11 composition popups must ignore the saved legacy background
				// color.  Paint the same reserved key used by the layered window so
				// the monitor surface stays transparent across themes.
				if (hWin11UI != NULL && !TraySave.bMonitorFloat)
				{
					const COLORREF transparentKey = RGB(0, 0, 1);
					oPixelColor = transparentKey;
					hb = CreateSolidBrush(transparentKey);
				}
				else if (TraySave.cMonitorColor[0] != RGB(0, 0, 1)&& TraySave.cMonitorColor[0] != RGB(0, 0, 2))
					hb = CreateSolidBrush(TraySave.cMonitorColor[0]);
				else
				{

					/*
									if(bThemeMode&&!TraySave.bMonitorFloat&&rovi.dwBuildNumber>22000)
										hb=CreateSolidBrush(RGB(222,222,223));
									else
					*/
					if (hWin11UI != NULL && !TraySave.bMonitorFloat)
					{
						// XAML/composition taskbars do not provide a stable GDI pixel
						// to sample.  Use the reserved transparent key only as the
						// temporary fallback bitmap color; the ARGB path remains the
						// authoritative submitted surface.
						const COLORREF transparentKey = RGB(0, 0, 1);
						if (oPixelColor != transparentKey)
						{
							oPixelColor = transparentKey;
						}
						hb = CreateSolidBrush(transparentKey);
					}
					else if ((rovi.dwBuildNumber > 25000||!TraySave.bTrayStyle)&&!TraySave.bMonitorFloat)
					{
						COLORREF cPixel = GetWindowPixel(hTray);
						if (cPixel != oPixelColor)
						{
							oPixelColor = cPixel;
							ApplyTaskBarColorKey(cPixel);
						}
						hb = CreateSolidBrush(oPixelColor);
					}
					else
						hb = CreateSolidBrush(RGB(0, 0, 1));
				}
				if (hb)
				{
					FillRect(mdc, &rc, hb);
					DeleteObject(hb);
				}
			}
			if (argbSurface)
				SetBkMode(mdc, TRANSPARENT);
			//		if (bErasebkgnd)
			{
//				InflateRect(&rc, -1, -1);
				if(VTray)
					InflateRect(&rc, -wSpace/2,0);
				HFONT oldFont = NULL;
				if (hFont)
					oldFont = (HFONT)SelectObject(mdc, hFont);
				WCHAR sz[16];
				SetBkMode(mdc, TRANSPARENT);
				COLORREF rgb;
				if (TraySave.bMonitorTraffic)
				{
					RECT crc = rc;
					if (VTray)
					{
						crc.bottom = wHeight;
						if (TraySave.bMonitorTrafficUpDown)
							DrawTraffic(mdc, &crc, TrayData->s_out_byte, FALSE);
						else
							DrawTraffic(mdc, &crc, TrayData->s_in_byte, TRUE);
						OffsetRect(&crc, 0, wHeight);
						if (TraySave.bMonitorTrafficUpDown)
							DrawTraffic(mdc, &crc, TrayData->s_in_byte, TRUE);
						else
							DrawTraffic(mdc, &crc, TrayData->s_out_byte, FALSE);
					}
					else
					{
						crc.right = crc.left + wTraffic;
						crc.bottom /= 2;
						InflateRect(&crc, -wSpace / 2, 0);
						if (TraySave.bMonitorTrafficUpDown)
							DrawTraffic(mdc, &crc, TrayData->s_out_byte, FALSE);
						else
							DrawTraffic(mdc, &crc, TrayData->s_in_byte, TRUE);
						OffsetRect(&crc, 0, crc.bottom);
						if (TraySave.bMonitorTrafficUpDown)
							DrawTraffic(mdc, &crc, TrayData->s_in_byte, TRUE);
						else
							DrawTraffic(mdc, &crc, TrayData->s_out_byte, FALSE);
					}
				}
				if (TraySave.bMonitorUsage)
				{
					if (iCPU <= TraySave.dNumValues[4])
						rgb = TraySave.cMonitorColor[4];
					else if (iCPU <= TraySave.dNumValues[5])
						rgb = TraySave.cMonitorColor[5];
					else
						rgb = TraySave.cMonitorColor[6];
					SetTextColor(mdc, rgb);
					/*
								if(bRing0)
									swprintf_s(sz, 16, L"%.2d%%", iCPU);
								else
					*/
					if (TraySave.iMonitorSimple == 1)
						wsprintf(sz, L"%.2d%%", iCPU);
					else if (TraySave.iMonitorSimple == 2)
						wsprintf(sz, L"%.2d", iCPU);
					else
						wsprintf(sz, L"%.2d%s",  iCPU, TraySave.szUsageCPUUnit);

					int sLen = lstrlen(sz);
					RECT crc = rc;
					if (VTray)
					{
						if (TraySave.bMonitorTraffic)
							crc.top = wHeight * 2;
						crc.bottom = crc.top + wHeight;
						
					}
					else
					{
						crc.left = crc.left + wTraffic;
						crc.right = crc.left + wUsage;
						crc.bottom /= 2;
						InflateRect(&crc, -(wSpace / 2), 0);
					}
					if (TraySave.iMonitorSimple == 0)
						DrawShadowText(mdc, TraySave.szUsageCPU, lstrlen(TraySave.szUsageCPU), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
					DrawShadowText(mdc, sz, sLen, &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
					/*
								if(bRing0)
									swprintf_s(sz, 16, L"%.2d%%", MemoryStatusEx.dwMemoryLoad);
								else
					*/
					if (TraySave.iMonitorSimple == 1)
						wsprintf(sz, L"%.2d%%", MemoryStatusEx.dwMemoryLoad);
					else if (TraySave.iMonitorSimple == 2)
						wsprintf(sz, L"%.2d", MemoryStatusEx.dwMemoryLoad);
					else
						wsprintf(sz, L"%.2d%s", MemoryStatusEx.dwMemoryLoad, TraySave.szUsageMEMUnit);
					sLen = lstrlen(sz);
					if (MemoryStatusEx.dwMemoryLoad <= TraySave.dNumValues[6])
						rgb = TraySave.cMonitorColor[4];
					else if (MemoryStatusEx.dwMemoryLoad <= TraySave.dNumValues[7])
						rgb = TraySave.cMonitorColor[5];
					else
						rgb = TraySave.cMonitorColor[6];
					SetTextColor(mdc, rgb);
					if (VTray)
						OffsetRect(&crc, 0, wHeight);						
					else
						OffsetRect(&crc, 0, crc.bottom);
					if (TraySave.iMonitorSimple == 0)
						DrawShadowText(mdc, TraySave.szUsageMEM, lstrlen(TraySave.szUsageMEM), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
					DrawShadowText(mdc, sz, (int)sLen, &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
				}
				if (TraySave.bMonitorTemperature)
				{
					const BOOL displayDiskActivity = hATIDLL == NULL && hNVDLL == NULL &&
						TraySave.bMonitorDisk && !hOHMA && !HasAcpiTemperaturePath();
					const DWORD secondaryDisplayValue = GetSecondaryMonitorDisplayValue(TrayData, displayDiskActivity);
					const int lowerThresholdIndex = displayDiskActivity ? 6 : 2;
					const int upperThresholdIndex = displayDiskActivity ? 7 : 3;
					RECT crc = rc;
					if (VTray)
					{
						if (TraySave.bMonitorTraffic)
							crc.top = wHeight * 2;
						if (TraySave.bMonitorUsage)
							crc.top += wHeight * 2;
						crc.bottom = crc.top + wHeight;
					}
					else
					{
						crc.left += wTraffic + wUsage;
						crc.right = crc.left + wTemperature;
						crc.bottom /= 2;
						InflateRect(&crc, -(wSpace / 2), 0);
					}
					if (bRing0)
					{
						if (TrayData->iTemperature1 == 0)
							rgb = TraySave.cMonitorColor[2];
						else if (TrayData->iTemperature1 <= TraySave.dNumValues[2])
							rgb = TraySave.cMonitorColor[4];
						else if (TrayData->iTemperature1 <= TraySave.dNumValues[3])
							rgb = TraySave.cMonitorColor[5];
						else
							rgb = TraySave.cMonitorColor[6];
						SetTextColor(mdc, rgb);
						if (TrayData->iTemperature1 == 0)
						{
							if (TraySave.iMonitorSimple == 1)
								lstrcpyW(sz, L"--℃");
							else if (TraySave.iMonitorSimple == 2)
								lstrcpyW(sz, L"--");
							else
							{
								DrawShadowText(mdc, TraySave.szTemperatureCPU, lstrlen(TraySave.szTemperatureCPU), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
								wsprintf(sz, L"--%s", TraySave.szTemperatureCPUUnit);
							}
						}
						else if (TraySave.iMonitorSimple == 1)
							wsprintf(sz, L"%.2d℃", TrayData->iTemperature1);
						else if (TraySave.iMonitorSimple == 2)
							wsprintf(sz, L"%.2d", TrayData->iTemperature1);
						else
						{
							DrawShadowText(mdc, TraySave.szTemperatureCPU, lstrlen(TraySave.szTemperatureCPU), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
							wsprintf(sz, L"%.2d%s", TrayData->iTemperature1, TraySave.szTemperatureCPUUnit);
						}
						DrawShadowText(mdc, sz, lstrlen(sz), &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
					}
					if (bRing0)
					{
						if (VTray)
							OffsetRect(&crc, 0, wHeight);
						else
							OffsetRect(&crc, 0, crc.bottom);
					}
					else
					{
						if (VTray)
						{
							//						crc.bottom += wHeight;
						}
						else
							crc.bottom += (crc.bottom - crc.top);
					}
					if (secondaryDisplayValue <= TraySave.dNumValues[lowerThresholdIndex])
						rgb = TraySave.cMonitorColor[4];
					else if (secondaryDisplayValue <= TraySave.dNumValues[upperThresholdIndex])
						rgb = TraySave.cMonitorColor[5];
					else
						rgb = TraySave.cMonitorColor[6];
					SetTextColor(mdc, rgb);
					if (displayDiskActivity)
					{
						if (TraySave.iMonitorSimple == 0)
						{
							DrawShadowText(mdc, TraySave.szDiskName, lstrlen(TraySave.szDiskName), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
							wsprintf(sz, L"%.2d%s" , secondaryDisplayValue, TraySave.szUsageMEMUnit);
						}
						else if (TraySave.iMonitorSimple == 1)
							wsprintf(sz, L"%.2d%%", secondaryDisplayValue);
						else
							wsprintf(sz, L"%.2d", secondaryDisplayValue);
					}
					else
					{
						if (TraySave.iMonitorSimple == 0)
						{
							DrawShadowText(mdc, TraySave.szTemperatureGPU, lstrlen(TraySave.szTemperatureGPU), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
							// A zero GPU value means that the active driver exposed no
							// temperature sensor.  Do not render it as 00℃, which looks
							// like a real measurement; use an explicit unavailable marker.
							if (secondaryDisplayValue == 0)
								wsprintf(sz, L"--");
							else
								wsprintf(sz, L"%.2d%s", secondaryDisplayValue, TraySave.szTemperatureGPUUnit);
						}
						else if (TraySave.iMonitorSimple == 1)
						{
							if (secondaryDisplayValue == 0)
								wsprintf(sz, L"--");
							else
								wsprintf(sz, L"%.2d℃", secondaryDisplayValue);
						}
						else
						{
							if (secondaryDisplayValue == 0)
								wsprintf(sz, L"--");
							else
								wsprintf(sz, L"%.2d", secondaryDisplayValue);
						}
					}
					DrawShadowText(mdc, sz, lstrlen(sz), &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);

				}
				if (TraySave.bMonitorDisk)
				{
					RECT crc = rc;
					if (VTray)
					{
						if (TraySave.bMonitorTraffic)
							crc.top = wHeight * 2;
						if (TraySave.bMonitorTemperature)
						{
							crc.top += wHeight;
							if (bRing0)
								crc.top += wHeight;
						}
						if (TraySave.bMonitorUsage)
							crc.top += wHeight * 2;
						crc.bottom = crc.top + wHeight;
						if (hOHMA && TraySave.bMonitorTemperature)
						{
							if (TrayData->iHddTemperature <= TraySave.dNumValues[2])
								rgb = TraySave.cMonitorColor[4];
							else if (TrayData->iHddTemperature <= TraySave.dNumValues[3])
								rgb = TraySave.cMonitorColor[5];
							else
								rgb = TraySave.cMonitorColor[6];
							SetTextColor(mdc, rgb);
							if (TraySave.iMonitorSimple == 0)
							{
								DrawShadowText(mdc, TraySave.szDiskName, lstrlen(TraySave.szDiskName), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
								wsprintf(sz, L"%.2d%s", TrayData->iHddTemperature, TraySave.szTemperatureCPUUnit);
							}
							else if (TraySave.iMonitorSimple == 1)
								wsprintf(sz, L"%.2d℃", TrayData->iHddTemperature);
							else
								wsprintf(sz, L"%.2d", TrayData->iHddTemperature);
							DrawShadowText(mdc, sz, lstrlen(sz), &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
							OffsetRect(&crc, 0, wHeight);
							if (TrayData->disktime <= TraySave.dNumValues[6])
								rgb = TraySave.cMonitorColor[4];
							else if (TrayData->disktime <= TraySave.dNumValues[7])
								rgb = TraySave.cMonitorColor[5];
							else
								rgb = TraySave.cMonitorColor[6];
							SetTextColor(mdc, rgb);
							if (TraySave.iMonitorSimple == 0)
							{
								DrawShadowText(mdc, TraySave.szDiskName, lstrlen(TraySave.szDiskName), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
								wsprintf(sz, L"%.2d%s", TrayData->disktime, TraySave.szUsageMEMUnit);
							}
							else if (TraySave.iMonitorSimple == 1)
								wsprintf(sz, L"%.2d%%", TrayData->disktime);
							else
								wsprintf(sz, L"%.2d", TrayData->disktime);
							DrawShadowText(mdc, sz, lstrlen(sz), &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
							OffsetRect(&crc, 0, wHeight);
						}
						if (TraySave.bMonitorTrafficUpDown)
							DrawDisk(mdc, &crc, TrayData->diskreadbyte, FALSE);
						else
							DrawDisk(mdc, &crc, TrayData->diskwritebyte, TRUE);
						OffsetRect(&crc, 0, wHeight);
						if (TraySave.bMonitorTrafficUpDown)
							DrawDisk(mdc, &crc, TrayData->diskwritebyte, TRUE);
						else
							DrawDisk(mdc, &crc, TrayData->diskreadbyte, FALSE);
					}
					else
					{
						crc.left = crc.left + wTraffic + wTemperature + wUsage;
						crc.right = crc.left + wDisk;
						crc.bottom /= 2;
						if (hOHMA&&TraySave.bMonitorTemperature)
						{
							crc.right -= (wDisk-wTemperature);
							InflateRect(&crc, -(wSpace / 2), 0);
							if (TrayData->iHddTemperature <= TraySave.dNumValues[2])
								rgb = TraySave.cMonitorColor[4];
							else if (TrayData->iHddTemperature <= TraySave.dNumValues[3])
								rgb = TraySave.cMonitorColor[5];
							else
								rgb = TraySave.cMonitorColor[6];
							SetTextColor(mdc, rgb);
							if (TraySave.iMonitorSimple == 0)
							{
								DrawShadowText(mdc, TraySave.szDiskName, lstrlen(TraySave.szDiskName), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
								wsprintf(sz, L"%.2d%s", TrayData->iHddTemperature, TraySave.szTemperatureCPUUnit);
							}
							else if (TraySave.iMonitorSimple == 1)
								wsprintf(sz, L"%.2d℃", TrayData->iHddTemperature);
							else
								wsprintf(sz, L"%.2d", TrayData->iHddTemperature);
							DrawShadowText(mdc, sz, lstrlen(sz), &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
							OffsetRect(&crc, 0, crc.bottom);
							if (TrayData->disktime <= TraySave.dNumValues[6])
								rgb = TraySave.cMonitorColor[4];
							else if (TrayData->disktime <= TraySave.dNumValues[7])
								rgb = TraySave.cMonitorColor[5];
							else
								rgb = TraySave.cMonitorColor[6];
							SetTextColor(mdc, rgb);
							if (TraySave.iMonitorSimple == 0)
							{
								DrawShadowText(mdc, TraySave.szDiskName, lstrlen(TraySave.szDiskName), &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
								wsprintf(sz, L"%.2d%s", TrayData->disktime, TraySave.szUsageMEMUnit);
							}
							else if (TraySave.iMonitorSimple == 1)
								wsprintf(sz, L"%.2d%%", TrayData->disktime);
							else
								wsprintf(sz, L"%.2d", TrayData->disktime);
							DrawShadowText(mdc, sz, lstrlen(sz), &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
							OffsetRect(&crc, wTemperature, -(crc.bottom - crc.top));
							crc.right = crc.left + (wDisk - wTemperature)-wSpace;
						}
						else
							InflateRect(&crc, -(wSpace / 2), 0);
						if (TraySave.bMonitorTrafficUpDown)
							DrawDisk(mdc, &crc, TrayData->diskreadbyte, FALSE);
						else
							DrawDisk(mdc, &crc, TrayData->diskwritebyte, TRUE);
						OffsetRect(&crc, 0, crc.bottom);
						if (TraySave.bMonitorTrafficUpDown)
							DrawDisk(mdc, &crc, TrayData->diskwritebyte, TRUE);
						else
							DrawDisk(mdc, &crc, TrayData->diskreadbyte, FALSE);
					}
				}
				if (TraySave.bMonitorTime)
				{
					SetTextColor(mdc, TraySave.cMonitorColor[1]);
					SYSTEMTIME systm;
					GetLocalTime(&systm);
					RECT crc = rc;
					TCHAR szWeek[7][2] = { L"日",L"一",L"二",L"三",L"四",L"五",L"六" };
					wsprintf(sz, L"%.2d/%.2d'%s", systm.wMonth, systm.wDay, szWeek[systm.wDayOfWeek]);
					int sLen = lstrlen(sz);
					if (VTray)
					{
						if (TraySave.bMonitorTraffic)
							crc.top = wHeight * 2;
						if (TraySave.bMonitorTemperature)
						{
							crc.top += wHeight;
							if (bRing0)
								crc.top += wHeight;
						}
						if (TraySave.bMonitorUsage)
							crc.top += wHeight * 2;
						if (TraySave.bMonitorDisk)
						{
							if(hOHMA && TraySave.bMonitorTemperature)
								crc.top += wHeight * 2;
							crc.top += wHeight * 2;
						}
						crc.bottom = crc.top + wHeight;
					}
					else
					{
						crc.left = crc.left + wTraffic + wTemperature + wUsage + wDisk;
						crc.right = crc.left + wTime;
						crc.bottom /= 2;
						InflateRect(&crc, -(wSpace / 2), 0);
					}
					if (VTray)
					{
						if(TraySave.iMonitorSimple == 0)
							DrawShadowText(mdc, L"D", 1, &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
						DrawShadowText(mdc, sz, sLen, &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
					}
					else
						DrawShadowText(mdc, sz, sLen, &crc, DT_CENTER | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
					wsprintf(sz, L"%.2d:%.2d:%.2d", systm.wHour, systm.wMinute, systm.wSecond);
					sLen = lstrlen(sz);
					if (VTray)
						OffsetRect(&crc, 0, wHeight);
					else
						OffsetRect(&crc, 0, crc.bottom);
					if (VTray)
					{
						if(TraySave.iMonitorSimple == 0)
							DrawShadowText(mdc, L"T", 1, &crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
						DrawShadowText(mdc, sz, (int)sLen, &crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
					}
				else
					DrawShadowText(mdc, sz, sLen, &crc, DT_CENTER | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
				}
				if (TraySave.bMonitorPrice)
				{
					RECT crc = rc;
					if (VTray)
					{
						if (TraySave.bMonitorTraffic)
							crc.top = wHeight * 2;
						if (TraySave.bMonitorTemperature)
						{
							crc.top += wHeight;
							if (bRing0)
								crc.top += wHeight;
						}
						if (TraySave.bMonitorUsage)
							crc.top += wHeight * 2;
						if (TraySave.bMonitorDisk)
						{
							if (hOHMA && TraySave.bMonitorTemperature)
								crc.top += wHeight * 2;
							crc.top += wHeight * 2;
						}
						if(TraySave.bMonitorTime)
							crc.top += wHeight * 2;
						crc.bottom = crc.top + wHeight;
					}
					else
					{
						crc.left = crc.left + wTraffic + wTemperature + wUsage + wDisk + wTime;
						crc.right = crc.left + wPrice;						
						crc.bottom /= 2;
						if (TraySave.bTwoFour)
						{
							crc.right -= wPrice / 2;
						}
						InflateRect(&crc, -(wSpace / 2), 0);
					}
					DrawPrice(mdc, &crc, TrayData->fLastPrice1, TrayData->fOpenPrice1, TrayData->szLastPrice1, TrayData->iPriceUpDown[0]);
					if (VTray)
						OffsetRect(&crc, 0, wHeight);
					else
						OffsetRect(&crc, 0, crc.bottom);
					DrawPrice(mdc, &crc, TrayData->fLastPrice2, TrayData->fOpenPrice2, TrayData->szLastPrice2, TrayData->iPriceUpDown[1]);
					if (TraySave.bTwoFour)
					{
						if (VTray)
							OffsetRect(&crc, 0, wHeight);
						else
							OffsetRect(&crc, wPrice/2, -(crc.bottom-crc.top));
						DrawPrice(mdc, &crc, TrayData->fLastPrice3, TrayData->fOpenPrice3, TrayData->szLastPrice3, TrayData->iPriceUpDown[2]);
						if (VTray)
							OffsetRect(&crc, 0, wHeight);
						else
							OffsetRect(&crc, 0, crc.bottom);
						DrawPrice(mdc, &crc, TrayData->fLastPrice4, TrayData->fOpenPrice4, TrayData->szLastPrice4, TrayData->iPriceUpDown[3]);
					}
				}
				if (oldFont && oldFont != (HFONT)HGDI_ERROR)
					SelectObject(mdc, oldFont);
			}
			//		GetClientRect(hDlg, &rc);
			if (VTray)
				InflateRect(&rc, wSpace / 2, 0);
			if(TraySave.bMonitorFuse)/////////////////背景融合
			{
				BYTE* lpvBits = NULL;

				BITMAPINFO binfo;
				memset(&binfo, 0, sizeof(BITMAPINFO));
				binfo.bmiHeader.biBitCount = 32;     //每个像素多少位，也可直接写24(RGB)或者32(RGBA)
				binfo.bmiHeader.biCompression = 0;
				binfo.bmiHeader.biHeight = rc.bottom - rc.top;
				binfo.bmiHeader.biPlanes = 1;
				DWORD imageSize = 0;
				if (ComputeDibImageSize(rc.right - rc.left, rc.bottom - rc.top, &imageSize))
					binfo.bmiHeader.biSizeImage = imageSize;
				binfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
				binfo.bmiHeader.biWidth = rc.right - rc.left;
				if (binfo.bmiHeader.biSizeImage != 0)
					lpvBits = (BYTE*)HeapAlloc(GetProcessHeap(), 0, binfo.bmiHeader.biSizeImage);
				//		GetDIBits(mdc, hMemBmp, 0, rc.bottom - rc.top, lpvBits, &bmpInfo, DIB_RGB_COLORS);
				if (lpvBits && binfo.bmiHeader.biSizeImage >= 4)
				{
					if (GetDIBits(mdc, hMemBmp, 0, rc.bottom - rc.top, lpvBits, &binfo, DIB_RGB_COLORS) != 0)
					{
						for (DWORD i = 0; i + 4 <= binfo.bmiHeader.biSizeImage; i += 4)
						{
							if (lpvBits[i] > 3 || lpvBits[i + 1] > 3 || lpvBits[i + 2] > 3)
							{
								if (TraySave.bMonitorFuse)
									lpvBits[i + 3] = 0x80;
								else if (TraySave.bMonitorFloat)
									lpvBits[i + 3] = 0xff;
							}
						}
						SetDIBits(mdc, hMemBmp, 0, rc.bottom - rc.top, lpvBits, &binfo, DIB_RGB_COLORS);
					}
				}
			if (lpvBits)
				HeapFree(GetProcessHeap(), 0, lpvBits);
		}
		if (argbSurface)
		{
			RECT windowRect{};
			GetWindowRect(hDlg, &windowRect);
			POINT dstPoint{ windowRect.left, windowRect.top };
			POINT srcPoint{ 0, 0 };
			SIZE surfaceSize{ surfaceWidth, surfaceHeight };
			BLENDFUNCTION blend{};
			blend.BlendOp = AC_SRC_OVER;
			blend.SourceConstantAlpha = 255;
			blend.AlphaFormat = AC_SRC_ALPHA;
			DWORD alphaPixels = 0;
			DWORD colorPixels = 0;
			DWORD imageSize = 0;
			if (argbBits && ComputeDibImageSize(surfaceWidth, surfaceHeight, &imageSize))
			{
				// GDI may batch DrawText operations even for a DIB section. Flush
				// before reading the shared pixel buffer and submitting it to DWM.
				GdiFlush();
				for (DWORD offset = 0; offset + 3 < imageSize; offset += 4)
				{
					if (argbBits[offset + 3] != 0)
						++alphaPixels;
					if (argbBits[offset] != 0 || argbBits[offset + 1] != 0 || argbBits[offset + 2] != 0)
						++colorPixels;
				}
			}
			SetLastError(ERROR_SUCCESS);
			BOOL updateResult = UpdateLayeredWindow(hDlg, NULL, &dstPoint, &surfaceSize, mdc, &srcPoint, 0, &blend, ULW_ALPHA);
			DWORD updateError = updateResult ? ERROR_SUCCESS : GetLastError();
			if (!updateResult && updateError == ERROR_INVALID_PARAMETER)
			{
				// A transient legacy-taskbar detection can call
				// SetLayeredWindowAttributes on this HWND.  Windows then rejects
				// UpdateLayeredWindow until the layered bit is reset.  Recover the
				// surface in place and retry the same frame.
				ResetTaskBarLayeredSurfaceForArgb(TRUE);
				SetLastError(ERROR_SUCCESS);
				updateResult = UpdateLayeredWindow(hDlg, NULL, &dstPoint, &surfaceSize, mdc, &srcPoint, 0, &blend, ULW_ALPHA);
				updateError = updateResult ? ERROR_SUCCESS : GetLastError();
			}
			static LONG updateLogCount = 0;
			LONG currentUpdateLog = InterlockedIncrement(&updateLogCount);
			if (!updateResult || currentUpdateLog <= 12 || (currentUpdateLog % 60) == 0)
				TraySRuntimeLogFormat(L"TaskBar ARGB hwnd=%p size=%dx%d alpha=%lu color=%lu update=%d err=%lu visible=%d",
					hDlg, surfaceWidth, surfaceHeight, alphaPixels, colorPixels, updateResult, updateError,
					IsWindowVisible(hDlg));
			EndArgbTextRender();
		}
		else if (!preserveExistingArgbSurface)
			BitBlt(hdc, 0, 0, rc.right - rc.left, rc.bottom - rc.top, mdc, 0, 0, SRCCOPY);
		if (oldBmp && oldBmp != (HBITMAP)HGDI_ERROR)
			SelectObject(mdc, oldBmp);
		DeleteObject(hMemBmp);
		DeleteDC(mdc);
		//		EndPaint(hDlg, &ps);
		}
		return TRUE;
	}
	break;
	}
	return FALSE;
}
void DrawPrice(HDC mdc,LPRECT crc,float fLast,float fOpen,WCHAR *szLast,int iPriceUpDown)
{
	if (!mdc || !crc)
		return;
	WCHAR sz[64];
	if (!std::isfinite(fLast) || fLast < 0.0f)
		fLast = 0.0f;
	if (!std::isfinite(fOpen) || fOpen <= 0.0f)
		fOpen = 0.0f;
	float f = fOpen > 0.0f ? (fLast / fOpen) - 1.0f : 0.0f;
	if (!std::isfinite(f))
		f = 0.0f;
	// Keep the integer formatting below within a defined range even when an
	// exchange returns a transiently corrupted price.
	if (f > 1000.0f)
		f = 1000.0f;
	else if (f < -1.0f)
		f = -1.0f;
	int pf = 0;
	if (f < 0)
		SetTextColor(mdc, TraySave.cPriceColor[0]);
	else
		SetTextColor(mdc, TraySave.cPriceColor[1]);
	if (f >= 10)
	{
		pf = (int)(f * 100);
		wsprintf(sz, L"%2d%%", pf);
	}
	else if (f < 0)
	{
		f = -f;
	}
	if (f >= 1)
	{
		pf = (int)(f * 100);
		wsprintf(sz, L"%2d%%", pf);
	}
	else if (f >= 0.1)
	{
		pf = (int)(f * 1000);
		wsprintf(sz, L"%2d.%.1d%%", pf / 10, pf % 10);
	}
	else
	{
		if (fLast == 0)
			pf = 10000;
		else
			pf = (int)(f * 10000);
		wsprintf(sz, L"%2d.%.2d%%", pf / 100, pf % 100);
	}
	int sLen = lstrlen(sz);
	DrawShadowText(mdc, sz, sLen, crc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);
	if (iPriceUpDown != 0)
	{
		if (iPriceUpDown == MB_ICONHAND)
			SetTextColor(mdc, TraySave.cPriceColor[3]);
		else
			SetTextColor(mdc, TraySave.cPriceColor[2]);
	}
	if (szLast)
		DrawShadowText(mdc, szLast, lstrlen(szLast), crc, DT_LEFT | DT_VCENTER | DT_SINGLELINE, bColor, bShadow);

}
INT_PTR CALLBACK MainProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)//主窗口过程
{
	UNREFERENCED_PARAMETER(lParam);
	switch (message)
	{
	case MSG_APPBAR_MSGID:
		if (wParam == ABN_FULLSCREENAPP)
		{
			BOOL appBarFullscreen = lParam != FALSE;
			HWND foreground = GetForegroundWindow();
			HWND foregroundRoot = IsWindow(foreground) ?
				GetAncestor(foreground, GA_ROOTOWNER) : NULL;
			HMONITOR foregroundMonitor = IsWindow(foreground) ?
				MonitorFromWindow(foreground, MONITOR_DEFAULTTONEAREST) : NULL;
			HMONITOR monitorOverlay = GetMonitorOverlayDisplay();
			// AppBar fullscreen state is process-global. Apply it only to the
			// monitor that owns this overlay; the geometry detector independently
			// handles borderless fullscreen on this same display.
			bFullScreen = appBarFullscreen && foregroundRoot && foregroundMonitor &&
				(!monitorOverlay || foregroundMonitor == monitorOverlay);
			if (bFullScreen)
			{
				g_appBarFullscreenRoot = foregroundRoot;
				g_appBarFullscreenMonitor = foregroundMonitor;
			}
			else
			{
				g_appBarFullscreenRoot = NULL;
				g_appBarFullscreenMonitor = NULL;
			}
			if (bFullScreen && !TraySave.bMonitorTopmost)
			{
				// Remember the window even if focus moves before the positioning timer.
				g_borderlessFullscreenWindow = FindBorderlessFullscreenWindow();
				// Hide immediately when topmost is disabled. AdjustWindowPos() also
				// has an early return so its timer cannot recreate the overlay while
				// the fullscreen state is active.
				if (IsWindow(hTaskBar))
					ShowWindow(hTaskBar, SW_HIDE);
				if (IsWindow(hTime))
					ShowWindow(hTime, SW_HIDE);
				if (IsWindow(hTaskTips))
					ShowWindow(hTaskTips, SW_HIDE);
				if (IsWindow(hPrice))
					ShowWindow(hPrice, SW_HIDE);
			}
			else
				AdjustWindowPos();
		}
		break;
	case WM_INITDIALOG:
		TraySRuntimeLog(L"MainProc WM_INITDIALOG");
		SetTimer(hDlg, 88, 8888,NULL);
		return (INT_PTR)TRUE;
		/*
			case WM_ENDSESSION:
				if (lParam == ENDSESSION_LOGOFF)
				{
					DestroyWindow(hTray);
					RunProcess(NULL);
					return TRUE;
				}
				break;
		*/
	case WM_TRAYS:
		TraySRuntimeLog(L"WM_TRAYS received");
		OpenSetting();
		break;
	case WM_APP_TRAYS_PAWNIO_SETUP:
	{
		// The worker posts its result just before returning. Wait only for that
		// final return so its thread/event handles are released on this UI thread.
		if (g_pawnIoSetupThread) WaitForSingleObject(g_pawnIoSetupThread, 200);
		ReapPawnIoSetupWorker();
		DWORD result = static_cast<DWORD>(wParam);
		if (result == ERROR_SUCCESS || result == ERROR_SUCCESS_REBOOT_REQUIRED)
		{
			LoadTemperatureDLL();
			(void)StartCpuSensorBrokerTaskIfInstalled();
			if (TraySave.bMonitorTemperature && !bRing0)
			{
				bRing0 = TRUE;
				SetWH();
				AdjustWindowPos();
			}
			if (result == ERROR_SUCCESS_REBOOT_REQUIRED)
				MessageBoxW(hDlg, L"CPU 温度组件已安装。官方驱动安装器要求重新启动 Windows 后生效，请在方便时重启。",
					L"TrayS CPU 温度", MB_OK | MB_ICONINFORMATION);
		}
		else if (result != ERROR_CANCELLED)
		{
			WCHAR message[600] = {}, detail[256] = {};
			FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
				NULL, result, 0, detail, ARRAYSIZE(detail), NULL);
			LPCWSTR guidance = result == ERROR_BAD_LENGTH || result >= 0x80000000UL ?
				L"官方安装包校验未通过，已拒绝执行。" :
				L"驱动下载或安装未能完成，请检查网络及管理员授权。";
			swprintf_s(message, ARRAYSIZE(message),
				L"%ls\n\n错误：0x%08lX %ls\n\n可在设置中点击“下载安装”重试。", guidance, result, detail);
			MessageBoxW(hDlg, message, L"TrayS CPU 温度", MB_OK | MB_ICONWARNING);
		}
		if (IsWindow(hSetting)) UpdateCpuTemperatureStatus(hSetting);
	}
	break;
	case WM_APP_TRAYS_UPDATE:
	{
		TRAYS_UPDATE_MESSAGE* update = (TRAYS_UPDATE_MESSAGE*)lParam;
		if (IsWindow(hSetting))
		{
			EnableWindow(GetDlgItem(hSetting, IDC_BUTTON_CHECK_UPDATE), TRUE);
			SetDlgItemTextW(hSetting, IDC_BUTTON_CHECK_UPDATE, L"检查更新");
		}
		if (!update)
			break;
		if (g_autoUpdateEnabled)
		{
			KillTimer(hDlg, TRAYS_UPDATE_PERIOD_TIMER);
			SetTimer(hDlg, TRAYS_UPDATE_PERIOD_TIMER, 6 * 60 * 60 * 1000, NULL);
		}
		if (update->event == TRAYS_UPDATE_EVENT_NO_UPDATE)
		{
			if (!update->info.automatic)
				MessageBoxW(hDlg, L"当前已经是最新版本。", L"TrayS 更新", MB_OK | MB_ICONINFORMATION);
			FreeTraySUpdateMessage(update, TRUE);
		}
		else if (update->event == TRAYS_UPDATE_EVENT_ERROR)
		{
			if (!update->info.automatic)
				MessageBoxW(hDlg, update->error[0] ? update->error : L"检查更新失败。", L"TrayS 更新", MB_OK | MB_ICONWARNING);
			FreeTraySUpdateMessage(update, TRUE);
		}
		else if (update->event == TRAYS_UPDATE_EVENT_READY)
		{
			WCHAR prompt[512] = {};
			wsprintfW(prompt, L"发现 TrayS %s（当前版本为 %s）。\n\n更新包已经下载并通过 SHA-256 校验。现在关闭并重启 TrayS 完成更新吗？",
				update->info.version, TRAYS_VERSION_STRING);
			int answer = MessageBoxW(hDlg, prompt, L"TrayS 更新", MB_YESNO | MB_ICONINFORMATION);
			if (answer == IDYES)
			{
				WCHAR targetPath[32768] = {};
				DWORD length = GetModuleFileNameW(NULL, targetPath, ARRAYSIZE(targetPath));
				if (length != 0 && length < ARRAYSIZE(targetPath) &&
					LaunchTraySUpdateApplier(&update->info, GetCurrentProcessId(), targetPath))
				{
					FreeTraySUpdateMessage(update, FALSE);
					if (TrayData)
						TrayData->bExit = TRUE;
					bRealClose = TRUE;
					SendMessage(hDlg, WM_CLOSE, 0, 0);
					return TRUE;
				}
				MessageBoxW(hDlg, L"无法启动更新程序，旧版本仍在运行。", L"TrayS 更新", MB_OK | MB_ICONWARNING);
			}
			FreeTraySUpdateMessage(update, TRUE);
		}
		else
			FreeTraySUpdateMessage(update, TRUE);
	}
	break;
	case WM_DISPLAYCHANGE:
	case WM_DEVICECHANGE:
		// The monitor/primary-display topology may have changed while Explorer
		// retained or rebuilt its taskbar tree. Device notifications cover display
		// arrival/removal paths that do not emit a separate geometry notification.
		// Rebind its HWNDs and immediately recompute the overlay's position and
		// visibility.
		if (!RefreshMonitorLayout(TRUE, 0))
			SetTimer(hDlg, 3001, 1000, NULL);
		else
			KillTimer(hDlg, 3001);
		return TRUE;
	case WM_DPICHANGED:
	{
		const UINT dpi = LOWORD(wParam);
		if (dpi != 0)
			iDPI = static_cast<int>(dpi);
		// Keep the existing overlay HWND alive. Destroying it here left the
		// monitor absent until a later timer tick and blocked the message loop
		// for one second on every mixed-DPI display transition.
		RefreshMonitorLayout(FALSE, dpi);
/*
		bRealClose = TRUE;
		bResetRun = TRUE;
		PostQuitMessage(0);
*/
	}
	return TRUE;
	case WM_CLOSE:
	{
		KillTimer(hDlg, 6);
		KillTimer(hDlg, 3);
		KillTimer(hDlg, 3001);
		KillTimer(hDlg, TRAYS_UPDATE_START_TIMER);
		KillTimer(hDlg, TRAYS_UPDATE_PERIOD_TIMER);
		SendMessage(hReBarWnd, WM_SETREDRAW, TRUE, 0);
		HWND hSecondaryTray;
		hSecondaryTray = FindWindow(szSecondaryTray, NULL);
		while (hSecondaryTray)
		{
			HWND hSReBarWnd = FindDescendantByClass(hSecondaryTray, L"WorkerW");
			if (hSReBarWnd)
			{
				SendMessage(hSReBarWnd, WM_SETREDRAW, TRUE, 0);
				ShowWindow(hSReBarWnd, SW_SHOWNOACTIVATE);
			}
			hSecondaryTray = FindWindowEx(NULL, hSecondaryTray, szSecondaryTray, NULL);
		}
		ShowWindow(hTaskListWnd, SW_SHOW);
		PostQuitMessage(0);
	}
	break;
	case WM_TIMER:
	{
		if (wParam == TRAYS_UPDATE_START_TIMER || wParam == TRAYS_UPDATE_PERIOD_TIMER)
		{
			if (wParam == TRAYS_UPDATE_START_TIMER)
				KillTimer(hDlg, TRAYS_UPDATE_START_TIMER);
			if (g_autoUpdateEnabled)
				StartTraySUpdateCheck(hDlg, TRUE);
		}
		else if(wParam==88)
		{
			KillTimer(hDlg,wParam);
			bSetting = TRUE;
		}
		else if (wParam == 3001)
		{
			if (RefreshMonitorLayout(TRUE, 0))
				KillTimer(hDlg, 3001);
			else
				SetTimer(hDlg, 3001, 1000, NULL);
		}
		else if(wParam==3000)
			GetShellAllWnd();
		else if (wParam == 11)//释放内存
		{
			KillTimer(hDlg, wParam);
			SetTimer(hDlg, wParam, 60000, NULL);
			TrimOwnWorkingSetSafe();
		}
		else if (wParam == 6)//处理任务栏图标与信息窗口
		{
			if (TraySave.bTrayStyle)
			{
				if ((TraySave.iPos != 0 || TraySave.bMonitor) && hWin11UI == NULL && rovi.dwBuildNumber < 22000)
				{
					//				if (TraySave.bTaskIcon == FALSE)
					{
						SetTaskBarPos(hTaskListWnd, hTray, hTaskWnd, hReBarWnd, TRUE);
					}
					HWND hSecondaryTray;
					hSecondaryTray = FindWindow(szSecondaryTray, NULL);
					while (hSecondaryTray)
					{
						HWND hSReBarWnd = FindDescendantByClass(hSecondaryTray, L"WorkerW");
						if (hSReBarWnd)
						{
							HWND hSTaskListWnd = FindDescendantByClass(hSReBarWnd, L"MSTaskListWClass");
							if (hSTaskListWnd)
							{
								SetTaskBarPos(hSTaskListWnd, hSecondaryTray, hSReBarWnd, hSReBarWnd, FALSE);
							}
						}
						hSecondaryTray = FindWindowEx(NULL, hSecondaryTray, szSecondaryTray, NULL);
					}
				}
			}
		}
		else if (wParam == 3)//处理任务栏风格
		{
			if (TraySave.bMonitor)
			{
				if (!bTaskBarMoveing)
				{
					AdjustWindowPos();
				}
			}
			//			if (TraySave.aMode[0] != ACCENT_DISABLED || TraySave.aMode[1] != ACCENT_DISABLED)
			if(TraySave.bTrayStyle)
			{
				int oldWindowMode = iWindowMode;
				if (hTray)
				{
					if (iProject == 0)
						iWindowMode = 0;
					else if (iProject == 1)
						iWindowMode = 1;
					else
					{
						iWindowMode = 0;
						EnumWindows(IsZoomedFunc, (LPARAM)MonitorFromWindow(hTray, MONITOR_DEFAULTTONEAREST));
					}
					if (TraySave.aMode[iWindowMode] != ACCENT_DISABLED || oldWindowMode != iWindowMode)
					{
						SetWindowCompositionAttribute(hTray, TraySave.aMode[iWindowMode], TraySave.dAlphaColor[iWindowMode], hWin11UI != NULL);
//						HWND hTray11=FindWindowEx(hTray, 0, L"Windows.UI.Composition.DesktopWindowContentBridge",NULL);
//						SetWindowCompositionAttribute(hTray11, TraySave.aMode[iWindowMode], TraySave.dAlphaColor[iWindowMode]);
					}
					LONG_PTR exStyle = GetWindowLongPtr(hTray, GWL_EXSTYLE);
					exStyle |= WS_EX_LAYERED;
					SetWindowLongPtr(hTray, GWL_EXSTYLE, exStyle);
					SetLayeredWindowAttributes(hTray, 0, (BYTE)TraySave.bAlpha[iWindowMode], LWA_ALPHA);
				}
				HWND hSecondaryTray = FindWindow(szSecondaryTray, NULL);
				while (hSecondaryTray)
				{
					if (iProject == 0)
						iWindowMode = 0;
					else if (iProject == 1)
						iWindowMode = 1;
					else
					{
						iWindowMode = 0;
						EnumWindows(IsZoomedFunc, (LPARAM)MonitorFromWindow(hSecondaryTray, MONITOR_DEFAULTTONEAREST));
					}
					if (TraySave.aMode[iWindowMode] != ACCENT_DISABLED || oldWindowMode != iWindowMode)
						SetWindowCompositionAttribute(hSecondaryTray, TraySave.aMode[iWindowMode], TraySave.dAlphaColor[iWindowMode], hWin11UI != NULL);
					LONG_PTR exStyle = GetWindowLongPtr(hSecondaryTray, GWL_EXSTYLE);
					exStyle |= WS_EX_LAYERED;
					SetWindowLongPtr(hSecondaryTray, GWL_EXSTYLE, exStyle);
					SetLayeredWindowAttributes(hSecondaryTray, 0, (BYTE)TraySave.bAlpha[iWindowMode], LWA_ALPHA);
					hSecondaryTray = FindWindowEx(NULL, hSecondaryTray, szSecondaryTray, NULL);
				}
			}
			if (TraySave.bMonitor && IsWin11ArgbTaskBar() &&
				!ShouldHideMonitorForFullscreen() && IsWindow(hTaskBar))
			{
				// Changing the Explorer taskbar's layered/composition style can
				// promote Shell_TrayWnd above our popup.  Restore the monitor's
				// topmost band after those shell style updates, not before them.
				SetLastError(ERROR_SUCCESS);
				BOOL zOrderResult = SetWindowPos(hTaskBar, HWND_TOPMOST, 0, 0, 0, 0,
					SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
				static LONG topmostLogCount = 0;
				LONG currentLogCount = InterlockedIncrement(&topmostLogCount);
				if (!zOrderResult || currentLogCount <= 8 || (currentLogCount % 60) == 0)
					TraySRuntimeLogFormat(L"TaskBar zorder final hwnd=%p ok=%d err=%lu ex=%08lx shell=%p aboveShell=%d",
						hTaskBar, zOrderResult, zOrderResult ? 0 : GetLastError(),
						(DWORD)GetWindowLongPtr(hTaskBar, GWL_EXSTYLE), hTray,
						GetWindow(hTaskBar, GW_HWNDPREV) == hTray);
			}
			//			if (TraySave.aMode[0] == ACCENT_DISABLED && TraySave.aMode[1] == ACCENT_DISABLED)//默认则关闭定时器
			//				KillTimer(hDlg, 3);
		}
	}
	break;
	case WM_IAWENTRAY://////////////////////////////////////////////////////////////////////////////////通知栏左右键处理
	{
		UINT trayMessage = LOWORD(lParam);
		// Handle the completed click/context gesture only.  Processing both
		// button-down and button-up opened the modeless dialog twice on some
		// Explorer revisions and could leave a hidden/stale HWND active.
		if (trayMessage == WM_LBUTTONUP || trayMessage == WM_RBUTTONUP ||
			trayMessage == WM_CONTEXTMENU || trayMessage == NIN_SELECT ||
			trayMessage == NIN_KEYSELECT)
		{
			OpenSetting();
			return TRUE;
		}
		break;
	}
	case WM_APP_TRAYS_THEME_CHANGED:
		// Explorer/theme changes are delivered by the sampling worker, but all
		// window destruction and recreation stays on the dialog's UI thread.
		if (TraySave.bMonitor)
		{
			CloseTaskBar();
			AdjustWindowPos();
		}
		return TRUE;
	case WM_APP_TRAYS_MONITOR_REFRESH:
		if (TraySave.bMonitor && IsWindow(hTaskBar) &&
			!ShouldHideMonitorForFullscreen() && IsWindowVisible(hTaskBar))
		{
			InvalidateRect(hTaskBar, NULL, TRUE);
			UpdateWindow(hTaskBar);
		}
		return TRUE;
	break;
	}
	return FALSE;
}
INT_PTR CALLBACK SettingProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)//设置窗口过程
{
	UNREFERENCED_PARAMETER(lParam);
	switch (message)
	{
	case WM_INITDIALOG:
		TraySRuntimeLog(L"SettingProc WM_INITDIALOG");
		UpdateCpuTemperatureStatus(hDlg);
		return (INT_PTR)TRUE;
	case WM_NOTIFY:
		if (lParam == 0)
			break;
		switch (((LPNMHDR)lParam)->code)
		{
		case NM_CLICK:
		case NM_RETURN:
		{
			PNMLINK pNMLink = (PNMLINK)lParam;
			if (pNMLink == NULL || pNMLink->item.iLink != 0)
				break;
			HWND source = ((LPNMHDR)lParam)->hwndFrom;
			LPCWSTR url = NULL;
			if (source == GetDlgItem(hDlg, IDC_SYSLINK))
				url = L"https://github.com/Rhongomiant1227/TrayS";
			else if (source == GetDlgItem(hDlg, IDC_SYSLINK_COMPAT))
				url = L"https://github.com/Rhongomiant1227/TrayS/blob/master/COMPATIBILITY.md";
			if (url != NULL)
				(void)pShellExecute(NULL, L"open", url, NULL, NULL, SW_SHOW);
			break;
		}
		}
		break;
	case WM_HSCROLL://////////////////////////////////////////////////////////////////////////////////透明度处理
	{
		HWND hSlider = GetDlgItem(hDlg, IDC_SLIDER_ALPHA);
		HWND hSliderB = GetDlgItem(hDlg, IDC_SLIDER_ALPHA_B);
		HWND hOffsetX = GetDlgItem(hDlg, IDC_SLIDER_OFFSET_X);
		HWND hOffsetY = GetDlgItem(hDlg, IDC_SLIDER_OFFSET_Y);
		if (hSlider == (HWND)lParam)
		{
			TraySave.bAlpha[iProject] = (int)SendDlgItemMessage(hDlg, IDC_SLIDER_ALPHA, TBM_GETPOS, 0, 0);
		}
		else if (hSliderB == (HWND)lParam)
		{
			DWORD bAlphaB = (int)SendDlgItemMessage(hDlg, IDC_SLIDER_ALPHA_B, TBM_GETPOS, 0, 0);
			bAlphaB = bAlphaB << 24;
			TraySave.dAlphaColor[iProject] = bAlphaB + (TraySave.dAlphaColor[iProject] & 0xffffff);
		}
		else if (hOffsetX == (HWND)lParam || hOffsetY == (HWND)lParam)
		{
			const int offsetX = hOffsetX == (HWND)lParam ?
				(int)SendDlgItemMessage(hDlg, IDC_SLIDER_OFFSET_X, TBM_GETPOS, 0, 0) : GetMonitorOffsetX();
			const int offsetY = hOffsetY == (HWND)lParam ?
				(int)SendDlgItemMessage(hDlg, IDC_SLIDER_OFFSET_Y, TBM_GETPOS, 0, 0) : GetMonitorOffsetY();
			SetMonitorOffset(offsetX, offsetY);
			UpdateMonitorOffsetControls(hDlg);
			AdjustWindowPos();
		}
		SetTimer(hDlg, 3, 500, NULL);
		break;
	}
	case WM_TIMER:
		if (wParam == 3)
		{
			KillTimer(hDlg, wParam);
			WriteReg();
		}
		else if (wParam == 4)
		{
			KillTimer(hDlg, wParam);
			UpdateCpuTemperatureStatus(hDlg);
		}
		break;
	case WM_COMMAND:
		if (LOWORD(wParam) == IDC_BUTTON_CPU_TEMPERATURE_ENABLE && HIWORD(wParam) == BN_CLICKED)
		{
			if (LaunchCpuSensorBrokerSetup(hDlg))
				UpdateCpuTemperatureStatus(hDlg);
		}
		else if (LOWORD(wParam) == IDC_BUTTON_CPU_TEMPERATURE_HELP && HIWORD(wParam) == BN_CLICKED)
		{
			(void)pShellExecute(hDlg, L"open", L"https://github.com/Rhongomiant1227/TrayS/blob/master/COMPATIBILITY.md#cpu-温度设置", NULL, NULL, SW_SHOW);
		}
		else if (LOWORD(wParam) == IDC_BUTTON_OFFSET_RESET && HIWORD(wParam) == BN_CLICKED)
		{
			SetMonitorOffset(0, 0);
			UpdateMonitorOffsetControls(hDlg);
			AdjustWindowPos();
			WriteReg();
		}
		else if (HIWORD(wParam) == EN_CHANGE && !bSettingInit)
		{
			if (LOWORD(wParam) >= IDC_EDIT1 && LOWORD(wParam) <= IDC_EDIT12)
			{
				int index = LOWORD(wParam) - IDC_EDIT1;
				TraySave.dNumValues[index] = GetDlgItemInt(hDlg, LOWORD(wParam), NULL, 0);
				if (index == 0 || index == 1 || index == 8)
					TraySave.dNumValues[index] *= 1048576;
				SetTimer(hDlg, 3, 500, NULL);
			}
			else if (LOWORD(wParam) >= IDC_EDIT24 && LOWORD(wParam) <= IDC_EDIT26)
			{
				int index = LOWORD(wParam) - IDC_EDIT24;
				TraySave.dNumValues2[index] = GetDlgItemInt(hDlg, LOWORD(wParam), NULL, 0);
				SetTimer(hDlg, 3, 500, NULL);
			}
			else if (LOWORD(wParam) == IDC_EDIT_TIME)
			{
				TraySave.FlushTime = GetDlgItemInt(hDlg, LOWORD(wParam), NULL, 0);
				if (TraySave.aMode[0] != ACCENT_DISABLED || TraySave.aMode[1] != ACCENT_DISABLED)
					SetTimer(hMain, 3, TraySave.FlushTime, NULL);
				SetTimer(hDlg, 3, 500, NULL);
			}
			else if ((LOWORD(wParam) >= IDC_EDIT14 && LOWORD(wParam) <= IDC_EDIT23)||LOWORD(wParam)==IDC_EDIT27|| LOWORD(wParam) == IDC_EDIT29)
			{
				GetDlgItemText(hDlg, IDC_EDIT14, TraySave.szTrafficOut, 8);
				GetDlgItemText(hDlg, IDC_EDIT15, TraySave.szTrafficIn, 8);
				GetDlgItemText(hDlg, IDC_EDIT16, TraySave.szTemperatureCPU, 8);
				GetDlgItemText(hDlg, IDC_EDIT17, TraySave.szTemperatureGPU, 8);
				GetDlgItemText(hDlg, IDC_EDIT18, TraySave.szTemperatureCPUUnit, 4);
				GetDlgItemText(hDlg, IDC_EDIT19, TraySave.szTemperatureGPUUnit, 4);
				GetDlgItemText(hDlg, IDC_EDIT20, TraySave.szUsageCPU, 8);
				GetDlgItemText(hDlg, IDC_EDIT21, TraySave.szUsageMEM, 8);
				GetDlgItemText(hDlg, IDC_EDIT22, TraySave.szUsageCPUUnit, 4);
				GetDlgItemText(hDlg, IDC_EDIT23, TraySave.szUsageMEMUnit, 4);
				GetDlgItemText(hDlg, IDC_EDIT27, TraySave.szDiskReadSec, 8);
				GetDlgItemText(hDlg, IDC_EDIT28, TraySave.szDiskWriteSec, 8);
				GetDlgItemText(hDlg, IDC_EDIT29, TraySave.szDiskName, 8);
				SetTimer(hDlg, 3, 1500, NULL);
				if (TraySave.iMonitorSimple == 0)
				{
					SetWH();
					AdjustWindowPos();
				}
			}			
		}
		else if (LOWORD(wParam) >= IDC_RADIO_DEFAULT && LOWORD(wParam) <= IDC_RADIO_ACRYLIC)
		{
			iWindowMode = !iWindowMode;
			if (IsDlgButtonChecked(hDlg, IDC_RADIO_DEFAULT))
				TraySave.aMode[iProject] = ACCENT_DISABLED;
			else if (IsDlgButtonChecked(hDlg, IDC_RADIO_TRANSPARENT))
				TraySave.aMode[iProject] = ACCENT_ENABLE_TRANSPARENTGRADIENT;
			else if (IsDlgButtonChecked(hDlg, IDC_RADIO_BLURBEHIND))
				TraySave.aMode[iProject] = ACCENT_ENABLE_BLURBEHIND;
			else if (IsDlgButtonChecked(hDlg, IDC_RADIO_ACRYLIC))
				TraySave.aMode[iProject] = ACCENT_ENABLE_ACRYLICBLURBEHIND;
			WriteReg();
			if (TraySave.aMode[0] != ACCENT_DISABLED || TraySave.aMode[1] != ACCENT_DISABLED)
				SetTimer(hMain, 3, TraySave.FlushTime, NULL);
			//			else
			//				KillTimer(hMain, 3);

		}
		else if (LOWORD(wParam) >= IDC_RADIO_LEFT && LOWORD(wParam) <= IDC_RADIO_RIGHT)
		{
			if (IsDlgButtonChecked(hDlg, IDC_RADIO_LEFT))
			{
				TraySave.iPos = 0;
			}
			else if (IsDlgButtonChecked(hDlg, IDC_RADIO_CENTER))
			{
				TraySave.iPos = 1;
			}
			else if (IsDlgButtonChecked(hDlg, IDC_RADIO_RIGHT))
			{
				TraySave.iPos = 2;
			}
			WriteReg();
		}
		else if (LOWORD(wParam) >= IDC_RADIO_BYTE && LOWORD(wParam) <= IDC_RADIO_MB)
		{
			if (IsDlgButtonChecked(hDlg, IDC_RADIO_AUTO))
				TraySave.iUnit = 0;
			else if (IsDlgButtonChecked(hDlg, IDC_RADIO_KB))
				TraySave.iUnit = 1;
			else if (IsDlgButtonChecked(hDlg, IDC_RADIO_MB))
				TraySave.iUnit = 2;
			if (IsDlgButtonChecked(hDlg, IDC_RADIO_BIT))
				TraySave.iUnit |= 0x10000;
			WriteReg();
		}
		if (LOWORD(wParam) == IDC_RADIO_NORMAL || LOWORD(wParam) == IDC_RADIO_MAXIMIZE)
		{
			if (IsDlgButtonChecked(hDlg, IDC_RADIO_NORMAL))
				iProject = 0;
			else
				iProject = 1;
			if (TraySave.aMode[iProject] == ACCENT_DISABLED)
				CheckRadioButton(hSetting, IDC_RADIO_DEFAULT, IDC_RADIO_ACRYLIC, IDC_RADIO_DEFAULT);
			else if (TraySave.aMode[iProject] == ACCENT_ENABLE_TRANSPARENTGRADIENT)
				CheckRadioButton(hSetting, IDC_RADIO_DEFAULT, IDC_RADIO_ACRYLIC, IDC_RADIO_TRANSPARENT);
			else if (TraySave.aMode[iProject] == ACCENT_ENABLE_BLURBEHIND)
				CheckRadioButton(hSetting, IDC_RADIO_DEFAULT, IDC_RADIO_ACRYLIC, IDC_RADIO_BLURBEHIND);
			else if (TraySave.aMode[iProject] == ACCENT_ENABLE_ACRYLICBLURBEHIND)
				CheckRadioButton(hSetting, IDC_RADIO_DEFAULT, IDC_RADIO_ACRYLIC, IDC_RADIO_ACRYLIC);
			SendDlgItemMessage(hSetting, IDC_SLIDER_ALPHA, TBM_SETPOS, TRUE, TraySave.bAlpha[iProject]);
			BYTE bAlphaB = TraySave.dAlphaColor[iProject] >> 24;
			SendDlgItemMessage(hSetting, IDC_SLIDER_ALPHA_B, TBM_SETPOS, TRUE, bAlphaB);
			::InvalidateRect(GetDlgItem(hSetting, IDC_BUTTON_COLOR), NULL, FALSE);
		}
		else if (LOWORD(wParam) == IDC_CHECK_SOUND)
		{
			TraySave.bSound = IsDlgButtonChecked(hDlg, IDC_CHECK_SOUND);
			WriteReg();
		}
		else if (LOWORD(wParam) == IDC_CHECK_TIPS)
		{
			TraySave.bMonitorTips = IsDlgButtonChecked(hDlg, IDC_CHECK_TIPS);
			WriteReg();
		}
		else if (LOWORD(wParam) == IDC_CHECK_FUSE)
		{
			TraySave.bMonitorFuse = IsDlgButtonChecked(hDlg, IDC_CHECK_FUSE);
			WriteReg();
			CloseTaskBar();
		}
		else if (LOWORD(wParam) == IDC_CHECK_TRAYICON)
		{
			TraySave.bTrayIcon = IsDlgButtonChecked(hDlg, IDC_CHECK_TRAYICON);
			WriteReg();
			CloseTaskBar();
			if (TraySave.bTrayIcon)
				pShell_NotifyIcon(NIM_ADD, &nid);
			else
				pShell_NotifyIcon(NIM_DELETE, &nid);
		}
		else if (LOWORD(wParam) == IDC_CHECK_TRAY_STYLE)
		{
			TraySave.bTrayStyle = IsDlgButtonChecked(hDlg, IDC_CHECK_TRAY_STYLE);
			WriteReg();
			if (TraySave.bTrayStyle == FALSE)
			{
				SetWindowCompositionAttribute(hTray, ACCENT_DISABLED, 0, hWin11UI != NULL);
				SetLayeredWindowAttributes(hTray, 0, 255, LWA_ALPHA);
				InvalidateRect(hTray, NULL, TRUE);
			}
			CloseTaskBar();
		}
		else if (LOWORD(wParam) == IDC_CHECK_MONITOR)
		{
			TraySave.bMonitor = IsDlgButtonChecked(hDlg, IDC_CHECK_MONITOR);
			WriteReg();
			if (!TraySave.bMonitor)
			{
				CloseTaskBar();
			}
		}
		else if (LOWORD(wParam) == IDC_CHECK_TRAFFIC)
		{
			TraySave.bMonitorTraffic = IsDlgButtonChecked(hDlg, IDC_CHECK_TRAFFIC);
			WriteReg();
			SetWH();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_MONITOR_UPDOWN)
		{
			TraySave.bMonitorTrafficUpDown = IsDlgButtonChecked(hDlg, IDC_CHECK_MONITOR_UPDOWN);
			WriteReg();
			SetWH();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_TEMPERATURE)
		{
			TraySave.bMonitorTemperature = IsDlgButtonChecked(hDlg, IDC_CHECK_TEMPERATURE);
			if (TraySave.bMonitorTemperature)
			{
				LoadTemperatureDLL();
				(void)TryAutoLaunchCpuSensorBrokerSetup(hDlg);
			}
			else
				FreeTemperatureDLL();
			UpdateCpuTemperatureStatus(hDlg);
			WriteReg();
			SetWH();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_MONITOR_SIMPLE)
		{
			TraySave.iMonitorSimple = IsDlgButtonChecked(hDlg, IDC_CHECK_MONITOR_SIMPLE);
			WriteReg();
			SetWH();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_USAGE)
		{
			TraySave.bMonitorUsage = IsDlgButtonChecked(hDlg, IDC_CHECK_USAGE);
			WriteReg();
			SetWH();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_DISK)
		{
			TraySave.bMonitorDisk = IsDlgButtonChecked(hDlg, IDC_CHECK_DISK);
			WriteReg();
			SetWH();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_PRICE)
		{
			TraySave.bMonitorPrice = IsDlgButtonChecked(hDlg, IDC_CHECK_PRICE);			
			WriteReg();
			SetWH();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_MONITOR_PDH)
		{
			TraySave.bMonitorPDH = IsDlgButtonChecked(hDlg, IDC_CHECK_MONITOR_PDH);
			WriteReg();
		}
		else if (LOWORD(wParam) == IDC_CHECK_MONITOR_LEFT)
		{
			TraySave.bMonitorLeft = IsDlgButtonChecked(hDlg, IDC_CHECK_MONITOR_LEFT);
			WriteReg();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_MONITOR_NEAR)
		{
			TraySave.bNear = IsDlgButtonChecked(hDlg, IDC_CHECK_MONITOR_NEAR);
			WriteReg();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_MONITOR_FLOAT)
		{
			TraySave.bMonitorFloat = IsDlgButtonChecked(hDlg, IDC_CHECK_MONITOR_FLOAT);
			WriteReg();
			CloseTaskBar();
		}
		else if (LOWORD(wParam) == IDC_CHECK_MONITOR_FLOAT_VROW)
		{
			TraySave.bMonitorFloatVRow = IsDlgButtonChecked(hDlg, IDC_CHECK_MONITOR_FLOAT_VROW);
			WriteReg();
			CloseTaskBar();
		}
		else if (LOWORD(wParam) == IDC_CHECK_MONITOR_TIME)
		{
			TraySave.bMonitorTime = IsDlgButtonChecked(hDlg, IDC_CHECK_MONITOR_TIME);
			WriteReg();
			SetWH();
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_TIME)
		{
			TraySave.bSecond = IsDlgButtonChecked(hDlg, IDC_CHECK_TIME);
			WriteReg();
			if(TraySave.bSecond)
				OpenTimeDlg();
			else
				DestroyWindow(hTime);
		}
		else if (LOWORD(wParam) == IDC_CHECK_TRANSPARENT)
		{
			TraySave.bMonitorTransparent = IsDlgButtonChecked(hDlg, IDC_CHECK_TRANSPARENT);
			if (TraySave.bMonitorTransparent)
				SetWindowLongPtr(hTaskBar, GWL_EXSTYLE, GetWindowLongPtr(hTaskBar, GWL_EXSTYLE) | WS_EX_TRANSPARENT | WS_EX_LAYERED);
			else
				SetWindowLongPtr(hTaskBar, GWL_EXSTYLE, GetWindowLongPtr(hTaskBar, GWL_EXSTYLE) & ~WS_EX_TRANSPARENT);
			WriteReg();
		}
		else if (LOWORD(wParam) == IDC_CHECK_TOPMOST)
		{
			TraySave.bMonitorTopmost = IsDlgButtonChecked(hDlg, IDC_CHECK_TOPMOST);
			WriteReg();
			// Apply the z-order/visibility change immediately. This also lets a
			// user opt back into a fullscreen overlay without restarting TrayS.
			AdjustWindowPos();
		}
		else if (LOWORD(wParam) == IDC_CHECK_AUTORUN)
		{
			if (IsDlgButtonChecked(hDlg, IDC_CHECK_AUTORUN))
				SetUserAutoRunSafe(TRUE, szAppName);
			else
				SetUserAutoRunSafe(FALSE, szAppName);
		}
		else if (LOWORD(wParam) == IDC_CHECK_AUTO_UPDATE)
		{
			g_autoUpdateEnabled = IsDlgButtonChecked(hDlg, IDC_CHECK_AUTO_UPDATE) ? TRUE : FALSE;
			WriteTraySAutoUpdateSetting(g_autoUpdateEnabled);
			if (g_autoUpdateEnabled)
				SetTimer(hMain, TRAYS_UPDATE_START_TIMER, 1000, NULL);
			else
		{
				KillTimer(hMain, TRAYS_UPDATE_START_TIMER);
				KillTimer(hMain, TRAYS_UPDATE_PERIOD_TIMER);
			}
		}
		else if (LOWORD(wParam) == IDC_BUTTON_CHECK_UPDATE)
		{
			if (StartTraySUpdateCheck(hMain, FALSE))
			{
				EnableWindow(GetDlgItem(hDlg, IDC_BUTTON_CHECK_UPDATE), FALSE);
				SetDlgItemTextW(hDlg, IDC_BUTTON_CHECK_UPDATE, L"检查中...");
			}
			else
				MessageBoxW(hDlg, L"更新检查已经在进行中。", L"TrayS 更新", MB_OK | MB_ICONINFORMATION);
		}
		else if (LOWORD(wParam) == IDC_RESTORE_DEFAULT)
		{
			WCHAR savePath[32768] = {};
			if (GetApplicationFilePath(szTraySave, savePath, ARRAYSIZE(savePath)))
				DeleteFileW(savePath);
			//			RegDeleteKey(HKEY_CURRENT_USER, szSubKey);
			SendMessage(hDlg, WM_COMMAND, IDCANCEL, 0);
		}
		else if (LOWORD(wParam) == IDCANCEL)
		{
			// "返回" closes only the modeless settings surface.  Sending
			// WM_CLOSE to the hidden main window here terminates the whole tray
			// process, and also leaves a stale hSetting path for the next click.
			ShowWindow(hDlg, SW_HIDE);
			bSetting = FALSE;
			return (INT_PTR)TRUE;
		}
		else if (LOWORD(wParam) == IDC_CLOSE)
		{
			bRealClose = TRUE;
			TrayData->bExit = TRUE;
			SendMessage(hMain, WM_CLOSE, NULL, NULL);
		}
		else if (LOWORD(wParam) == IDC_BUTTON_SELECT_NET)
		{
			ShowSelectMenu(TRUE);
		}
		else if (LOWORD(wParam) == IDC_BUTTON_SELECT_DISK)
		{
			ShowSelectMenu(FALSE);
		}
		else if (LOWORD(wParam) == IDC_BUTTON_FONT || LOWORD(wParam) == IDC_BUTTON_TIPS_FONT)
		{
			typedef UINT_PTR(CALLBACK* LPCFHOOKPROC) (HWND, UINT, WPARAM, LPARAM);
			typedef struct tagCHOOSEFONTW {
				DWORD           lStructSize;
				HWND            hwndOwner;          // caller's window handle
				HDC             hDC;                // printer DC/IC or NULL
				LPLOGFONTW      lpLogFont;          // ptr. to a LOGFONT struct
				INT             iPointSize;         // 10 * size in points of selected font
				DWORD           Flags;              // enum. type flags
				COLORREF        rgbColors;          // returned text color
				LPARAM          lCustData;          // data passed to hook fn.
				LPCFHOOKPROC    lpfnHook;           // ptr. to hook function
				LPCWSTR         lpTemplateName;     // custom template name
				HINSTANCE       hInstance;          // instance handle of.EXE that
													//   contains cust. dlg. template
				LPWSTR          lpszStyle;          // return the style field here
													// must be LF_FACESIZE or bigger
				WORD            nFontType;          // same value reported to the EnumFonts
													//   call back with the extra FONTTYPE_
													//   bits added
				WORD            ___MISSING_ALIGNMENT__;
				INT             nSizeMin;           // minimum pt size allowed &
				INT             nSizeMax;           // max pt size allowed if
													//   CF_LIMITSIZE is used
			} CHOOSEFONT;
			TraySave.TraybarFont.lfHeight = TraySave.TraybarFontSize;
			TraySave.TipsFont.lfHeight = TraySave.TipsFontSize;
			CHOOSEFONT cf;
			cf.lStructSize = sizeof cf;
			cf.hwndOwner = hDlg;
			cf.hDC = NULL;
			if (LOWORD(wParam) == IDC_BUTTON_FONT)
				cf.lpLogFont = &TraySave.TraybarFont;
			else
				cf.lpLogFont = &TraySave.TipsFont;
			cf.Flags = CF_SCREENFONTS | CF_INITTOLOGFONTSTRUCT | CF_EFFECTS;
			cf.nFontType = SCREEN_FONTTYPE;
			cf.rgbColors = RGB(0, 0, 0);
			typedef BOOL(WINAPI* pfnChooseFont)(CHOOSEFONT* lpcf);
			HMODULE hComdlg32 = LoadSystemLibrarySafe(L"comdlg32.dll");
			if (hComdlg32)
			{
				pfnChooseFont ChooseFont = (pfnChooseFont)GetProcAddress(hComdlg32, "ChooseFontW");
				if (ChooseFont)
				{
					if (ChooseFont(&cf))
					{
						if (LOWORD(wParam) == IDC_BUTTON_FONT)
						{
							TraySave.TraybarFontSize = TraySave.TraybarFont.lfHeight;
							otleft = -1;
							SetWH();
							AdjustWindowPos();
						}
						else
							TraySave.TipsFontSize = TraySave.TipsFont.lfHeight;
						WriteReg();
					}
				}
				FreeLibrary(hComdlg32);
			}
		}
		else if (LOWORD(wParam) == IDC_BUTTON_COLOR || (LOWORD(wParam) >= IDC_BUTTON_COLOR_BACKGROUND && LOWORD(wParam) <= IDC_BUTTON_COLOR_PRICE_HIGH))
		{
			CHOOSECOLOR stChooseColor;
			stChooseColor.lStructSize = sizeof(CHOOSECOLOR);
			stChooseColor.hwndOwner = hDlg;
			if (LOWORD(wParam) == IDC_BUTTON_COLOR)
			{
				stChooseColor.rgbResult = TraySave.dAlphaColor[iProject];
				stChooseColor.lpCustColors = (LPDWORD)&TraySave.dAlphaColor[iProject];
			}
			else
			{
				if (LOWORD(wParam) == IDC_BUTTON_COLOR_PRICE_HIGH || LOWORD(wParam) == IDC_BUTTON_COLOR_PRICE_LOW)
				{
					stChooseColor.rgbResult = TraySave.cPriceColor[LOWORD(wParam) - IDC_BUTTON_COLOR_PRICE_LOW];
					stChooseColor.lpCustColors = TraySave.cPriceColor;
				}
				else
				{
					stChooseColor.rgbResult = TraySave.cMonitorColor[LOWORD(wParam) - IDC_BUTTON_COLOR_BACKGROUND];
					stChooseColor.lpCustColors = TraySave.cMonitorColor;
				}
			}
			stChooseColor.Flags = CC_RGBINIT | CC_FULLOPEN;
			stChooseColor.lCustData = 0;
			stChooseColor.lpfnHook = NULL;
			stChooseColor.lpTemplateName = NULL;
			typedef BOOL(WINAPI* pfnChooseColor)(LPCHOOSECOLOR lpcc);
			HMODULE hComdlg32 = LoadSystemLibrarySafe(L"comdlg32.dll");
			if (hComdlg32)
			{
				pfnChooseColor ChooseColor = (pfnChooseColor)GetProcAddress(hComdlg32, "ChooseColorW");
				if (ChooseColor)
				{
					if (ChooseColor(&stChooseColor))
					{
						if (LOWORD(wParam) == IDC_BUTTON_COLOR)
						{
							TraySave.dAlphaColor[iProject] = stChooseColor.rgbResult;
							DWORD bAlphaB = (int)SendDlgItemMessage(hDlg, IDC_SLIDER_ALPHA_B, TBM_GETPOS, 0, 0);
							bAlphaB = bAlphaB << 24;
							TraySave.dAlphaColor[iProject] = bAlphaB + (TraySave.dAlphaColor[iProject] & 0xffffff);
						}
						else
						{
							if (LOWORD(wParam) == IDC_BUTTON_COLOR_PRICE_HIGH || LOWORD(wParam) == IDC_BUTTON_COLOR_PRICE_LOW)
								TraySave.cPriceColor[LOWORD(wParam - IDC_BUTTON_COLOR_PRICE_LOW)] = stChooseColor.rgbResult;
							else
								TraySave.cMonitorColor[LOWORD(wParam - IDC_BUTTON_COLOR_BACKGROUND)] = stChooseColor.rgbResult;
							if (TraySave.cMonitorColor[0] == 0 || TraySave.cMonitorColor[0] == RGB(0, 0, 1))
							{
								TraySave.cMonitorColor[0] = RGB(0, 0, 1);
//								if (TraySave.bMonitorFloat||rovi.dwBuildNumber<=22000)
								{
									bShadow = TRUE;
									TraySave.bMonitorFuse = TRUE;
								}
							}
							else
								bShadow = FALSE;
							CheckDlgButton(hSetting, IDC_CHECK_FUSE, TraySave.bMonitorFuse);
							CloseTaskBar();
						}
						::InvalidateRect(GetDlgItem(hMain, LOWORD(wParam)), NULL, FALSE);
					}
				}
				FreeLibrary(hComdlg32);
			}
			WriteReg();
			//			SendMessage(hMain, WM_TRAYS, NULL, NULL);
		}
		break;
	case WM_CLOSE:
		ShowWindow(hDlg, SW_HIDE);
		bSetting = FALSE;
		return (INT_PTR)TRUE;
	case WM_DESTROY:
		if (hSetting == hDlg)
			hSetting = NULL;
		bSetting = FALSE;
		return (INT_PTR)TRUE;
	}
	return (INT_PTR)FALSE;
}
INT_PTR CALLBACK ColorButtonProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)//颜色按钮控件过程
{
	switch (message)
	{
	case WM_PAINT:
	{
		PAINTSTRUCT ps{};
		HDC hdc = BeginPaint(hWnd, &ps);
		if (!hdc)
		{
			EndPaint(hWnd, &ps);
			return TRUE;
		}
		RECT rc{};
		if (!GetClientRect(hWnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top)
		{
			EndPaint(hWnd, &ps);
			return TRUE;
		}
		HBRUSH hb = NULL;
		int id = GetDlgCtrlID(hWnd);
		if (id >= IDC_BUTTON_COLOR_BACKGROUND && id <= IDC_BUTTON_COLOR_PRICE_HIGH)
		{
			if(id>=IDC_BUTTON_COLOR_PRICE_LOW)
				hb = CreateSolidBrush(TraySave.cPriceColor[id - IDC_BUTTON_COLOR_PRICE_LOW]);
			else
				hb = CreateSolidBrush(TraySave.cMonitorColor[id - IDC_BUTTON_COLOR_BACKGROUND]);
		}
		else
			hb = CreateSolidBrush(TraySave.dAlphaColor[iProject] & 0xffffff);
		if (hb)
		{
			FillRect(hdc, &rc, hb);
			DeleteObject(hb);
		}
		SetBkMode(hdc, TRANSPARENT);
		SetTextColor(hdc, RGB(255, 255, 255));

		HFONT oldFont = NULL;
		if (hFont)
			oldFont = (HFONT)SelectObject(hdc, hFont);
		WCHAR sz[8];
		GetWindowText(hWnd, sz, 8);
		DrawShadowText(hdc, sz, lstrlen(sz), &rc, DT_CENTER | DT_VCENTER| DT_SINGLELINE,bColor,TRUE);
		if (oldFont && oldFont != (HFONT)HGDI_ERROR)
			SelectObject(hdc, oldFont);
		EndPaint(hWnd, &ps);
		return TRUE;
	}
	}
	return oldColorButtonPoroc ?
		CallWindowProc(oldColorButtonPoroc, hWnd, message, wParam, lParam) :
		DefWindowProc(hWnd, message, wParam, lParam);
}
INT_PTR CALLBACK PriceProc(HWND hDlg, UINT message, WPARAM wParam, LPARAM lParam)
{
	switch (message)
	{
	case WM_INITDIALOG:
	{
		CheckDlgButton(hDlg, IDC_CHECK1, TraySave.bCheckHighRemind[0]);
		CheckDlgButton(hDlg, IDC_CHECK2, TraySave.bCheckHighRemind[1]);
		CheckDlgButton(hDlg, IDC_CHECK3, TraySave.bCheckHighRemind[2]);
		CheckDlgButton(hDlg, IDC_CHECK4, TraySave.bCheckHighRemind[3]);
		CheckDlgButton(hDlg, IDC_CHECK5, TraySave.bCheckHighRemind[4]);
		CheckDlgButton(hDlg, IDC_CHECK6, TraySave.bCheckHighRemind[5]);
		CheckDlgButton(hDlg, IDC_CHECK7, TraySave.bCheckLowRemind[0]);
		CheckDlgButton(hDlg, IDC_CHECK8, TraySave.bCheckLowRemind[1]);
		CheckDlgButton(hDlg, IDC_CHECK9, TraySave.bCheckLowRemind[2]);
		CheckDlgButton(hDlg, IDC_CHECK10, TraySave.bCheckLowRemind[3]);
		CheckDlgButton(hDlg, IDC_CHECK11, TraySave.bCheckLowRemind[4]);
		CheckDlgButton(hDlg, IDC_CHECK12, TraySave.bCheckLowRemind[5]);
		CheckDlgButton(hDlg, IDC_CHECK_13, TraySave.bCheckHighRemind[6]);
		CheckDlgButton(hDlg, IDC_CHECK_14, TraySave.bCheckHighRemind[7]);
		CheckDlgButton(hDlg, IDC_CHECK_15, TraySave.bCheckHighRemind[8]);
		CheckDlgButton(hDlg, IDC_CHECK_16, TraySave.bCheckHighRemind[9]);
		CheckDlgButton(hDlg, IDC_CHECK_17, TraySave.bCheckHighRemind[10]);
		CheckDlgButton(hDlg, IDC_CHECK_18, TraySave.bCheckHighRemind[11]);
		CheckDlgButton(hDlg, IDC_CHECK_19, TraySave.bCheckLowRemind[6]);
		CheckDlgButton(hDlg, IDC_CHECK_20, TraySave.bCheckLowRemind[7]);
		CheckDlgButton(hDlg, IDC_CHECK_21, TraySave.bCheckLowRemind[8]);
		CheckDlgButton(hDlg, IDC_CHECK_22, TraySave.bCheckLowRemind[9]);
		CheckDlgButton(hDlg, IDC_CHECK_23, TraySave.bCheckLowRemind[10]);
		CheckDlgButton(hDlg, IDC_CHECK_24, TraySave.bCheckLowRemind[11]);
		WCHAR sz[64];
		FloatToStr(TraySave.HighRemind[0], sz);
		SetDlgItemText(hDlg, IDC_EDIT1, sz);
		FloatToStr(TraySave.HighRemind[1], sz);
		SetDlgItemText(hDlg, IDC_EDIT2, sz);
		FloatToStr(TraySave.HighRemind[2], sz);
		SetDlgItemText(hDlg, IDC_EDIT3, sz);
		FloatToStr(TraySave.HighRemind[3], sz);
		SetDlgItemText(hDlg, IDC_EDIT4, sz);
		FloatToStr(TraySave.HighRemind[4], sz);
		SetDlgItemText(hDlg, IDC_EDIT5, sz);
		FloatToStr(TraySave.HighRemind[5], sz);
		SetDlgItemText(hDlg, IDC_EDIT6, sz);
		FloatToStr(TraySave.LowRemind[0],sz);		
		SetDlgItemText(hDlg, IDC_EDIT7, sz);
		FloatToStr(TraySave.LowRemind[1], sz);
		SetDlgItemText(hDlg, IDC_EDIT8, sz);
		FloatToStr(TraySave.LowRemind[2], sz);
		SetDlgItemText(hDlg, IDC_EDIT9, sz);
		FloatToStr(TraySave.LowRemind[3], sz);
		SetDlgItemText(hDlg, IDC_EDIT10, sz);
		FloatToStr(TraySave.LowRemind[4], sz);
		SetDlgItemText(hDlg, IDC_EDIT11, sz);
		FloatToStr(TraySave.LowRemind[5], sz);
		SetDlgItemText(hDlg, IDC_EDIT12, sz);
		FloatToStr(TraySave.HighRemind[6], sz);
		SetDlgItemText(hDlg, IDC_EDIT_13, sz);
		FloatToStr(TraySave.HighRemind[7], sz);
		SetDlgItemText(hDlg, IDC_EDIT_14, sz);
		FloatToStr(TraySave.HighRemind[8], sz);
		SetDlgItemText(hDlg, IDC_EDIT_15, sz);
		FloatToStr(TraySave.HighRemind[9], sz);
		SetDlgItemText(hDlg, IDC_EDIT_16, sz);
		FloatToStr(TraySave.HighRemind[10], sz);
		SetDlgItemText(hDlg, IDC_EDIT_17, sz);
		FloatToStr(TraySave.HighRemind[11], sz);
		SetDlgItemText(hDlg, IDC_EDIT_18, sz);
		FloatToStr(TraySave.LowRemind[6], sz);
		SetDlgItemText(hDlg, IDC_EDIT_19, sz);
		FloatToStr(TraySave.LowRemind[7], sz);
		SetDlgItemText(hDlg, IDC_EDIT_20, sz);
		FloatToStr(TraySave.LowRemind[8], sz);
		SetDlgItemText(hDlg, IDC_EDIT_21, sz);
		FloatToStr(TraySave.LowRemind[9], sz);
		SetDlgItemText(hDlg, IDC_EDIT_22, sz);
		FloatToStr(TraySave.LowRemind[10], sz);
		SetDlgItemText(hDlg, IDC_EDIT_23, sz);
		FloatToStr(TraySave.LowRemind[11], sz);
		SetDlgItemText(hDlg, IDC_EDIT_24, sz);
		SetDlgItemText(hDlg, IDC_EDIT18, TraySave.szPriceName1);
		SetDlgItemText(hDlg, IDC_EDIT19, TraySave.szPriceName2);
		SetDlgItemText(hDlg, IDC_EDIT37, TraySave.szPriceName3);
		SetDlgItemText(hDlg, IDC_EDIT38, TraySave.szPriceName4);
		SetDlgItemText(hDlg, IDC_EDIT_OKX_WEB, TraySave.szOKXWeb);
	}
		break;
	case WM_DESTROY:
		TraySave.bCheckHighRemind[0] = IsDlgButtonChecked(hDlg, IDC_CHECK1);
		TraySave.bCheckHighRemind[1] = IsDlgButtonChecked(hDlg, IDC_CHECK2);
		TraySave.bCheckHighRemind[2] = IsDlgButtonChecked(hDlg, IDC_CHECK3);
		TraySave.bCheckHighRemind[3] = IsDlgButtonChecked(hDlg, IDC_CHECK4);
		TraySave.bCheckHighRemind[4] = IsDlgButtonChecked(hDlg, IDC_CHECK5);
		TraySave.bCheckHighRemind[5] = IsDlgButtonChecked(hDlg, IDC_CHECK6);
		TraySave.bCheckHighRemind[6] = IsDlgButtonChecked(hDlg, IDC_CHECK_13);
		TraySave.bCheckHighRemind[7] = IsDlgButtonChecked(hDlg, IDC_CHECK_14);
		TraySave.bCheckHighRemind[8] = IsDlgButtonChecked(hDlg, IDC_CHECK_15);
		TraySave.bCheckHighRemind[9] = IsDlgButtonChecked(hDlg, IDC_CHECK_16);
		TraySave.bCheckHighRemind[10] = IsDlgButtonChecked(hDlg, IDC_CHECK_17);
		TraySave.bCheckHighRemind[11] = IsDlgButtonChecked(hDlg, IDC_CHECK_18);
		TraySave.bCheckLowRemind[0] = IsDlgButtonChecked(hDlg, IDC_CHECK7);
		TraySave.bCheckLowRemind[1] = IsDlgButtonChecked(hDlg, IDC_CHECK8);
		TraySave.bCheckLowRemind[2] = IsDlgButtonChecked(hDlg, IDC_CHECK9);
		TraySave.bCheckLowRemind[3] = IsDlgButtonChecked(hDlg, IDC_CHECK10);
		TraySave.bCheckLowRemind[4] = IsDlgButtonChecked(hDlg, IDC_CHECK11);
		TraySave.bCheckLowRemind[5] = IsDlgButtonChecked(hDlg, IDC_CHECK12);
		TraySave.bCheckLowRemind[6] = IsDlgButtonChecked(hDlg, IDC_CHECK_19);
		TraySave.bCheckLowRemind[7] = IsDlgButtonChecked(hDlg, IDC_CHECK_20);
		TraySave.bCheckLowRemind[8] = IsDlgButtonChecked(hDlg, IDC_CHECK_21);
		TraySave.bCheckLowRemind[9] = IsDlgButtonChecked(hDlg, IDC_CHECK_22);
		TraySave.bCheckLowRemind[10] = IsDlgButtonChecked(hDlg, IDC_CHECK_23);
		TraySave.bCheckLowRemind[11] = IsDlgButtonChecked(hDlg, IDC_CHECK_24);

		WCHAR sz[64];
		GetDlgItemText(hDlg, IDC_EDIT1, sz, 64);
		TraySave.HighRemind[0] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT2, sz, 64);
		TraySave.HighRemind[1] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT3, sz, 64);
		TraySave.HighRemind[2] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT4, sz, 64);
		TraySave.HighRemind[3] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT5, sz, 64);
		TraySave.HighRemind[4] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT6, sz, 64);
		TraySave.HighRemind[5] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT7, sz, 64);
		TraySave.LowRemind[0] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT8, sz, 64);
		TraySave.LowRemind[1] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT9, sz, 64);
		TraySave.LowRemind[2] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT10, sz, 64);
		TraySave.LowRemind[3] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT11, sz, 64);
		TraySave.LowRemind[4] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT12, sz, 64);
		TraySave.LowRemind[5] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_13, sz, 64);
		TraySave.HighRemind[6] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_14, sz, 64);
		TraySave.HighRemind[7] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_15, sz, 64);
		TraySave.HighRemind[8] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_16, sz, 64);
		TraySave.HighRemind[9] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_17, sz, 64);
		TraySave.HighRemind[10] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_18, sz, 64);
		TraySave.HighRemind[11] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_19, sz, 64);
		TraySave.LowRemind[6] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_20, sz, 64);
		TraySave.LowRemind[7] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_21, sz, 64);
		TraySave.LowRemind[8] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_22, sz, 64);
		TraySave.LowRemind[9] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_23, sz, 64);
		TraySave.LowRemind[10] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT_24, sz, 64);
		TraySave.LowRemind[11] = xwtof(sz);
		GetDlgItemText(hDlg, IDC_EDIT18, TraySave.szPriceName1, 64);
		GetDlgItemText(hDlg, IDC_EDIT19, TraySave.szPriceName2, 64);
		GetDlgItemText(hDlg, IDC_EDIT37, TraySave.szPriceName3, 64);
		GetDlgItemText(hDlg, IDC_EDIT38, TraySave.szPriceName4, 64);
		GetDlgItemText(hDlg, IDC_EDIT_OKX_WEB, TraySave.szOKXWeb, 32);
		if (GetOKXPrice(TraySave.szPriceName1, TraySave.szOKXWeb, &TrayData->fLastPrice1, &TrayData->fOpenPrice1, TrayData->szLastPrice1, NULL))
			TraySave.iPriceInterface[0] = FALSE;
		else if (GetSinaPrice(TraySave.szPriceName1, &TrayData->fLastPrice1, &TrayData->fOpenPrice1, TrayData->szLastPrice1, NULL))
			TraySave.iPriceInterface[0] = TRUE;
		if (GetOKXPrice(TraySave.szPriceName2, TraySave.szOKXWeb, &TrayData->fLastPrice2, &TrayData->fOpenPrice2, TrayData->szLastPrice2, NULL))
			TraySave.iPriceInterface[1] = FALSE;
		else if (GetSinaPrice(TraySave.szPriceName2, &TrayData->fLastPrice2, &TrayData->fOpenPrice2, TrayData->szLastPrice2, NULL))
			TraySave.iPriceInterface[1] = TRUE;
		if (GetOKXPrice(TraySave.szPriceName3, TraySave.szOKXWeb, &TrayData->fLastPrice3, &TrayData->fOpenPrice3, TrayData->szLastPrice3, NULL))
			TraySave.iPriceInterface[2] = FALSE;
		else if (GetSinaPrice(TraySave.szPriceName3, &TrayData->fLastPrice3, &TrayData->fOpenPrice3, TrayData->szLastPrice3, NULL))
			TraySave.iPriceInterface[2] = TRUE;
		if (GetOKXPrice(TraySave.szPriceName4, TraySave.szOKXWeb, &TrayData->fLastPrice4, &TrayData->fOpenPrice4, TrayData->szLastPrice4, NULL))
			TraySave.iPriceInterface[3] = FALSE;
		else if (GetSinaPrice(TraySave.szPriceName4, &TrayData->fLastPrice4, &TrayData->fOpenPrice4, TrayData->szLastPrice4, NULL))
			TraySave.iPriceInterface[3] = TRUE;
		WriteReg();
		break;	
	case WM_COMMAND:
		if (LOWORD(wParam) == IDC_TWOFOUR)
		{
			RECT rc;
			GetWindowRect(hDlg, &rc);
			int x, y, w, h;
			if (lParam != 888)
			{
				if (TraySave.bTwoFour)
				{
					rc.right = (rc.right - rc.left) / 2;
				}
				else
				{
					rc.right = (rc.right - rc.left) * 2;
				}
				rc.left = 0;
				TraySave.bTwoFour = !TraySave.bTwoFour;
				WriteReg();
				SetWH();
				AdjustWindowPos();
			}
			w = rc.right-rc.left;
			h = rc.bottom - rc.top;
			RECT wrc{}, src{};
			if (!IsWindow(hTaskBar) || !GetWindowRect(hTaskBar, &wrc) || !GetScreenRectSafe(hTaskBar, &src, TRUE))
				return TRUE;
			if (wrc.bottom + h > src.bottom)
				y = wrc.top - h;
			else
				y = wrc.bottom;
			if (wrc.right - (wrc.right - wrc.left) / 2 + w / 2 > src.right)
				x = src.right - w;
			else if (wrc.right - (wrc.right - wrc.left) / 2 - w / 2 < src.left)
				x = src.left;
			else
				x = wrc.right - (wrc.right - wrc.left) / 2 - w / 2;
			SetWindowPos(hPrice, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
		}
		break;
	}
	return(INT_PTR)FALSE;
}
void ShowSelectMenu(BOOL bNet)
{
	HMENU hMenu = LoadMenu(hInst, MAKEINTRESOURCEW(IDR_MENU));
	if (!hMenu)
		return;
	HMENU subMenu = NULL;
	if (bNet)
	{
		subMenu = GetSubMenu(hMenu, 0);
		if (subMenu)
		{
			AcquireSRWLockShared(&g_networkLock);
			PIP_ADAPTER_ADDRESSES paa = piaa;
			int n = 1;
			DWORD adapterWalk = 0;
			CheckMenuRadioItem(subMenu, IDC_SELECT_ALL, IDC_SELECT_ALL + 99, IDC_SELECT_ALL, MF_BYCOMMAND);
			while (paa && adapterWalk++ < (DWORD)kMaxTrafficEntries * 4u)
			{
				if (paa->IfType != IF_TYPE_SOFTWARE_LOOPBACK && paa->IfType != IF_TYPE_TUNNEL)
				{
					if (n <= 99)
					{
						AppendMenu(subMenu, MF_BYCOMMAND, IDC_SELECT_ALL + n, paa->FriendlyName ? paa->FriendlyName : L"");
						if (paa->AdapterName && lstrcmpA(paa->AdapterName, TraySave.AdpterName) == 0)
							CheckMenuRadioItem(subMenu, IDC_SELECT_ALL, IDC_SELECT_ALL + 99, IDC_SELECT_ALL + n, MF_BYCOMMAND);
					}
					n++;
				}
				paa = paa->Next;
			}
			ReleaseSRWLockShared(&g_networkLock);
		}
	}
	else
	{
		subMenu = GetSubMenu(hMenu, 1);
		if (!subMenu)
		{
			DestroyMenu(hMenu);
			return;
		}
		WCHAR wDrive[MAX_PATH];
		DWORD dwLen = GetLogicalDriveStrings(MAX_PATH, wDrive);
		if (dwLen && dwLen < ARRAYSIZE(wDrive))
		{
			CheckMenuRadioItem(subMenu, IDC_DISK_ALL, IDC_DISK_ALL + 99, IDC_DISK_ALL, MF_BYCOMMAND);
			DWORD driver_number = dwLen / 4;
			for (DWORD nIndex = 0; nIndex < driver_number; nIndex++)
			{
				LPWSTR dName = wDrive + nIndex * 4;
				if (GetDriveType(dName) != DRIVE_CDROM)
				{
					if (GetPhysicalDriveFromPartitionLetter(dName[0]) != -1)
					{
						dName[2] = 0;
						AppendMenu(subMenu, MF_BYCOMMAND, IDC_DISK_ALL + dName[0], dName);
						if (TraySave.szDisk == dName[0])
							CheckMenuRadioItem(subMenu, IDC_DISK_ALL, IDC_DISK_ALL + 99, IDC_DISK_ALL + dName[0], MF_BYCOMMAND);
					}
				}
			}
		}
	}
	POINT point;
	GetCursorPos(&point);
	SetTimer(hTaskBar, 5, 1200, NULL);
	if (subMenu)
	{
		InsertMenu(subMenu, 0, MF_BYPOSITION | MF_STRING, kMenuSettingCommand, L"设置");
		InsertMenu(subMenu, 1, MF_BYPOSITION | MF_SEPARATOR, 0, NULL);
		SetForegroundWindow(hTaskBar);
		// A Win11 composition overlay is a top-level layered popup.  Explorer
		// does not always route TrackPopupMenu's WM_COMMAND back to that
		// dialog, so request the selected command directly and dispatch it
		// ourselves.
		UINT command = TrackPopupMenu(
			subMenu, TPM_LEFTALIGN | TPM_RETURNCMD, point.x, point.y, 0, hTaskBar, NULL);
		if (command == kMenuSettingCommand)
			OpenSetting();
		else if (command != 0 && IsWindow(hTaskBar))
			SendMessage(hTaskBar, WM_COMMAND, command, 0);
	}
	DestroyMenu(hMenu);
}
