#include "pch.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mupdf/pdf.h>
#include "PDFDocument.h"

namespace
{
	std::atomic<ULONGLONG> s_nextRenderGeneration{ 1 };
#ifdef _WIN64
	constexpr size_t MUPDF_STORE_LIMIT = 128u * 1024u * 1024u;
#else
	constexpr size_t MUPDF_STORE_LIMIT = 48u * 1024u * 1024u;
#endif

	struct MuPDFLocksHolder
	{
		CRITICAL_SECTION locks[FZ_LOCK_MAX];
		fz_locks_context context;

		MuPDFLocksHolder()
		{
			for (int i = 0; i < FZ_LOCK_MAX; ++i)
			{
				InitializeCriticalSection(&locks[i]);
			}
			context.user = this;
			context.lock = &MuPDFLocksHolder::Lock;
			context.unlock = &MuPDFLocksHolder::Unlock;
		}

		~MuPDFLocksHolder()
		{
			for (int i = 0; i < FZ_LOCK_MAX; ++i)
			{
				DeleteCriticalSection(&locks[i]);
			}
		}

		static void Lock(void* user, int lock)
		{
			if (lock >= 0 && lock < FZ_LOCK_MAX)
			{
				auto* holder = static_cast<MuPDFLocksHolder*>(user);
				EnterCriticalSection(&holder->locks[lock]);
			}
		}

		static void Unlock(void* user, int lock)
		{
			if (lock >= 0 && lock < FZ_LOCK_MAX)
			{
				auto* holder = static_cast<MuPDFLocksHolder*>(user);
				LeaveCriticalSection(&holder->locks[lock]);
			}
		}
	};
}

const fz_locks_context* GetMuPDFLocksContext()
{
	static MuPDFLocksHolder holder;
	return &holder.context;
}

namespace
{
	CString StripExtendedWin32Prefix(const CString& path)
	{
		if (path.GetLength() >= 8 && path.Left(8).CompareNoCase(_T("\\\\?\\UNC\\")) == 0)
			return _T("\\\\") + path.Mid(8);
		if (path.GetLength() >= 4 && path.Left(4) == _T("\\\\?\\"))
			return path.Mid(4);
		return path;
	}
}

CString ToExtendedWin32Path(const CString& path)
{
	if (path.IsEmpty())
		return CString();

	CString norm(path);
	norm.Replace(_T('/'), _T('\\'));
	if (norm.Left(4) == _T("\\\\?\\") || norm.Left(4) == _T("\\\\.\\"))
		return norm;
	if (norm.Left(2) == _T("\\\\"))
		return _T("\\\\?\\UNC\\") + norm.Mid(2);
	if (norm.GetLength() >= 2 && norm[1] == _T(':'))
		return _T("\\\\?\\") + norm;
	return norm;
}

CString NormalizeFullFilePath(const CString& path)
{
	if (path.IsEmpty())
		return CString();

	CString cleaned = StripExtendedWin32Prefix(path);
	cleaned.Replace(_T('/'), _T('\\'));

	auto queryFull = [](const CString& input, CString& outFull) -> bool
	{
		std::vector<TCHAR> buffer(MAX_PATH);
		for (;;)
		{
			const DWORD length = ::GetFullPathName(
				input, static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
			if (length == 0)
				return false;
			if (length < buffer.size())
			{
				outFull = CString(buffer.data());
				return true;
			}
			if (length > 32768)
				return false;
			buffer.resize(static_cast<size_t>(length) + 1);
		}
	};

	CString result;
	if (queryFull(cleaned, result))
		return StripExtendedWin32Prefix(result);
	if (cleaned.GetLength() >= MAX_PATH - 1 && queryFull(ToExtendedWin32Path(cleaned), result))
		return StripExtendedWin32Prefix(result);
	return cleaned;
}

bool PdfPathFileExists(const CString& path)
{
	if (path.IsEmpty())
		return false;

	DWORD attrs = ::GetFileAttributes(path);
	if (attrs == INVALID_FILE_ATTRIBUTES && path.GetLength() >= MAX_PATH - 1)
	{
		const CString fullPath = NormalizeFullFilePath(path);
		attrs = ::GetFileAttributes(ToExtendedWin32Path(fullPath));
	}
	return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool CreateSiblingTempPdfFile(const CString& targetFilePath, LPCTSTR prefix, CString& outTempPath)
{
	outTempPath.Empty();
	const CString fullTarget = NormalizeFullFilePath(targetFilePath);
	const int slash = max(fullTarget.ReverseFind(_T('\\')), fullTarget.ReverseFind(_T('/')));
	const CString directory = (slash >= 0) ? fullTarget.Left(slash + 1) : _T(".\\");
	const LPCTSTR safePrefix = (prefix && *prefix) ? prefix : _T("XGP");

	// 常规长度目录优先使用系统临时文件生成
	if (directory.GetLength() < MAX_PATH - 16)
	{
		TCHAR tempName[MAX_PATH] = { 0 };
		if (::GetTempFileName(directory, safePrefix, 0, tempName))
		{
			outTempPath = tempName;
			return true;
		}
	}

	// 超长路径目录：尝试直接在同目录下创建唯一临时文件（系统已启用长路径感知时可直接成功）
	const DWORD pid = ::GetCurrentProcessId();
	const ULONGLONG tick = ::GetTickCount64();
	for (unsigned int attempt = 0; attempt < 64; ++attempt)
	{
		CString candidate;
		candidate.Format(_T("%s%s_%lX_%I64X_%u.tmp"),
			static_cast<LPCTSTR>(directory), safePrefix, pid, tick, attempt);
		HANDLE hFile = ::CreateFile(candidate, GENERIC_WRITE, 0, nullptr,
			CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (hFile != INVALID_HANDLE_VALUE)
		{
			::CloseHandle(hFile);
			outTempPath = candidate;
			return true;
		}
		const DWORD err = ::GetLastError();
		if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS)
			break;
	}

	// 若未开启系统长路径导致常规路径 API 被拦截，回退到系统短临时目录生成，再由扩展路径完成最终替换
	TCHAR sysTempDir[MAX_PATH] = { 0 };
	const DWORD tempDirLen = ::GetTempPath(MAX_PATH, sysTempDir);
	if (tempDirLen > 0 && tempDirLen < MAX_PATH - 16)
	{
		TCHAR tempName[MAX_PATH] = { 0 };
		if (::GetTempFileName(sysTempDir, safePrefix, 0, tempName))
		{
			outTempPath = tempName;
			return true;
		}
	}
	return false;
}

bool ReplaceTargetPdfFile(const CString& tempPath, const CString& targetPath)
{
	if (tempPath.IsEmpty() || targetPath.IsEmpty())
		return false;

	const DWORD flags = MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH;
	if (::MoveFileEx(tempPath, targetPath, flags) != FALSE)
		return true;

	if (tempPath.GetLength() >= MAX_PATH - 1 || targetPath.GetLength() >= MAX_PATH - 1)
	{
		const CString extTemp = ToExtendedWin32Path(NormalizeFullFilePath(tempPath));
		const CString extTarget = ToExtendedWin32Path(NormalizeFullFilePath(targetPath));
		if (::MoveFileEx(extTemp, extTarget, flags) != FALSE)
			return true;
	}
	return false;
}

void DeleteTempPdfFile(const CString& tempPath)
{
	if (tempPath.IsEmpty())
		return;
	if (!::DeleteFile(tempPath) && tempPath.GetLength() >= MAX_PATH - 1)
		::DeleteFile(ToExtendedWin32Path(NormalizeFullFilePath(tempPath)));
}

void ApplySmartNightFilterToBgra(BYTE* pBits, int width, int height, int stride)
{
	if (!pBits || width <= 0 || height <= 0 || stride < width * 4)
		return;

	for (int y = 0; y < height; ++y)
	{
		BYTE* pRow = pBits + static_cast<size_t>(y) * static_cast<size_t>(stride);
		for (int x = 0; x < width; ++x)
		{
			BYTE* px = pRow + static_cast<size_t>(x) * 4;
			const int b = px[0];
			const int g = px[1];
			const int r = px[2];

			const int mx = (r >= g) ? ((r >= b) ? r : b) : ((g >= b) ? g : b);
			const int mn = (r <= g) ? ((r <= b) ? r : b) : ((g <= b) ? g : b);
			const int chroma = mx - mn;

			// 保色相明度反转：灰阶白底 -> RGB(30,33,36)，黑字 -> RGB(226,231,236)，红蓝曲线保持原色相无白边
			const int shift = 255 - mx - mn;
			const int hr = r + shift;
			const int hg = g + shift;
			const int hb = b + shift;

			const int mr = 30 + (hr * 196 + 127) / 255;
			const int mg = 33 + (hg * 198 + 127) / 255;
			const int mb = 36 + (hb * 200 + 127) / 255;

			if (chroma <= 28 || mn >= 235)
			{
				px[0] = static_cast<BYTE>(mb);
				px[1] = static_cast<BYTE>(mg);
				px[2] = static_cast<BYTE>(mr);
			}
			else
			{
				// 高饱和彩色像素（彩色照片、热力图、彩色填充）：平滑过渡到柔和原色，避免人像/照片负片化
				int satW = min(256, (chroma - 28) * 4);
				if (mn > 175)
					satW = (satW * (235 - mn)) / 60;

				const int origR = (r * 236) >> 8;
				const int origG = (g * 236) >> 8;
				const int origB = (b * 236) >> 8;
				const int invW = 256 - satW;

				px[0] = static_cast<BYTE>((mb * invW + origB * satW) >> 8);
				px[1] = static_cast<BYTE>((mg * invW + origG * satW) >> 8);
				px[2] = static_cast<BYTE>((mr * invW + origR * satW) >> 8);
			}
		}
	}
}

void ApplyDarkSoftFilterToBgra(BYTE* pBits, int width, int height, int stride)
{
	if (!pBits || width <= 0 || height <= 0 || stride < width * 4)
		return;

	// 深色柔和滤镜：不反转任何明度与色彩（兼容医学灰阶影像/显微镜图/全彩画册），仅降低白底刺眼眩光
	for (int y = 0; y < height; ++y)
	{
		BYTE* pRow = pBits + static_cast<size_t>(y) * static_cast<size_t>(stride);
		for (int x = 0; x < width; ++x)
		{
			BYTE* px = pRow + static_cast<size_t>(x) * 4;
			px[0] = static_cast<BYTE>(18 + (static_cast<int>(px[0]) * 182) / 255);
			px[1] = static_cast<BYTE>(20 + (static_cast<int>(px[1]) * 188) / 255);
			px[2] = static_cast<BYTE>(22 + (static_cast<int>(px[2]) * 190) / 255);
		}
	}
}

CPDFDocument::CPDFDocument()
	: m_ctx(nullptr)
	, m_doc(nullptr)
	, m_totalPages(0)
	, m_currentPage(0)
	, m_zoom(1.0f)
	, m_zoomMode(ZOOM_CUSTOM)
	, m_customZoom(1.0f)
	, m_uniformScale(0.0f)
	, m_layoutMode(LAYOUT_SINGLE_CONTINUOUS)
	, m_sidebarTab(SIDEBAR_TAB_AUTO)
	, m_hasUnsavedAnnotations(false)
	, m_pageBoundsCached(false)
	, m_maxPageWidth(0.0f)
	, m_panOffset(0, 0)
	, m_canDrag(false)
	, m_pageCacheBytes(0)
	, m_thumbnailCacheBytes(0)
	, m_storeDirty(false)
	, m_lastActiveTick(::GetTickCount64())
	, m_currentMatchIndex(-1)
	, m_scrollPosition(0)
	, m_scrollPositionH(0)
{
	m_lastWriteTime = { 0, 0 };
	m_ctx = fz_new_context(nullptr, GetMuPDFLocksContext(), MUPDF_STORE_LIMIT);
	if (m_ctx)
	{
		fz_try(m_ctx)
		{
			fz_register_document_handlers(m_ctx);
		}
		fz_catch(m_ctx)
		{
			fz_drop_context(m_ctx);
			m_ctx = nullptr;
		}
	}
}

CPDFDocument::~CPDFDocument()
{
	CloseDocument();
	if (m_ctx)
	{
		fz_drop_context(m_ctx);
		m_ctx = nullptr;
	}
}

PDFOpenResult CPDFDocument::OpenDocument(const char* filename, const char* password,
	const std::atomic<bool>* cancelled)
{
	if (!m_ctx || !filename)
	{
		return PDFOpenResult::Failed;
	}

	CloseDocument();
	volatile PDFOpenResult result = PDFOpenResult::Success;

	fz_try(m_ctx)
	{
		m_doc = fz_open_document(m_ctx, filename);
		if (fz_needs_password(m_ctx, m_doc))
		{
			if (!password)
				result = PDFOpenResult::PasswordRequired;
			else if (!fz_authenticate_password(m_ctx, m_doc, password))
				result = PDFOpenResult::InvalidPassword;
		}
		if (result == PDFOpenResult::Success)
			m_totalPages = fz_count_pages(m_ctx, m_doc);
	}
	fz_catch(m_ctx)
	{
		result = PDFOpenResult::Failed;
	}
	if (result != PDFOpenResult::Success)
	{
		CloseDocument();
		return result;
	}

	if (!m_doc || m_totalPages <= 0 || (cancelled && cancelled->load()))
	{
		CloseDocument();
		return PDFOpenResult::Failed;
	}

	int wideLength = MultiByteToWideChar(CP_UTF8, 0, filename, -1, NULL, 0);
	if (wideLength > 0)
	{
		std::vector<wchar_t> widePath(wideLength);
		MultiByteToWideChar(CP_UTF8, 0, filename, -1, widePath.data(), wideLength);
		m_filePath = CString(widePath.data());
	}

	m_currentPage = 0;
	m_zoomMode = ZOOM_CUSTOM;
	m_customZoom = 1.0f;
	m_zoom = 1.0f;
	m_uniformScale = 0.0f;
	m_layoutMode = LAYOUT_SINGLE_CONTINUOUS;
	m_sidebarTab = SIDEBAR_TAB_AUTO;
	m_hasUnsavedAnnotations = false;
	m_panOffset = CPoint(0, 0);
	m_canDrag = false;
	m_scrollPosition = 0;
	m_scrollPositionH = 0;
	m_storeDirty = true;
	m_lastActiveTick = ::GetTickCount64();

	if (!CachePagesBounds(cancelled))
	{
		CloseDocument();
		return PDFOpenResult::Failed;
	}
	if (password)
		m_password.assign(password, password + std::strlen(password) + 1);
	// 固定当前文件身份；外部通过替换文件保存时，后台不能偷偷改读新版本。
	const CString renderPath = ToExtendedWin32Path(NormalizeFullFilePath(m_filePath));
	m_renderFile = ::CreateFile(renderPath, GENERIC_READ,
		FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
		OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	UpdateLastWriteTime();
	return PDFOpenResult::Success;
}

void CPDFDocument::CloseDocument()
{
	m_renderGeneration = s_nextRenderGeneration.fetch_add(1);
	m_renderSource.reset();
	if (m_renderFile != INVALID_HANDLE_VALUE)
	{
		::CloseHandle(m_renderFile);
		m_renderFile = INVALID_HANDLE_VALUE;
	}
	m_renderSnapshot.reset();
	m_renderSnapshotRequired = false;
	m_renderSourceFailed = false;
	ClearPageCache();
	ClearThumbnailCache();
	ClearDisplayLists();

	if (m_doc && m_ctx)
	{
		fz_drop_document(m_ctx, m_doc);
		fz_empty_store(m_ctx);
		fz_shrink_store(m_ctx, 0);
	}
	m_doc = nullptr;
	m_storeDirty = false;

	m_filePath.Empty();
	m_lastWriteTime = { 0, 0 };
	if (!m_password.empty())
	{
		SecureZeroMemory(m_password.data(), m_password.size());
		m_password.clear();
	}
	m_totalPages = 0;
	m_currentPage = 0;
	m_zoom = 1.0f;
	m_zoomMode = ZOOM_CUSTOM;
	m_customZoom = 1.0f;
	m_uniformScale = 0.0f;
	m_panOffset = CPoint(0, 0);
	m_canDrag = false;
	m_pageRotations.clear();
	m_layoutMode = LAYOUT_SINGLE_CONTINUOUS;
	m_sidebarTab = SIDEBAR_TAB_AUTO;
	m_hasUnsavedAnnotations = false;
	m_pageZoomStates.clear();
	m_scrollPosition = 0;
	m_scrollPositionH = 0;
	ClearNavigationHistory();
	ClearSearchState();

	m_pageBoundsCache.clear();
	m_pageBoundsCached = false;
	m_maxPageWidth = 0.0f;
}

CString CPDFDocument::GetFileName() const
{
	if (m_filePath.IsEmpty())
	{
		return _T("");
	}

	int pos = m_filePath.ReverseFind(_T('\\'));
	if (pos == -1)
	{
		pos = m_filePath.ReverseFind(_T('/'));
	}

	if (pos != -1)
	{
		return m_filePath.Mid(pos + 1);
	}

	return m_filePath;
}

void CPDFDocument::SetCurrentPage(int page)
{
	if (page >= 0 && page < m_totalPages)
	{
		m_currentPage = page;
	}
}

void CPDFDocument::SetZoom(float zoom, ZoomMode mode)
{
	m_zoom = zoom;
	m_zoomMode = mode;
	if (mode == ZOOM_CUSTOM)
	{
		m_customZoom = zoom;
	}
}

void CPDFDocument::RestoreReadingZoom(ZoomMode mode, float customZoom, float uniformScale)
{
	m_zoomMode = mode;
	m_customZoom = customZoom;
	m_zoom = customZoom;
	m_uniformScale = uniformScale;
}

int CPDFDocument::GetPageRotation(int pageNumber) const
{
	auto it = m_pageRotations.find(pageNumber);
	if (it != m_pageRotations.end())
	{
		return it->second;
	}
	return 0;
}

void CPDFDocument::SetPageRotation(int pageNumber, int rotation)
{
	rotation %= 360;
	if (rotation < 0)
	{
		rotation += 360;
	}

	m_pageRotations[pageNumber] = rotation;
	InvalidatePagesBoundsCache();
}

bool CPDFDocument::HasNonZeroPageRotations() const
{
	for (const auto& pair : m_pageRotations)
	{
		if (((pair.second % 360) + 360) % 360 != 0)
		{
			return true;
		}
	}
	return false;
}

void CPDFDocument::InvalidatePagesBoundsCache()
{
	RecalculateMaxPageWidth();
}

bool CPDFDocument::GetPageBounds(int pageNumber, float& outWidth, float& outHeight) const
{
	if (!m_pageBoundsCached ||
		pageNumber < 0 ||
		pageNumber >= (int)m_pageBoundsCache.size())
	{
		return false;
	}

	const PageBounds& cached = m_pageBoundsCache[pageNumber];
	outWidth = cached.width;
	outHeight = cached.height;

	auto rotationIt = m_pageRotations.find(pageNumber);
	int rotation = (rotationIt != m_pageRotations.end()) ? rotationIt->second : 0;
	if (rotation == 90 || rotation == 270)
	{
		float temp = outWidth;
		outWidth = outHeight;
		outHeight = temp;
	}

	return true;
}

bool CPDFDocument::GetPageBaseBounds(int pageNumber, fz_rect& outBounds) const
{
	if (!m_pageBoundsCached ||
		pageNumber < 0 ||
		pageNumber >= (int)m_pageBoundsCache.size())
	{
		return false;
	}

	const PageBounds& cached = m_pageBoundsCache[pageNumber];
	outBounds.x0 = cached.x0;
	outBounds.y0 = cached.y0;
	outBounds.x1 = cached.x0 + cached.width;
	outBounds.y1 = cached.y0 + cached.height;
	return true;
}

void CPDFDocument::RecalculateMaxPageWidth()
{
	m_maxPageWidth = 0.0f;
	if (!m_pageBoundsCached)
	{
		return;
	}

	for (int i = 0; i < (int)m_pageBoundsCache.size(); ++i)
	{
		float width = m_pageBoundsCache[i].width;
		float height = m_pageBoundsCache[i].height;
		int rotation = GetPageRotation(i);
		if (rotation == 90 || rotation == 270)
		{
			float temp = width;
			width = height;
			height = temp;
		}

		if (width > m_maxPageWidth)
		{
			m_maxPageWidth = width;
		}
	}
}

void CPDFDocument::SaveCurrentPageZoomState()
{
	m_pageZoomStates[m_currentPage] = PageZoomState(m_zoomMode, m_customZoom, CPoint(m_scrollPositionH, 0));
}

void CPDFDocument::RestorePageZoomState(int pageNumber)
{
	auto it = m_pageZoomStates.find(pageNumber);
	if (it != m_pageZoomStates.end())
	{
		m_zoomMode = it->second.zoomMode;
		m_customZoom = it->second.customZoom;
		m_panOffset = it->second.panOffset;
		m_scrollPositionH = max(0L, it->second.panOffset.x);
		if (m_zoomMode == ZOOM_CUSTOM)
		{
			m_zoom = m_customZoom;
		}
	}
	else
	{
		m_panOffset = CPoint(0, 0);
	}
}

PageZoomState CPDFDocument::GetPageZoomState(int pageNumber) const
{
	auto it = m_pageZoomStates.find(pageNumber);
	if (it != m_pageZoomStates.end())
	{
		return it->second;
	}
	return PageZoomState();
}

namespace
{
	bool IsNearlySameReadingEntry(const ReadingHistoryEntry& a, const ReadingHistoryEntry& b)
	{
		if (a.pageNumber != b.pageNumber)
			return false;
		if (a.capturedScale > 0.0f && b.capturedScale > 0.0f &&
			std::abs(a.capturedScale - b.capturedScale) < 0.001f)
		{
			return std::abs(a.rawScrollY - b.rawScrollY) < 32;
		}
		return std::abs(a.pageOffsetRatioY - b.pageOffsetRatioY) < 0.04f;
	}
}

void CPDFDocument::PushNavigationPoint(const ReadingHistoryEntry& entry)
{
	if (entry.pageNumber < 0)
		return;

	if (!m_backHistory.empty() && IsNearlySameReadingEntry(m_backHistory.back(), entry))
	{
		m_backHistory.back() = entry;
		m_forwardHistory.clear();
		return;
	}

	m_backHistory.push_back(entry);
	if (m_backHistory.size() > MAX_NAVIGATION_HISTORY)
		m_backHistory.erase(m_backHistory.begin());
	m_forwardHistory.clear();
}

bool CPDFDocument::PopBackNavigation(
	const ReadingHistoryEntry& currentEntry, ReadingHistoryEntry& outTarget)
{
	while (!m_backHistory.empty())
	{
		ReadingHistoryEntry target = m_backHistory.back();
		m_backHistory.pop_back();
		if (IsNearlySameReadingEntry(target, currentEntry) && !m_backHistory.empty())
			continue;

		if (m_forwardHistory.empty() || !IsNearlySameReadingEntry(m_forwardHistory.back(), currentEntry))
		{
			m_forwardHistory.push_back(currentEntry);
			if (m_forwardHistory.size() > MAX_NAVIGATION_HISTORY)
				m_forwardHistory.erase(m_forwardHistory.begin());
		}
		outTarget = target;
		return true;
	}
	return false;
}

bool CPDFDocument::PopForwardNavigation(
	const ReadingHistoryEntry& currentEntry, ReadingHistoryEntry& outTarget)
{
	while (!m_forwardHistory.empty())
	{
		ReadingHistoryEntry target = m_forwardHistory.back();
		m_forwardHistory.pop_back();
		if (IsNearlySameReadingEntry(target, currentEntry) && !m_forwardHistory.empty())
			continue;

		if (m_backHistory.empty() || !IsNearlySameReadingEntry(m_backHistory.back(), currentEntry))
		{
			m_backHistory.push_back(currentEntry);
			if (m_backHistory.size() > MAX_NAVIGATION_HISTORY)
				m_backHistory.erase(m_backHistory.begin());
		}
		outTarget = target;
		return true;
	}
	return false;
}

void CPDFDocument::ClearNavigationHistory()
{
	m_backHistory.clear();
	m_forwardHistory.clear();
}

void CPDFDocument::RestoreNavigationHistory(
	std::vector<ReadingHistoryEntry> backHistory,
	std::vector<ReadingHistoryEntry> forwardHistory)
{
	m_backHistory = std::move(backHistory);
	m_forwardHistory = std::move(forwardHistory);
}

size_t CPDFDocument::QueryBitmapBytes(HBITMAP hBitmap)
{
	if (!hBitmap)
		return 0;
	BITMAP info = { 0 };
	if (::GetObject(hBitmap, sizeof(info), &info) == 0)
		return 0;
	return static_cast<size_t>(info.bmWidthBytes) * static_cast<size_t>(std::abs(info.bmHeight));
}

HBITMAP CPDFDocument::FindCachedPageBitmap(const PageCacheKey& key)
{
	auto it = m_pageCache.find(key);
	if (it == m_pageCache.end() || !it->second.hBitmap)
		return nullptr;

	// O(1) splice 提升为最近使用，零内存分配、零 GDI 查询
	m_cacheOrder.splice(m_cacheOrder.end(), m_cacheOrder, it->second.orderIt);
	return it->second.hBitmap;
}

bool CPDFDocument::HasCachedPageBitmap(const PageCacheKey& key) const
{
	auto it = m_pageCache.find(key);
	return it != m_pageCache.end() && it->second.hBitmap != nullptr;
}

bool CPDFDocument::PutCachedPageBitmap(const PageCacheKey& key, HBITMAP hBitmap,
	size_t byteSize, size_t maxBytes, size_t maxEntries)
{
	if (!hBitmap)
		return false;

	// 实际 GDI 大小作为下限，不能因调用方低估而突破预算。
	const size_t actualBytes = QueryBitmapBytes(hBitmap);
	byteSize = max(byteSize, actualBytes);
	if (actualBytes == 0 || byteSize > MAX_PAGE_BITMAP_BYTES || byteSize > maxBytes || maxEntries == 0)
		return false;

	auto existing = m_pageCache.find(key);
	if (existing != m_pageCache.end())
	{
		m_pageCacheBytes -= existing->second.byteSize;
		if (existing->second.hBitmap && existing->second.hBitmap != hBitmap)
			DeleteObject(existing->second.hBitmap);
		m_cacheOrder.erase(existing->second.orderIt);
		m_pageCache.erase(existing);
	}

	// 插入前腾出空间；减法比较避免加法溢出，最后一张也不能超预算。
	while (!m_cacheOrder.empty() &&
		(m_pageCache.size() >= maxEntries || m_pageCacheBytes > maxBytes - byteSize))
	{
		const PageCacheKey oldest = m_cacheOrder.front();
		m_cacheOrder.pop_front();
		auto oldIt = m_pageCache.find(oldest);
		if (oldIt != m_pageCache.end())
		{
			m_pageCacheBytes = (m_pageCacheBytes >= oldIt->second.byteSize) ?
				(m_pageCacheBytes - oldIt->second.byteSize) : 0;
			if (oldIt->second.hBitmap)
				DeleteObject(oldIt->second.hBitmap);
			m_pageCache.erase(oldIt);
		}
	}
	m_cacheOrder.push_back(key);
	auto orderIt = std::prev(m_cacheOrder.end());
	m_pageCache[key] = PageCacheItem{ hBitmap, byteSize, orderIt };
	m_pageCacheBytes += byteSize;
	return true;
}

void CPDFDocument::ClearPageCache()
{
	for (auto& pair : m_pageCache)
	{
		if (pair.second.hBitmap)
		{
			DeleteObject(pair.second.hBitmap);
		}
	}
	m_pageCache.clear();
	m_cacheOrder.clear();
	m_pageCacheBytes = 0;
}

HBITMAP CPDFDocument::FindCachedThumbnail(const PageCacheKey& key)
{
	auto it = m_thumbnailCache.find(key);
	if (it == m_thumbnailCache.end() || !it->second.hBitmap)
		return nullptr;

	m_thumbnailCacheOrder.splice(m_thumbnailCacheOrder.end(), m_thumbnailCacheOrder, it->second.orderIt);
	return it->second.hBitmap;
}

void CPDFDocument::PutCachedThumbnail(const PageCacheKey& key, HBITMAP hBitmap, size_t byteSize)
{
	if (!hBitmap)
		return;

	if (byteSize == 0)
		byteSize = QueryBitmapBytes(hBitmap);

	auto existing = m_thumbnailCache.find(key);
	if (existing != m_thumbnailCache.end())
	{
		if (existing->second.hBitmap && existing->second.hBitmap != hBitmap)
		{
			m_thumbnailCacheBytes = (m_thumbnailCacheBytes >= existing->second.byteSize) ?
				(m_thumbnailCacheBytes - existing->second.byteSize) : 0;
			DeleteObject(existing->second.hBitmap);
			existing->second.hBitmap = hBitmap;
			existing->second.byteSize = byteSize;
			m_thumbnailCacheBytes += byteSize;
		}
		m_thumbnailCacheOrder.splice(
			m_thumbnailCacheOrder.end(), m_thumbnailCacheOrder, existing->second.orderIt);
	}
	else
	{
		m_thumbnailCacheOrder.push_back(key);
		auto orderIt = std::prev(m_thumbnailCacheOrder.end());
		m_thumbnailCache[key] = PageCacheItem{ hBitmap, byteSize, orderIt };
		m_thumbnailCacheBytes += byteSize;
	}

	while ((int)m_thumbnailCacheOrder.size() > THUMBNAIL_CACHE_LIMIT)
	{
		const PageCacheKey oldest = m_thumbnailCacheOrder.front();
		m_thumbnailCacheOrder.pop_front();
		auto oldIt = m_thumbnailCache.find(oldest);
		if (oldIt != m_thumbnailCache.end())
		{
			m_thumbnailCacheBytes = (m_thumbnailCacheBytes >= oldIt->second.byteSize) ?
				(m_thumbnailCacheBytes - oldIt->second.byteSize) : 0;
			if (oldIt->second.hBitmap)
				DeleteObject(oldIt->second.hBitmap);
			m_thumbnailCache.erase(oldIt);
		}
	}
}

void CPDFDocument::ClearThumbnailCache()
{
	for (auto& pair : m_thumbnailCache)
	{
		if (pair.second.hBitmap)
			DeleteObject(pair.second.hBitmap);
	}
	m_thumbnailCache.clear();
	m_thumbnailCacheOrder.clear();
	m_thumbnailCacheBytes = 0;
}

void CPDFDocument::InvalidatePageRenderCache(int pageNumber, bool contentChanged)
{
	m_renderGeneration = s_nextRenderGeneration.fetch_add(1);
	m_renderSource.reset();
	m_renderSourceFailed = false;
	if (contentChanged)
	{
		m_renderSnapshotRequired = true;
		m_renderSnapshot.reset();
	}
	auto dlIt = m_displayLists.find(pageNumber);
	if (dlIt != m_displayLists.end())
	{
		if (m_ctx && dlIt->second.first)
		{
			fz_drop_display_list(m_ctx, dlIt->second.first);
		}
		m_displayListOrder.erase(dlIt->second.second);
		m_displayLists.erase(dlIt);
	}

	for (auto it = m_pageCache.begin(); it != m_pageCache.end(); )
	{
		if (it->first.pageNumber == pageNumber)
		{
			m_pageCacheBytes = (m_pageCacheBytes >= it->second.byteSize) ?
				(m_pageCacheBytes - it->second.byteSize) : 0;
			if (it->second.hBitmap)
			{
				DeleteObject(it->second.hBitmap);
			}
			m_cacheOrder.erase(it->second.orderIt);
			it = m_pageCache.erase(it);
		}
		else
		{
			++it;
		}
	}

	for (auto it = m_thumbnailCache.begin(); it != m_thumbnailCache.end(); )
	{
		if (it->first.pageNumber == pageNumber)
		{
			m_thumbnailCacheBytes = (m_thumbnailCacheBytes >= it->second.byteSize) ?
				(m_thumbnailCacheBytes - it->second.byteSize) : 0;
			if (it->second.hBitmap)
			{
				DeleteObject(it->second.hBitmap);
			}
			m_thumbnailCacheOrder.erase(it->second.orderIt);
			it = m_thumbnailCache.erase(it);
		}
		else
		{
			++it;
		}
	}
}

std::shared_ptr<const PDFRenderSource> CPDFDocument::GetRenderSource()
{
	if (!IsOpen() || m_renderSourceFailed)
		return nullptr;
	if (m_renderSource)
		return m_renderSource;

	if (m_renderSnapshotRequired && !m_renderSnapshot)
	{
		// 有内存批注（包括编辑期间的隐藏状态）时不能重新读取磁盘旧版本。
		// 正常 PDF 使用 snapshot API，保留内存文档的增量 xref。
		fz_buffer* pBuffer = nullptr;
		fz_output* pOutput = nullptr;
		bool succeeded = false;
		fz_var(pBuffer);
		fz_var(pOutput);
		fz_var(succeeded);
		fz_try(m_ctx)
		{
			pdf_document* pPdf = pdf_document_from_fz_document(m_ctx, m_doc);
			if (!pPdf)
				fz_throw(m_ctx, FZ_ERROR_GENERIC, "Cannot snapshot a non-PDF document");
			pBuffer = fz_new_buffer(m_ctx, 0);
			pOutput = fz_new_output_with_buffer(m_ctx, pBuffer);
			if (pdf_can_be_saved_incrementally(m_ctx, pPdf))
			{
				pdf_write_snapshot(m_ctx, pPdf, pOutput);
			}
			else
			{
				// 修复过的 PDF 不支持增量快照；写入内存副本，保留应用的未保存标记。
				pdf_write_options options = pdf_default_write_options;
				options.dont_regenerate_id = 1;
				pdf_write_document(m_ctx, pPdf, pOutput, &options);
			}
			fz_close_output(m_ctx, pOutput);
			succeeded = true;
		}
		fz_always(m_ctx)
		{
			fz_drop_output(m_ctx, pOutput);
		}
		fz_catch(m_ctx)
		{
			succeeded = false;
		}
		if (succeeded)
		{
			unsigned char* pData = nullptr;
			const size_t size = fz_buffer_storage(m_ctx, pBuffer, &pData);
			try
			{
				if (size > 0 && pData)
					m_renderSnapshot = std::make_shared<const std::vector<unsigned char>>(pData, pData + size);
				else
					succeeded = false;
			}
			catch (...)
			{
				succeeded = false;
			}
		}
		fz_drop_buffer(m_ctx, pBuffer);
		if (!succeeded)
		{
			m_renderSourceFailed = true;
			return nullptr;
		}
	}

	try
	{
		auto pSource = std::make_shared<PDFRenderSource>();
		pSource->generation = m_renderGeneration;
		pSource->password = m_password;
		pSource->snapshot = m_renderSnapshot;
		if (!pSource->snapshot && (m_renderFile == INVALID_HANDLE_VALUE ||
			!::DuplicateHandle(::GetCurrentProcess(), m_renderFile, ::GetCurrentProcess(),
				&pSource->hFile, 0, FALSE, DUPLICATE_SAME_ACCESS)))
		{
			m_renderSourceFailed = true;
			return nullptr;
		}
		m_renderSource = pSource;
	}
	catch (...)
	{
		m_renderSourceFailed = true;
	}
	return m_renderSource;
}

fz_display_list* CPDFDocument::GetDisplayList(int pageNumber)
{
	if (!m_ctx || !m_doc || pageNumber < 0 || pageNumber >= m_totalPages)
		return nullptr;

	m_storeDirty = true;
	auto it = m_displayLists.find(pageNumber);
	if (it != m_displayLists.end())
	{
		m_displayListOrder.splice(m_displayListOrder.begin(), m_displayListOrder, it->second.second);
		return it->second.first;
	}

	fz_page* page = nullptr;
	fz_display_list* list = nullptr;
	fz_var(page);
	fz_var(list);
	fz_try(m_ctx)
	{
		page = fz_load_page(m_ctx, m_doc, pageNumber);
		list = fz_new_display_list_from_page(m_ctx, page);
	}
	fz_always(m_ctx)
	{
		if (page)
			fz_drop_page(m_ctx, page);
	}
	fz_catch(m_ctx)
	{
		if (list)
			fz_drop_display_list(m_ctx, list);
		return nullptr;
	}
	if (!list)
		return nullptr;

	m_displayListOrder.push_front(pageNumber);
	m_displayLists[pageNumber] = std::make_pair(list, m_displayListOrder.begin());
	while ((int)m_displayListOrder.size() > DISPLAY_LIST_LIMIT)
	{
		const int oldest = m_displayListOrder.back();
		m_displayListOrder.pop_back();
		auto oldIt = m_displayLists.find(oldest);
		if (oldIt != m_displayLists.end())
		{
			if (oldIt->second.first)
				fz_drop_display_list(m_ctx, oldIt->second.first);
			m_displayLists.erase(oldIt);
		}
	}
	return list;
}

void CPDFDocument::ClearDisplayLists()
{
	if (m_ctx)
	{
		for (auto& entry : m_displayLists)
		{
			if (entry.second.first)
				fz_drop_display_list(m_ctx, entry.second.first);
		}
	}
	m_displayLists.clear();
	m_displayListOrder.clear();
}

void CPDFDocument::TouchActive()
{
	m_lastActiveTick = ::GetTickCount64();
	m_storeDirty = true;
}

bool CPDFDocument::HasInactiveEvictableResources() const
{
	return !m_pageCache.empty() || !m_displayLists.empty() ||
		!m_thumbnailCache.empty() || m_storeDirty;
}

void CPDFDocument::TrimInactiveCaches(bool trimThumbnails)
{
	// 快照可能包含整个源 PDF，非活动标签不额外保留此副本。
	m_renderSource.reset();
	m_renderSnapshot.reset();
	m_renderSourceFailed = false;
	ClearPageCache();
	ClearDisplayLists();
	if (trimThumbnails)
		ClearThumbnailCache();

	if (m_ctx)
	{
		fz_empty_store(m_ctx);
		fz_shrink_store(m_ctx, 0);
	}
	m_storeDirty = false;
}

void CPDFDocument::SetSearchMatches(std::vector<SearchMatch> matches)
{
	m_searchMatches = std::move(matches);
	RebuildSearchMatchPageIndex();
}

void CPDFDocument::RebuildSearchMatchPageIndex()
{
	m_searchMatchesByPage.clear();
	if (m_totalPages <= 0)
		return;

	m_searchMatchesByPage.resize(m_totalPages);
	for (size_t i = 0; i < m_searchMatches.size(); ++i)
	{
		const int pageNumber = m_searchMatches[i].pageNumber;
		if (pageNumber >= 0 && pageNumber < m_totalPages)
			m_searchMatchesByPage[pageNumber].push_back(static_cast<int>(i));
	}
}

void CPDFDocument::ClearSearchState()
{
	m_searchMatches.clear();
	m_searchMatchesByPage.clear();
	m_currentMatchIndex = -1;
	m_searchKeyword.Empty();
}

bool CPDFDocument::CachePagesBounds(const std::atomic<bool>* cancelled)
{
	if (!m_doc || !m_ctx || m_totalPages <= 0)
	{
		return false;
	}

	m_pageBoundsCache.clear();
	m_pageBoundsCached = false;
	m_pageBoundsCache.resize(m_totalPages);
	pdf_document* pdfDoc = nullptr;
	fz_var(pdfDoc);
	fz_try(m_ctx)
	{
		pdfDoc = pdf_document_from_fz_document(m_ctx, m_doc);
	}
	fz_catch(m_ctx)
	{
		pdfDoc = nullptr;
	}

	for (int i = 0; i < m_totalPages; ++i)
	{
		if (cancelled && cancelled->load())
		{
			m_pageBoundsCache.clear();
			return false;
		}
		fz_rect bounds = { 0, 0, 595, 842 };
		bool gotBounds = false;
		fz_var(bounds);
		fz_var(gotBounds);
		if (pdfDoc)
		{
			fz_try(m_ctx)
			{
				pdf_obj* pageObj = pdf_lookup_page_obj(m_ctx, pdfDoc, i);
				fz_rect pageBox;
				fz_matrix pageTransform;
				pdf_page_obj_transform(m_ctx, pageObj, &pageBox, &pageTransform);
				bounds = fz_transform_rect(pageBox, pageTransform);
				gotBounds = true;
			}
			fz_catch(m_ctx)
			{
				// Fall back to the generic page API for unusual or damaged pages.
			}
		}

		if (!gotBounds)
		{
			fz_page* page = nullptr;
			fz_var(page);
			fz_try(m_ctx)
			{
				page = fz_load_page(m_ctx, m_doc, i);
				if (page)
				{
					bounds = fz_bound_page(m_ctx, page);
					fz_drop_page(m_ctx, page);
					page = nullptr;
					gotBounds = true;
				}
			}
			fz_catch(m_ctx)
			{
				if (page)
					fz_drop_page(m_ctx, page);
			}
		}
		m_pageBoundsCache[i].x0 = bounds.x0;
		m_pageBoundsCache[i].y0 = bounds.y0;
		m_pageBoundsCache[i].width = bounds.x1 - bounds.x0;
		m_pageBoundsCache[i].height = bounds.y1 - bounds.y0;
	}

	// 初始扫描完所有页面尺寸后立即收缩解码池，避免大文档打开阶段驻留多余资源
	fz_shrink_store(m_ctx, 0);
	m_storeDirty = false;

	m_pageBoundsCached = true;
	RecalculateMaxPageWidth();
	return true;
}

void CPDFDocument::UpdateLastWriteTime()
{
	if (m_filePath.IsEmpty())
	{
		m_lastWriteTime = { 0, 0 };
		return;
	}
	WIN32_FILE_ATTRIBUTE_DATA attrs;
	if (GetFileAttributesEx(m_filePath, GetFileExInfoStandard, &attrs) ||
		(m_filePath.GetLength() >= MAX_PATH - 1 &&
		 GetFileAttributesEx(ToExtendedWin32Path(m_filePath), GetFileExInfoStandard, &attrs)))
	{
		m_lastWriteTime = attrs.ftLastWriteTime;
	}
}

bool CPDFDocument::IsFileModified() const
{
	if (m_filePath.IsEmpty() || (m_lastWriteTime.dwLowDateTime == 0 && m_lastWriteTime.dwHighDateTime == 0))
		return false;
	WIN32_FILE_ATTRIBUTE_DATA attrs;
	if (!GetFileAttributesEx(m_filePath, GetFileExInfoStandard, &attrs) &&
		!(m_filePath.GetLength() >= MAX_PATH - 1 &&
		  GetFileAttributesEx(ToExtendedWin32Path(m_filePath), GetFileExInfoStandard, &attrs)))
	{
		return false;
	}
	return CompareFileTime(&attrs.ftLastWriteTime, &m_lastWriteTime) != 0;
}
