// ReadingSessionStore.cpp: 注册表阅读状态、打开标签页、最近文件与窗口布局持久化存储实现
//

#include "pch.h"
#include "framework.h"
#include <atlbase.h>
#include <algorithm>
#include "ReadingSessionStore.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{
	struct MonitorEnumContext
	{
		CRect targetRect;
		CRect bestWorkRect{ 0, 0, 0, 0 };
		long long bestOverlapArea = 0;
		bool hasMonitor = false;
	};

	BOOL CALLBACK FindBestMonitorEnumProc(HMONITOR hMonitor, HDC, LPRECT, LPARAM dwData)
	{
		MonitorEnumContext* pCtx = reinterpret_cast<MonitorEnumContext*>(dwData);
		MONITORINFO mi = { sizeof(MONITORINFO) };
		if (!::GetMonitorInfo(hMonitor, &mi))
			return TRUE;

		CRect workRect(mi.rcWork);
		CRect inter;
		long long area = 0;
		if (inter.IntersectRect(&pCtx->targetRect, &workRect))
		{
			area = static_cast<long long>(inter.Width()) * static_cast<long long>(inter.Height());
		}

		if (!pCtx->hasMonitor || area > pCtx->bestOverlapArea)
		{
			pCtx->hasMonitor = true;
			pCtx->bestOverlapArea = area;
			pCtx->bestWorkRect = workRect;
		}
		return TRUE;
	}
}

CString CReadingSessionStore::ReadingStateKey(const CString& filePath)
{
	CString normalized = NormalizeFullFilePath(filePath);
	normalized.MakeLower();
	ULONGLONG hash = 14695981039346656037ULL;
	for (int i = 0; i < normalized.GetLength(); ++i)
	{
		hash ^= static_cast<ULONGLONG>(normalized[i]);
		hash *= 1099511628211ULL;
	}
	CString key;
	key.Format(_T("%016I64X"), hash);
	return key;
}

int CReadingSessionStore::QuerySavedPage(const CString& filePath)
{
	CWinApp* pApp = AfxGetApp();
	if (!pApp || filePath.IsEmpty())
		return -1;
	const CString key = ReadingStateKey(filePath);
	return static_cast<int>(pApp->GetProfileInt(_T("ReadingPosition"), key + _T("_Page"), -1));
}

void CReadingSessionStore::SaveReadingPosition(const CPDFDocument* pDoc)
{
	if (!pDoc || pDoc->GetFilePath().IsEmpty())
		return;
	CWinApp* pApp = AfxGetApp();
	if (!pApp)
		return;

	const CString key = ReadingStateKey(pDoc->GetFilePath());
	pApp->WriteProfileInt(_T("ReadingPosition"), key + _T("_Page"),
		pDoc->GetCurrentPage());
	pApp->WriteProfileInt(_T("ReadingPosition"), key + _T("_Scroll"),
		pDoc->GetScrollPosition());
	pApp->WriteProfileInt(_T("ReadingPosition"), key + _T("_ScrollH"),
		pDoc->GetHorizontalScrollPosition());
	pApp->WriteProfileInt(_T("ReadingPosition"), key + _T("_Mode"),
		pDoc->GetZoomMode());
	pApp->WriteProfileInt(_T("ReadingPosition"), key + _T("_Zoom"),
		static_cast<int>(pDoc->GetCustomZoom() * 10000.0f));
	pApp->WriteProfileInt(_T("ReadingPosition"), key + _T("_Scale"),
		static_cast<int>(pDoc->GetUniformScale() * 10000.0f));
	pApp->WriteProfileInt(_T("ReadingPosition"), key + _T("_Layout"),
		static_cast<int>(pDoc->GetLayoutMode()));

	// 持久化单页旋转角度（格式："0:90,3:270"），下次打开自动恢复
	CString rotSerialized;
	for (const auto& rotPair : pDoc->GetPageRotations())
	{
		const int pageIdx = rotPair.first;
		const int normDeg = ((rotPair.second % 360) + 360) % 360;
		if (pageIdx >= 0 && normDeg != 0)
		{
			CString item;
			item.Format(rotSerialized.IsEmpty() ? _T("%d:%d") : _T(",%d:%d"), pageIdx, normDeg);
			rotSerialized += item;
		}
	}
	pApp->WriteProfileString(_T("ReadingPosition"), key + _T("_Rotations"), rotSerialized);
}

void CReadingSessionStore::ClearSavedRotations(const CString& filePath)
{
	CWinApp* pApp = AfxGetApp();
	if (!pApp || filePath.IsEmpty())
		return;
	pApp->WriteProfileString(_T("ReadingPosition"),
		ReadingStateKey(filePath) + _T("_Rotations"), _T(""));
}

void CReadingSessionStore::RestoreReadingPosition(CPDFDocument* pDoc)
{
	if (!pDoc || pDoc->GetFilePath().IsEmpty())
		return;
	CWinApp* pApp = AfxGetApp();
	if (!pApp)
		return;

	const CString key = ReadingStateKey(pDoc->GetFilePath());

	int layoutMode = static_cast<int>(pApp->GetProfileInt(_T("ReadingPosition"),
		key + _T("_Layout"), LAYOUT_SINGLE_CONTINUOUS));
	if (layoutMode != LAYOUT_SINGLE_CONTINUOUS && layoutMode != LAYOUT_TWO_PAGE_SPREAD)
		layoutMode = LAYOUT_SINGLE_CONTINUOUS;
	pDoc->SetLayoutMode(static_cast<PageLayoutMode>(layoutMode));

	CString rotSerialized = pApp->GetProfileString(_T("ReadingPosition"), key + _T("_Rotations"));
	if (!rotSerialized.IsEmpty())
	{
		int tokenPos = 0;
		CString token = rotSerialized.Tokenize(_T(","), tokenPos);
		while (!token.IsEmpty())
		{
			const int colon = token.Find(_T(':'));
			if (colon > 0)
			{
				const int pageIdx = _ttoi(token.Left(colon));
				const int deg = ((_ttoi(token.Mid(colon + 1)) % 360) + 360) % 360;
				if (pageIdx >= 0 && pageIdx < pDoc->GetTotalPages() &&
					(deg == 90 || deg == 180 || deg == 270))
				{
					pDoc->SetPageRotation(pageIdx, deg);
				}
			}
			token = rotSerialized.Tokenize(_T(","), tokenPos);
		}
	}

	const int page = static_cast<int>(pApp->GetProfileInt(_T("ReadingPosition"),
		key + _T("_Page"), -1));
	if (page < 0 || page >= pDoc->GetTotalPages())
		return;

	pDoc->SetCurrentPage(page);
	pDoc->SetScrollPosition(static_cast<int>(pApp->GetProfileInt(
		_T("ReadingPosition"), key + _T("_Scroll"), 0)));
	pDoc->SetHorizontalScrollPosition(max(0, static_cast<int>(pApp->GetProfileInt(
		_T("ReadingPosition"), key + _T("_ScrollH"), 0))));

	int mode = static_cast<int>(pApp->GetProfileInt(_T("ReadingPosition"),
		key + _T("_Mode"), ZOOM_CUSTOM));
	if (mode < ZOOM_CUSTOM || mode > ZOOM_FIT_PAGE)
		mode = ZOOM_CUSTOM;
	const float zoom = pApp->GetProfileInt(_T("ReadingPosition"),
		key + _T("_Zoom"), 10000) / 10000.0f;
	const float scale = pApp->GetProfileInt(_T("ReadingPosition"),
		key + _T("_Scale"), 0) / 10000.0f;
	if (zoom > 0.0f && zoom <= 20.0f && scale >= 0.0f && scale <= 20.0f)
		pDoc->RestoreReadingZoom(static_cast<ZoomMode>(mode), zoom, scale);
}

void CReadingSessionStore::SaveOpenTabs(
	const std::vector<CPDFDocument*>& documents, int activeDocIndex)
{
	CWinApp* pApp = AfxGetApp();
	if (!pApp)
		return;

	const int count = static_cast<int>(documents.size());
	for (int i = 0; i < count; ++i)
	{
		CString key;
		key.Format(_T("File%d"), i);
		pApp->WriteProfileString(_T("OpenTabs"), key,
			documents[i] ? documents[i]->GetFilePath() : CString());
	}
	pApp->WriteProfileInt(_T("OpenTabs"), _T("Active"), activeDocIndex);
	pApp->WriteProfileInt(_T("OpenTabs"), _T("Count"), count);
}

void CReadingSessionStore::LoadOpenTabs(
	std::vector<CString>& outPaths, CString& outActivePath)
{
	outPaths.clear();
	outActivePath.Empty();

	CWinApp* pApp = AfxGetApp();
	if (!pApp)
		return;

	const int count = min(1000, static_cast<int>(pApp->GetProfileInt(
		_T("OpenTabs"), _T("Count"), 0)));
	const int active = static_cast<int>(pApp->GetProfileInt(
		_T("OpenTabs"), _T("Active"), -1));
	for (int i = 0; i < count; ++i)
	{
		CString key;
		key.Format(_T("File%d"), i);
		CString path = pApp->GetProfileString(_T("OpenTabs"), key);
		if (i == active)
			outActivePath = path;
		if (!path.IsEmpty() && PdfPathFileExists(path))
			outPaths.push_back(path);
	}
}

CRect CReadingSessionStore::ClampWindowRectToConnectedMonitors(
	const CRect& savedRect, int minWidth, int minHeight, int titleBarHeight)
{
	int width = max(minWidth, savedRect.Width());
	int height = max(minHeight, savedRect.Height());

	MonitorEnumContext enumCtx;
	enumCtx.targetRect = savedRect;
	::EnumDisplayMonitors(nullptr, nullptr, FindBestMonitorEnumProc,
		reinterpret_cast<LPARAM>(&enumCtx));

	CRect primaryWork(0, 0, ::GetSystemMetrics(SM_CXSCREEN), ::GetSystemMetrics(SM_CYSCREEN));
	::SystemParametersInfo(SPI_GETWORKAREA, 0, &primaryWork, 0);
	HMONITOR hPrimary = ::MonitorFromPoint(CPoint(0, 0), MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO primaryInfo = { sizeof(MONITORINFO) };
	if (hPrimary && ::GetMonitorInfo(hPrimary, &primaryInfo))
		primaryWork = primaryInfo.rcWork;

	const long long minVisibleOverlapArea = 120LL * max(32, titleBarHeight);
	if (!enumCtx.hasMonitor || enumCtx.bestOverlapArea < minVisibleOverlapArea)
	{
		width = min(width, max(minWidth, primaryWork.Width()));
		height = min(height, max(minHeight, primaryWork.Height()));
		const int left = primaryWork.left + max(0, (primaryWork.Width() - width) / 2);
		const int top = primaryWork.top + max(0, (primaryWork.Height() - height) / 2);
		return CRect(left, top, left + width, top + height);
	}

	const CRect& work = enumCtx.bestWorkRect;
	width = min(width, max(minWidth, work.Width()));
	height = min(height, max(minHeight, work.Height()));
	const int maxLeft = max(static_cast<int>(work.left), static_cast<int>(work.right) - width);
	const int maxTop = max(static_cast<int>(work.top), static_cast<int>(work.bottom) - height);
	const int left = max(static_cast<int>(work.left), min(static_cast<int>(savedRect.left), maxLeft));
	const int top = max(static_cast<int>(work.top), min(static_cast<int>(savedRect.top), maxTop));
	return CRect(left, top, left + width, top + height);
}

void CReadingSessionStore::SaveWindowPlacement(HWND hWnd, bool isFullscreen,
	bool wasMaximized, const CRect& lastNormalRect, int minWidth, int minHeight)
{
	if (!hWnd || !::IsWindow(hWnd))
		return;

	WINDOWPLACEMENT wp = { sizeof(WINDOWPLACEMENT) };
	const BOOL gotWp = ::GetWindowPlacement(hWnd, &wp);

	bool isMaximized = false;
	if (isFullscreen)
		isMaximized = wasMaximized;
	else if (::IsIconic(hWnd))
		isMaximized = gotWp && ((wp.flags & WPF_RESTORETOMAXIMIZED) != 0);
	else
		isMaximized = (::IsZoomed(hWnd) != FALSE);

	CRect normalRect = lastNormalRect;
	if (!isFullscreen && !::IsIconic(hWnd) && !isMaximized)
	{
		CRect curRect;
		::GetWindowRect(hWnd, &curRect);
		if (curRect.Width() >= minWidth && curRect.Height() >= minHeight)
			normalRect = curRect;
	}
	else if ((normalRect.Width() < minWidth || normalRect.Height() < minHeight) && gotWp)
	{
		normalRect = CRect(wp.rcNormalPosition);
	}

	if (normalRect.Width() < minWidth || normalRect.Height() < minHeight)
		return;

	CWinApp* pApp = AfxGetApp();
	if (!pApp)
		return;
	pApp->WriteProfileInt(_T("WindowPlacement"), _T("Saved"), 1);
	pApp->WriteProfileInt(_T("WindowPlacement"), _T("Left"), normalRect.left);
	pApp->WriteProfileInt(_T("WindowPlacement"), _T("Top"), normalRect.top);
	pApp->WriteProfileInt(_T("WindowPlacement"), _T("Right"), normalRect.right);
	pApp->WriteProfileInt(_T("WindowPlacement"), _T("Bottom"), normalRect.bottom);
	pApp->WriteProfileInt(_T("WindowPlacement"), _T("Maximized"), isMaximized ? 1 : 0);
}

bool CReadingSessionStore::RestoreWindowPlacement(HWND hWnd, CRect& inOutLastNormalRect,
	int minWidth, int minHeight, int titleBarHeight)
{
	if (!hWnd || !::IsWindow(hWnd))
		return false;

	CRect initialRect;
	::GetWindowRect(hWnd, &initialRect);
	inOutLastNormalRect = ClampWindowRectToConnectedMonitors(
		initialRect, minWidth, minHeight, titleBarHeight);

	CWinApp* pApp = AfxGetApp();
	const bool hasSaved = pApp &&
		(pApp->GetProfileInt(_T("WindowPlacement"), _T("Saved"), 0) != 0);
	if (!hasSaved)
	{
		if (initialRect != inOutLastNormalRect)
		{
			::SetWindowPos(hWnd, nullptr,
				inOutLastNormalRect.left, inOutLastNormalRect.top,
				inOutLastNormalRect.Width(), inOutLastNormalRect.Height(),
				SWP_NOZORDER | SWP_NOACTIVATE);
		}
		return false;
	}

	const int left = static_cast<int>(pApp->GetProfileInt(
		_T("WindowPlacement"), _T("Left"), inOutLastNormalRect.left));
	const int top = static_cast<int>(pApp->GetProfileInt(
		_T("WindowPlacement"), _T("Top"), inOutLastNormalRect.top));
	const int right = static_cast<int>(pApp->GetProfileInt(
		_T("WindowPlacement"), _T("Right"), inOutLastNormalRect.right));
	const int bottom = static_cast<int>(pApp->GetProfileInt(
		_T("WindowPlacement"), _T("Bottom"), inOutLastNormalRect.bottom));
	const bool savedMaximized = (pApp->GetProfileInt(
		_T("WindowPlacement"), _T("Maximized"), 0) != 0);

	CRect savedRect(left, top, right, bottom);
	if (savedRect.Width() >= 100 && savedRect.Height() >= 100 &&
		savedRect.Width() <= 32768 && savedRect.Height() <= 32768)
	{
		inOutLastNormalRect = ClampWindowRectToConnectedMonitors(
			savedRect, minWidth, minHeight, titleBarHeight);
	}

	::SetWindowPos(hWnd, nullptr,
		inOutLastNormalRect.left, inOutLastNormalRect.top,
		inOutLastNormalRect.Width(), inOutLastNormalRect.Height(),
		SWP_NOZORDER | SWP_NOACTIVATE);

	if (savedMaximized)
		::ShowWindow(hWnd, SW_MAXIMIZE);
	return savedMaximized;
}

void CReadingSessionStore::LoadRecentFiles()
{
	m_recentFiles.clear();

	CRegKey regKey;
	const LONG result = regKey.Open(HKEY_CURRENT_USER, _T("Software\\XiaoGongPDF\\RecentFiles"), KEY_READ);
	if (result == ERROR_SUCCESS)
	{
		bool skippedMissing = false;
		for (int i = 0; i < MAX_RECENT_FILES; ++i)
		{
			CString valueName;
			valueName.Format(_T("File%d"), i);

			ULONG charCount = 0;
			if (regKey.QueryStringValue(valueName, nullptr, &charCount) == ERROR_SUCCESS &&
				charCount > 1 && charCount <= 32768)
			{
				std::vector<TCHAR> filePathBuf(static_cast<size_t>(charCount) + 1, _T('\0'));
				ULONG readChars = charCount + 1;
				if (regKey.QueryStringValue(valueName, filePathBuf.data(), &readChars) == ERROR_SUCCESS &&
					filePathBuf[0] != _T('\0'))
				{
					CString fullRecentPath(filePathBuf.data());
					if (PdfPathFileExists(fullRecentPath))
						m_recentFiles.push_back(fullRecentPath);
					else
						skippedMissing = true;
				}
			}
		}

		regKey.Close();
		if (skippedMissing)
			SaveRecentFiles();
	}
}

void CReadingSessionStore::SaveRecentFiles() const
{
	CRegKey regKey;
	const LONG result = regKey.Create(HKEY_CURRENT_USER, _T("Software\\XiaoGongPDF\\RecentFiles"));
	if (result == ERROR_SUCCESS)
	{
		const int count = min(static_cast<int>(m_recentFiles.size()), MAX_RECENT_FILES);
		for (int i = 0; i < count; ++i)
		{
			CString valueName;
			valueName.Format(_T("File%d"), i);
			regKey.SetStringValue(valueName, m_recentFiles[i]);
		}
		for (int i = count; i < MAX_RECENT_FILES; ++i)
		{
			CString valueName;
			valueName.Format(_T("File%d"), i);
			regKey.DeleteValue(valueName);
		}
		regKey.Close();
	}
}

void CReadingSessionStore::AddRecentFile(const CString& filePath)
{
	for (auto it = m_recentFiles.begin(); it != m_recentFiles.end(); ++it)
	{
		if (it->CompareNoCase(filePath) == 0)
		{
			m_recentFiles.erase(it);
			break;
		}
	}

	m_recentFiles.insert(m_recentFiles.begin(), filePath);
	if (static_cast<int>(m_recentFiles.size()) > MAX_RECENT_FILES)
		m_recentFiles.resize(MAX_RECENT_FILES);

	SaveRecentFiles();
}

bool CReadingSessionStore::RemoveRecentFileAt(int index)
{
	if (index < 0 || index >= static_cast<int>(m_recentFiles.size()))
		return false;

	m_recentFiles.erase(m_recentFiles.begin() + index);
	SaveRecentFiles();
	return true;
}

bool CReadingSessionStore::ClearRecentFiles()
{
	if (m_recentFiles.empty())
		return false;

	m_recentFiles.clear();
	SaveRecentFiles();
	return true;
}
