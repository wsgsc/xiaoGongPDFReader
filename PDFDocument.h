#pragma once

#include <afxwin.h>
#include <mupdf/fitz.h>

#include <atomic>
#include <list>
#include <map>
#include <vector>

#include "SearchTypes.h"

enum ZoomMode { ZOOM_CUSTOM, ZOOM_FIT_WIDTH, ZOOM_FIT_PAGE };

enum PageLayoutMode
{
	LAYOUT_SINGLE_CONTINUOUS = 0,
	LAYOUT_TWO_PAGE_SPREAD = 1
};

enum SidebarTabMode
{
	SIDEBAR_TAB_AUTO = -1,
	SIDEBAR_TAB_OUTLINE = 0,
	SIDEBAR_TAB_THUMBNAILS = 1,
	SIDEBAR_TAB_ANNOTATIONS = 2
};

enum class PDFOpenResult { Success, PasswordRequired, InvalidPassword, Failed };

struct PageZoomState {
	ZoomMode zoomMode;
	float customZoom;
	CPoint panOffset;

	PageZoomState()
		: zoomMode(ZOOM_CUSTOM)
		, customZoom(1.0f)
		, panOffset(0, 0)
	{
	}

	PageZoomState(ZoomMode mode, float zoom, CPoint offset)
		: zoomMode(mode)
		, customZoom(zoom)
		, panOffset(offset)
	{
	}
};

struct ReadingHistoryEntry
{
	int pageNumber = 0;
	int rawScrollY = 0;
	int rawScrollX = 0;
	float pageOffsetRatioY = 0.0f;
	float pageOffsetRatioX = 0.0f;
	float capturedScale = 0.0f;
};

struct PageCacheKey {
	int pageNumber;
	int width;
	int height;
	int rotation;

	bool operator<(const PageCacheKey& other) const noexcept {
		if (pageNumber != other.pageNumber) return pageNumber < other.pageNumber;
		if (width != other.width) return width < other.width;
		if (height != other.height) return height < other.height;
		return rotation < other.rotation;
	}

	bool operator==(const PageCacheKey& other) const noexcept {
		return pageNumber == other.pageNumber &&
			width == other.width &&
			height == other.height &&
			rotation == other.rotation;
	}
};

struct PageCacheItem {
	HBITMAP hBitmap;
};

struct PageBounds {
	float x0;
	float y0;
	float width;
	float height;

	PageBounds()
		: x0(0.0f)
		, y0(0.0f)
		, width(0.0f)
		, height(0.0f)
	{
	}
};

const fz_locks_context* GetMuPDFLocksContext();
CString ToExtendedWin32Path(const CString& path);
CString NormalizeFullFilePath(const CString& path);
bool PdfPathFileExists(const CString& path);
bool CreateSiblingTempPdfFile(const CString& targetFilePath, LPCTSTR prefix, CString& outTempPath);
bool ReplaceTargetPdfFile(const CString& tempPath, const CString& targetPath);
void DeleteTempPdfFile(const CString& tempPath);

class CPDFDocument
{
public:
	CPDFDocument();
	~CPDFDocument();

	PDFOpenResult OpenDocument(const char* filename, const char* password = nullptr,
		const std::atomic<bool>* cancelled = nullptr);
	void CloseDocument();
	bool IsOpen() const { return m_doc != nullptr; }
	const std::vector<char>& GetPassword() const { return m_password; }

	CString GetFilePath() const { return m_filePath; }
	CString GetFileName() const;
	FILETIME GetLastWriteTime() const { return m_lastWriteTime; }
	void UpdateLastWriteTime();
	bool IsFileModified() const;
	int GetTotalPages() const { return m_totalPages; }

	int GetCurrentPage() const { return m_currentPage; }
	void SetCurrentPage(int page);

	ZoomMode GetZoomMode() const { return m_zoomMode; }
	float GetZoom() const { return m_zoom; }
	float GetCustomZoom() const { return m_customZoom; }
	void SetZoom(float zoom, ZoomMode mode = ZOOM_CUSTOM);
	void RestoreReadingZoom(ZoomMode mode, float customZoom, float uniformScale);
	float GetUniformScale() const { return m_uniformScale; }
	void SetUniformScale(float scale) { m_uniformScale = scale; }

	int GetPageRotation(int pageNumber);
	void SetPageRotation(int pageNumber, int rotation);
	std::map<int, int>& GetPageRotations() { return m_pageRotations; }
	bool HasNonZeroPageRotations() const;

	PageLayoutMode GetLayoutMode() const { return m_layoutMode; }
	void SetLayoutMode(PageLayoutMode mode) { m_layoutMode = mode; }

	SidebarTabMode GetSidebarTab() const { return m_sidebarTab; }
	void SetSidebarTab(SidebarTabMode mode) { m_sidebarTab = mode; }

	bool HasUnsavedAnnotations() const { return m_hasUnsavedAnnotations; }
	void SetUnsavedAnnotations(bool unsaved) { m_hasUnsavedAnnotations = unsaved; }

	bool CachePageseBounds(const std::atomic<bool>* cancelled = nullptr);
	void InvalidatePagesBoundsCache();
	bool HasPageBoundsCache() const { return m_pageBoundsCached; }
	bool GetPageBounds(int pageNumber, float& outWidth, float& outHeight) const;
	bool GetPageBaseBounds(int pageNumber, fz_rect& outBounds) const;
	float GetMaxPageWidth() const { return m_maxPageWidth; }

	void SaveCurrentPageZoomState();
	void RestorePageZoomState(int pageNumber);
	PageZoomState GetPageZoomState(int pageNumber);
	void ClearPageZoomStates() { m_pageZoomStates.clear(); }

	CPoint GetPanOffset() const { return m_panOffset; }
	void SetPanOffset(CPoint offset) { m_panOffset = offset; }
	void ResetPanOffset() { m_panOffset = CPoint(0, 0); }
	bool GetCanDrag() const { return m_canDrag; }
	void SetCanDrag(bool canDrag) { m_canDrag = canDrag; }

	int GetScrollPosition() const { return m_scrollPosition; }
	void SetScrollPosition(int pos) { m_scrollPosition = pos; }

	// 阅读跳转位置历史栈（后退 / 前进）
	void PushNavigationPoint(const ReadingHistoryEntry& entry);
	bool PopBackNavigation(const ReadingHistoryEntry& currentEntry, ReadingHistoryEntry& outTarget);
	bool PopForwardNavigation(const ReadingHistoryEntry& currentEntry, ReadingHistoryEntry& outTarget);
	bool CanNavigateBack() const { return !m_backHistory.empty(); }
	bool CanNavigateForward() const { return !m_forwardHistory.empty(); }
	void ClearNavigationHistory();
	const std::vector<ReadingHistoryEntry>& GetBackHistory() const { return m_backHistory; }
	const std::vector<ReadingHistoryEntry>& GetForwardHistory() const { return m_forwardHistory; }
	void RestoreNavigationHistory(
		std::vector<ReadingHistoryEntry> backHistory,
		std::vector<ReadingHistoryEntry> forwardHistory);

	std::map<PageCacheKey, PageCacheItem>& GetPageCache() { return m_pageCache; }
	std::list<PageCacheKey>& GetCacheOrder() { return m_cacheOrder; }
	void ClearPageCache();
	HBITMAP FindCachedThumbnail(const PageCacheKey& key);
	void PutCachedThumbnail(const PageCacheKey& key, HBITMAP hBitmap);
	void ClearThumbnailCache();
	void InvalidatePageRenderCache(int pageNumber);
	fz_display_list* GetDisplayList(int pageNumber);
	void ClearDisplayLists();

	fz_context* GetContext() const { return m_ctx; }
	fz_document* GetDocument() const { return m_doc; }

	std::vector<SearchMatch>& GetSearchMatches() { return m_searchMatches; }
	void SetSearchMatches(const std::vector<SearchMatch>& matches) { m_searchMatches = matches; }
	int GetCurrentMatchIndex() const { return m_currentMatchIndex; }
	void SetCurrentMatchIndex(int index) { m_currentMatchIndex = index; }
	CString GetSearchKeyword() const { return m_searchKeyword; }
	void SetSearchKeyword(const CString& keyword) { m_searchKeyword = keyword; }

private:
	void RecalculateMaxPageWidth();

	fz_context* m_ctx;
	fz_document* m_doc;

	CString m_filePath;
	std::vector<char> m_password;
	int m_totalPages;

	int m_currentPage;
	float m_zoom;
	ZoomMode m_zoomMode;
	float m_customZoom;
	float m_uniformScale;

	std::map<int, int> m_pageRotations;
	PageLayoutMode m_layoutMode;
	SidebarTabMode m_sidebarTab;
	bool m_hasUnsavedAnnotations;

	std::vector<PageBounds> m_pageBoundsCache;
	bool m_pageBoundsCached;
	float m_maxPageWidth;

	std::map<int, PageZoomState> m_pageZoomStates;

	CPoint m_panOffset;
	bool m_canDrag;

	std::map<PageCacheKey, PageCacheItem> m_pageCache;
	std::list<PageCacheKey> m_cacheOrder;
	static const int CACHE_LIMIT = 50;
	std::map<PageCacheKey, PageCacheItem> m_thumbnailCache;
	std::list<PageCacheKey> m_thumbnailCacheOrder;
	static const int THUMBNAIL_CACHE_LIMIT = 100;
	std::map<int, fz_display_list*> m_displayLists;
	std::list<int> m_displayListOrder;
	static const int DISPLAY_LIST_LIMIT = 24;

	std::vector<SearchMatch> m_searchMatches;
	int m_currentMatchIndex;
	CString m_searchKeyword;

	int m_scrollPosition;
	static const size_t MAX_NAVIGATION_HISTORY = 64;
	std::vector<ReadingHistoryEntry> m_backHistory;
	std::vector<ReadingHistoryEntry> m_forwardHistory;

	FILETIME m_lastWriteTime;
};
