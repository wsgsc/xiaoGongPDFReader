// ReadingSessionStore.h: 注册表阅读状态、打开标签页、最近文件与窗口布局持久化存储
//

#pragma once

#include <afxwin.h>
#include <vector>
#include "PDFDocument.h"

class CReadingSessionStore
{
public:
	static constexpr int MAX_RECENT_FILES = 10;

	CReadingSessionStore() = default;

	static CString ReadingStateKey(const CString& filePath);
	static int QuerySavedPage(const CString& filePath);
	static void SaveReadingPosition(const CPDFDocument* pDoc);
	static void RestoreReadingPosition(CPDFDocument* pDoc);
	static void ClearSavedRotations(const CString& filePath);

	static void SaveOpenTabs(const std::vector<CPDFDocument*>& documents, int activeDocIndex);
	static void LoadOpenTabs(std::vector<CString>& outPaths, CString& outActivePath);

	static CRect ClampWindowRectToConnectedMonitors(
		const CRect& savedRect, int minWidth, int minHeight, int titleBarHeight);
	static void SaveWindowPlacement(HWND hWnd, bool isFullscreen, bool wasMaximized,
		const CRect& lastNormalRect, int minWidth, int minHeight);
	static bool RestoreWindowPlacement(HWND hWnd, CRect& inOutLastNormalRect,
		int minWidth, int minHeight, int titleBarHeight);

	void LoadRecentFiles();
	void SaveRecentFiles() const;
	void AddRecentFile(const CString& filePath);
	bool RemoveRecentFileAt(int index);
	bool ClearRecentFiles();
	const std::vector<CString>& GetRecentFiles() const { return m_recentFiles; }

private:
	std::vector<CString> m_recentFiles;
};
