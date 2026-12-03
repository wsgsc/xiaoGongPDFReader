#pragma once

#include <afxwin.h>
#include <mupdf/fitz.h>

#include <atomic>
#include <list>
#include <map>
#include <memory>
#include <utility>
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

enum class PageRenderTheme : unsigned char
{
	Normal = 0,
	SmartNight = 1,
	DarkSoft = 2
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
	int pageNumber = 0;
	int width = 0;
	int height = 0;
	int rotation = 0;
	unsigned char theme = 0;

	bool operator<(const PageCacheKey& other) const noexcept {
		if (pageNumber != other.pageNumber) return pageNumber < other.pageNumber;
		if (width != other.width) return width < other.width;
		if (height != other.height) return height < other.height;
		if (rotation != other.rotation) return rotation < other.rotation;
		return theme < other.theme;
	}

	bool operator==(const PageCacheKey& other) const noexcept {
		return pageNumber == other.pageNumber &&
			width == other.width &&
			height == other.height &&
			rotation == other.rotation &&
			theme == other.theme;
	}
};

struct PageCacheItem {
	HBITMAP hBitmap = nullptr;
	size_t byteSize = 0;
	std::list<PageCacheKey>::iterator orderIt;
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

// 后台只读取独立的源描述，不持有 CPDFDocument 或 UI 的裸指针。
struct PDFRenderSource
{
	PDFRenderSource() = default;
	PDFRenderSource(const PDFRenderSource&) = delete;
	PDFRenderSource& operator=(const PDFRenderSource&) = delete;
	ULONGLONG generation = 0;
	HANDLE hFile = INVALID_HANDLE_VALUE;
	std::vector<char> password;
	std::shared_ptr<const std::vector<unsigned char>> snapshot;
	~PDFRenderSource()
	{
		if (hFile != INVALID_HANDLE_VALUE)
			::CloseHandle(hFile);
		if (!password.empty())
			SecureZeroMemory(password.data(), password.size());
	}
};

const fz_locks_context* GetMuPDFLocksContext();
CString ToExtendedWin32Path(const CString& path);
CString NormalizeFullFilePath(const CString& path);
bool PdfPathFileExists(const CString& path);
bool CreateSiblingTempPdfFile(const CString& targetFilePath, LPCTSTR prefix, CString& outTempPath);
bool ReplaceTargetPdfFile(const CString& tempPath, const CString& targetPath);
void DeleteTempPdfFile(const CString& tempPath);

// 智能夜间模式与深色柔和滤镜像素处理（保留彩色图表/照片色相，仅在进入缓存时执行一次）
void ApplySmartNightFilterToBgra(BYTE* pBits, int width, int height, int stride);
void ApplyDarkSoftFilterToBgra(BYTE* pBits, int width, int height, int stride);

class CPDFDocument
{
public:
#ifdef _WIN64
	static constexpr size_t DEFAULT_PAGE_CACHE_BUDGET = 128u * 1024u * 1024u;
	static constexpr int CACHE_LIMIT = 50;
	static constexpr int THUMBNAIL_CACHE_LIMIT = 100;
	static constexpr int DISPLAY_LIST_LIMIT = 24;
#else
	static constexpr size_t DEFAULT_PAGE_CACHE_BUDGET = 48u * 1024u * 1024u;
	static constexpr int CACHE_LIMIT = 24;
	static constexpr int THUMBNAIL_CACHE_LIMIT = 60;
	static constexpr int DISPLAY_LIST_LIMIT = 12;
#endif
	// 单页最多占缓存预算的四分之一，避免高倍率整页位图挤占全部缓存。
	static constexpr size_t MAX_PAGE_BITMAP_BYTES = DEFAULT_PAGE_CACHE_BUDGET / 4;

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

	int GetPageRotation(int pageNumber) const;
	void SetPageRotation(int pageNumber, int rotation);
	std::map<int, int>& GetPageRotations() { return m_pageRotations; }
	const std::map<int, int>& GetPageRotations() const { return m_pageRotations; }
	bool HasNonZeroPageRotations() const;

	PageLayoutMode GetLayoutMode() const { return m_layoutMode; }
	void SetLayoutMode(PageLayoutMode mode) { m_layoutMode = mode; }

	SidebarTabMode GetSidebarTab() const { return m_sidebarTab; }
	void SetSidebarTab(SidebarTabMode mode) { m_sidebarTab = mode; }

	bool HasUnsavedAnnotations() const { return m_hasUnsavedAnnotations; }
	void SetUnsavedAnnotations(bool unsaved) { m_hasUnsavedAnnotations = unsaved; }

	bool CachePagesBounds(const std::atomic<bool>* cancelled = nullptr);
	void InvalidatePagesBoundsCache();
	bool HasPageBoundsCache() const { return m_pageBoundsCached; }
	bool GetPageBounds(int pageNumber, float& outWidth, float& outHeight) const;
	bool GetPageBaseBounds(int pageNumber, fz_rect& outBounds) const;
	float GetMaxPageWidth() const { return m_maxPageWidth; }

	void SaveCurrentPageZoomState();
	void RestorePageZoomState(int pageNumber);
	PageZoomState GetPageZoomState(int pageNumber) const;
	void ClearPageZoomStates() { m_pageZoomStates.clear(); }

	CPoint GetPanOffset() const { return m_panOffset; }
	void SetPanOffset(CPoint offset) { m_panOffset = offset; }
	void ResetPanOffset() { m_panOffset = CPoint(0, 0); }
	bool GetCanDrag() const { return m_canDrag; }
	void SetCanDrag(bool canDrag) { m_canDrag = canDrag; }

	int GetScrollPosition() const { return m_scrollPosition; }
	void SetScrollPosition(int pos) { m_scrollPosition = pos; }
	int GetHorizontalScrollPosition() const { return m_scrollPositionH; }
	void SetHorizontalScrollPosition(int pos) { m_scrollPositionH = pos; }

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

	// O(1) 页面位图与缩略图 LRU 缓存
	HBITMAP FindCachedPageBitmap(const PageCacheKey& key);
	bool HasCachedPageBitmap(const PageCacheKey& key) const;
	// 成功时接管位图；失败时调用方仍负责释放。
	bool PutCachedPageBitmap(const PageCacheKey& key, HBITMAP hBitmap, size_t byteSize = 0,
		size_t maxBytes = DEFAULT_PAGE_CACHE_BUDGET, size_t maxEntries = CACHE_LIMIT);
	size_t GetPageCacheBytes() const { return m_pageCacheBytes; }
	void ClearPageCache();

	HBITMAP FindCachedThumbnail(const PageCacheKey& key);
	void PutCachedThumbnail(const PageCacheKey& key, HBITMAP hBitmap, size_t byteSize = 0);
	void ClearThumbnailCache();

	void InvalidatePageRenderCache(int pageNumber, bool contentChanged = true);
	ULONGLONG GetRenderGeneration() const { return m_renderGeneration; }
	std::shared_ptr<const PDFRenderSource> GetRenderSource();
	fz_display_list* GetDisplayList(int pageNumber);
	void ClearDisplayLists();

	// 多标签页非活动文档缓存回收（保留 m_pageBoundsCache 以支持切回秒级重绘）
	void TouchActive();
	ULONGLONG GetLastActiveTick() const { return m_lastActiveTick; }
	bool HasInactiveEvictableResources() const;
	void TrimInactiveCaches(bool trimThumbnails = false);

	fz_context* GetContext() const { return m_ctx; }
	fz_document* GetDocument() const { return m_doc; }

	std::vector<SearchMatch>& GetSearchMatches() { return m_searchMatches; }
	const std::vector<SearchMatch>& GetSearchMatches() const { return m_searchMatches; }
	void SetSearchMatches(std::vector<SearchMatch> matches);
	const std::vector<std::vector<int>>& GetSearchMatchesByPage() const { return m_searchMatchesByPage; }
	void RebuildSearchMatchPageIndex();
	int GetCurrentMatchIndex() const { return m_currentMatchIndex; }
	void SetCurrentMatchIndex(int index) { m_currentMatchIndex = index; }
	CString GetSearchKeyword() const { return m_searchKeyword; }
	void SetSearchKeyword(const CString& keyword) { m_searchKeyword = keyword; }
	void ClearSearchState();

private:
	void RecalculateMaxPageWidth();
	static size_t QueryBitmapBytes(HBITMAP hBitmap);

	fz_context* m_ctx;
	fz_document* m_doc;
	HANDLE m_renderFile = INVALID_HANDLE_VALUE;
	ULONGLONG m_renderGeneration = 0;
	bool m_renderSnapshotRequired = false;
	bool m_renderSourceFailed = false;
	std::shared_ptr<const std::vector<unsigned char>> m_renderSnapshot;
	std::shared_ptr<const PDFRenderSource> m_renderSource;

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
	size_t m_pageCacheBytes;

	std::map<PageCacheKey, PageCacheItem> m_thumbnailCache;
	std::list<PageCacheKey> m_thumbnailCacheOrder;
	size_t m_thumbnailCacheBytes;

	std::map<int, std::pair<fz_display_list*, std::list<int>::iterator>> m_displayLists;
	std::list<int> m_displayListOrder;
	bool m_storeDirty;
	ULONGLONG m_lastActiveTick;

	std::vector<SearchMatch> m_searchMatches;
	std::vector<std::vector<int>> m_searchMatchesByPage;
	int m_currentMatchIndex;
	CString m_searchKeyword;

	int m_scrollPosition;
	int m_scrollPositionH;
	static const size_t MAX_NAVIGATION_HISTORY = 64;
	std::vector<ReadingHistoryEntry> m_backHistory;
	std::vector<ReadingHistoryEntry> m_forwardHistory;

	FILETIME m_lastWriteTime;
};
