// DpiHelper.h: Per-Monitor DPI V2 动态缩放与系统度量兼容辅助工具
//

#pragma once

#include <afxwin.h>

constexpr UINT XGP_BASE_DPI = 96u;

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

namespace DpiDetail
{
	using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
	using GetDpiForSystemFn = UINT(WINAPI*)();
	using GetSystemMetricsForDpiFn = int(WINAPI*)(int, UINT);
	using AdjustWindowRectExForDpiFn = BOOL(WINAPI*)(LPRECT, DWORD, BOOL, DWORD, UINT);
	using SetProcessDpiAwarenessContextFn = BOOL(WINAPI*)(HANDLE);

	inline HMODULE User32Module()
	{
		static HMODULE s_hUser32 = ::GetModuleHandle(_T("user32.dll"));
		return s_hUser32;
	}

	inline GetDpiForWindowFn FnGetDpiForWindow()
	{
		static auto s_fn = reinterpret_cast<GetDpiForWindowFn>(
			User32Module() ? ::GetProcAddress(User32Module(), "GetDpiForWindow") : nullptr);
		return s_fn;
	}

	inline GetDpiForSystemFn FnGetDpiForSystem()
	{
		static auto s_fn = reinterpret_cast<GetDpiForSystemFn>(
			User32Module() ? ::GetProcAddress(User32Module(), "GetDpiForSystem") : nullptr);
		return s_fn;
	}

	inline GetSystemMetricsForDpiFn FnGetSystemMetricsForDpi()
	{
		static auto s_fn = reinterpret_cast<GetSystemMetricsForDpiFn>(
			User32Module() ? ::GetProcAddress(User32Module(), "GetSystemMetricsForDpi") : nullptr);
		return s_fn;
	}

	inline AdjustWindowRectExForDpiFn FnAdjustWindowRectExForDpi()
	{
		static auto s_fn = reinterpret_cast<AdjustWindowRectExForDpiFn>(
			User32Module() ? ::GetProcAddress(User32Module(), "AdjustWindowRectExForDpi") : nullptr);
		return s_fn;
	}
}

// 进程启动早期兜底启用 Per-Monitor V2 DPI 感知（配合清单声明双保险）
inline void EnablePerMonitorDpiAwarenessFallback()
{
	HMODULE hUser32 = DpiDetail::User32Module();
	if (!hUser32)
		return;

	auto fnSetCtx = reinterpret_cast<DpiDetail::SetProcessDpiAwarenessContextFn>(
		::GetProcAddress(hUser32, "SetProcessDpiAwarenessContext"));
	if (fnSetCtx)
	{
		// DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = ((DPI_AWARENESS_CONTEXT)-4)
		if (fnSetCtx(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-4))))
			return;
		// DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE = ((DPI_AWARENESS_CONTEXT)-3)
		fnSetCtx(reinterpret_cast<HANDLE>(static_cast<INT_PTR>(-3)));
	}
}

inline UINT GetSystemDpiCompat()
{
	if (auto fn = DpiDetail::FnGetDpiForSystem())
	{
		const UINT dpi = fn();
		if (dpi > 0)
			return dpi;
	}

	HDC hScreenDC = ::GetDC(nullptr);
	UINT dpi = XGP_BASE_DPI;
	if (hScreenDC)
	{
		const int logPx = ::GetDeviceCaps(hScreenDC, LOGPIXELSX);
		if (logPx > 0)
			dpi = static_cast<UINT>(logPx);
		::ReleaseDC(nullptr, hScreenDC);
	}
	return dpi;
}

inline UINT GetDpiForHwnd(HWND hWnd)
{
	if (hWnd && ::IsWindow(hWnd))
	{
		if (auto fn = DpiDetail::FnGetDpiForWindow())
		{
			const UINT dpi = fn(hWnd);
			if (dpi > 0)
				return dpi;
		}
	}
	return GetSystemDpiCompat();
}

inline int DpiScale(int px, UINT dpi)
{
	if (px == 0)
		return 0;
	const int safeDpi = static_cast<int>(dpi > 0 ? dpi : XGP_BASE_DPI);
	const int scaled = ::MulDiv(px, safeDpi, static_cast<int>(XGP_BASE_DPI));
	if (scaled == 0)
		return (px > 0) ? 1 : -1;
	return scaled;
}

inline float DpiScaleF(float px, UINT dpi)
{
	const float safeDpi = static_cast<float>(dpi > 0 ? dpi : XGP_BASE_DPI);
	return px * (safeDpi / static_cast<float>(XGP_BASE_DPI));
}

inline int DpiScaleForWnd(HWND hWnd, int px)
{
	return DpiScale(px, GetDpiForHwnd(hWnd));
}

inline int GetSystemMetricsForDpiCompat(int nIndex, UINT dpi)
{
	const UINT safeDpi = (dpi > 0) ? dpi : XGP_BASE_DPI;
	if (auto fn = DpiDetail::FnGetSystemMetricsForDpi())
		return fn(nIndex, safeDpi);
	return DpiScale(::GetSystemMetrics(nIndex), safeDpi);
}

inline BOOL AdjustWindowRectExForDpiCompat(
	LPRECT lpRect, DWORD dwStyle, BOOL bMenu, DWORD dwExStyle, UINT dpi)
{
	const UINT safeDpi = (dpi > 0) ? dpi : XGP_BASE_DPI;
	if (auto fn = DpiDetail::FnAdjustWindowRectExForDpi())
		return fn(lpRect, dwStyle, bMenu, dwExStyle, safeDpi);
	return ::AdjustWindowRectEx(lpRect, dwStyle, bMenu, dwExStyle);
}
