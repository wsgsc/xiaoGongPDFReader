#include "pch.h"
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <fcntl.h>
#include <io.h>
#include "PDFPageRenderer.h"
#include "PDFLayoutEngine.h"

namespace
{
	constexpr size_t MAX_PENDING_PAGES = 64;
	constexpr size_t MAX_READY_PAGES = 2;
#ifdef _WIN64
	constexpr size_t RENDER_STORE_LIMIT = 32u * 1024u * 1024u;
#else
	constexpr size_t RENDER_STORE_LIMIT = 16u * 1024u * 1024u;
#endif
}

CPDFPageRenderer::~CPDFPageRenderer()
{
	Stop();
}

bool CPDFPageRenderer::wantedLocked(ULONGLONG generation, const PageCacheKey& key) const
{
	return !m_stopping && m_pauseCount == 0 && m_source &&
		m_source->generation == generation && m_wanted.find(key) != m_wanted.end();
}

bool CPDFPageRenderer::SetRequests(HWND notifyWnd, std::shared_ptr<const PDFRenderSource> pSource,
	const std::vector<PDFPageRenderRequest>& requests)
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_stopping || m_pauseCount > 0 || !pSource || !notifyWnd)
		return false;
	if (!m_source || m_source->generation != pSource->generation)
	{
		cancelLocked();
		m_source = std::move(pSource);
	}
	m_notifyWnd = notifyWnd;
	m_wanted.clear();
	m_requests.clear();
	for (const auto& request : requests)
	{
		if (m_wanted.size() >= MAX_PENDING_PAGES)
			break;
		if (!m_wanted.insert(request.key).second)
			continue;
		if (m_failed.find(request.key) != m_failed.end())
			continue;
		if (m_processing && m_runningGeneration == m_source->generation &&
			m_runningKey == request.key && !m_cookie.abort)
			continue;
		const bool ready = std::any_of(m_results.begin(), m_results.end(), [&](const auto& result)
		{
			return result->generation == m_source->generation && result->key == request.key;
		});
		if (!ready)
			m_requests.push_back(request);
	}
	if (m_processing && !wantedLocked(m_runningGeneration, m_runningKey))
		m_cookie.abort = 1; // MuPDF 明确允许其他线程只把 abort 从 0 设置为 1。
	for (auto it = m_results.begin(); it != m_results.end(); )
	{
		if (!wantedLocked((*it)->generation, (*it)->key))
			it = m_results.erase(it);
		else
			++it;
	}
	for (auto it = m_failed.begin(); it != m_failed.end(); )
	{
		if (m_wanted.find(*it) == m_wanted.end())
			it = m_failed.erase(it);
		else
			++it;
	}
	if (!m_thread.joinable())
	{
		m_stopped = false;
		try
		{
			m_thread = std::thread(&CPDFPageRenderer::run, this);
		}
		catch (...)
		{
			m_stopped = true;
			cancelLocked();
			return false;
		}
	}
	m_changed.notify_all();
	return true;
}

std::vector<std::unique_ptr<PDFPageRenderResult>> CPDFPageRenderer::TakeResults()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	std::vector<std::unique_ptr<PDFPageRenderResult>> results;
	while (!m_results.empty())
	{
		results.push_back(std::move(m_results.front()));
		m_results.pop_front();
	}
	m_changed.notify_all();
	return results;
}

void CPDFPageRenderer::cancelLocked()
{
	if (m_processing)
		m_cookie.abort = 1;
	m_source.reset();
	m_requests.clear();
	m_wanted.clear();
	m_failed.clear();
	m_results.clear();
	m_resetDocument = true;
}

void CPDFPageRenderer::Cancel()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	cancelLocked();
	m_changed.notify_all();
}

void CPDFPageRenderer::Pause()
{
	std::unique_lock<std::mutex> lock(m_mutex);
	++m_pauseCount;
	cancelLocked();
	m_changed.notify_all();
	// 仅文件替换等显式操作等待，滚动/缩放/切标签从不等待工作线程。
	m_changed.wait(lock, [&]() { return !m_processing && !m_hasDocument; });
}

void CPDFPageRenderer::Resume()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	if (m_pauseCount > 0)
		--m_pauseCount;
	m_changed.notify_all();
}

void CPDFPageRenderer::BeginShutdown()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	m_stopping = true;
	cancelLocked();
	m_changed.notify_all();
}

bool CPDFPageRenderer::IsPaused()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_pauseCount > 0 || m_stopping;
}

bool CPDFPageRenderer::IsStopped()
{
	std::lock_guard<std::mutex> lock(m_mutex);
	return m_stopped;
}

void CPDFPageRenderer::Stop()
{
	BeginShutdown();
	if (m_thread.joinable())
		m_thread.join();
	std::lock_guard<std::mutex> lock(m_mutex);
	m_results.clear();
}

HBITMAP CPDFPageRenderer::render(fz_context* ctx, fz_document* pDoc,
	const PDFPageRenderRequest& request)
{
	const int width = request.key.width;
	const int height = request.key.height;
	if (width <= 0 || height <= 0 || width > 16384 || height > 16384 ||
		static_cast<size_t>(width) > CPDFDocument::MAX_PAGE_BITMAP_BYTES / 4 / height)
		return nullptr;

	BITMAPINFO bmi = {};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = width;
	bmi.bmiHeader.biHeight = -height;
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;
	BYTE* pBits = nullptr;
	HBITMAP hBitmap = ::CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS,
		reinterpret_cast<void**>(&pBits), nullptr, 0);
	if (!hBitmap || !pBits)
	{
		if (hBitmap)
			::DeleteObject(hBitmap);
		return nullptr;
	}

	fz_page* pPage = nullptr;
	fz_pixmap* pPixmap = nullptr;
	fz_device* pDevice = nullptr;
	bool succeeded = false;
	fz_var(pPage);
	fz_var(pPixmap);
	fz_var(pDevice);
	fz_var(succeeded);
	fz_try(ctx)
	{
		pPage = fz_load_page(ctx, pDoc, request.key.pageNumber);
		pPixmap = fz_new_pixmap_with_data(ctx, fz_device_bgr(ctx),
			width, height, nullptr, 1, width * 4, pBits);
		fz_clear_pixmap_with_value(ctx, pPixmap, 255);
		pDevice = fz_new_draw_device(ctx,
			BuildPageRenderMatrix(request.bounds, request.scale, request.key.rotation), pPixmap);
		fz_run_page(ctx, pPage, pDevice, fz_identity, &m_cookie);
		fz_close_device(ctx, pDevice);
		succeeded = true;
	}
	fz_always(ctx)
	{
		fz_drop_device(ctx, pDevice);
		fz_drop_pixmap(ctx, pPixmap);
		fz_drop_page(ctx, pPage);
	}
	fz_catch(ctx)
	{
		succeeded = false;
	}
	if (!succeeded)
	{
		::DeleteObject(hBitmap);
		return nullptr;
	}
	// 按行检查取消，避免大位图滤镜拖延缩放/切标签后的新任务。
	for (int row = 0; row < height; row += 32)
	{
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			if (m_cookie.abort)
			{
				::DeleteObject(hBitmap);
				return nullptr;
			}
		}
		BYTE* pRow = pBits + static_cast<size_t>(row) * width * 4;
		const int rows = min(32, height - row);
		if (request.key.theme == static_cast<unsigned char>(PageRenderTheme::SmartNight))
			ApplySmartNightFilterToBgra(pRow, width, rows, width * 4);
		else if (request.key.theme == static_cast<unsigned char>(PageRenderTheme::DarkSoft))
			ApplyDarkSoftFilterToBgra(pRow, width, rows, width * 4);
	}
	return hBitmap;
}

void CPDFPageRenderer::run()
{
	::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
	fz_context* ctx = fz_new_context(nullptr, GetMuPDFLocksContext(), RENDER_STORE_LIMIT);
	fz_document* pDoc = nullptr;
	fz_var(pDoc);
	FILE* pFile = nullptr;
	fz_var(pFile);
	std::shared_ptr<const PDFRenderSource> pLoadedSource;
	if (ctx)
	{
		fz_try(ctx)
		{
			fz_register_document_handlers(ctx);
		}
		fz_catch(ctx)
		{
			fz_drop_context(ctx);
			ctx = nullptr;
		}
	}

	try
	{
		for (;;)
		{
			PDFPageRenderRequest request;
			std::shared_ptr<const PDFRenderSource> pSource;
			{
				std::unique_lock<std::mutex> lock(m_mutex);
				m_changed.wait(lock, [&]()
				{
					return m_stopping || m_resetDocument ||
						(m_pauseCount == 0 && !m_requests.empty() && m_results.size() < MAX_READY_PAGES);
				});
				if (m_stopping || m_resetDocument)
				{
					// 关闭文件和 MuPDF 对象也只在工作线程执行。
					lock.unlock();
					if (ctx)
					{
						fz_drop_document(ctx, pDoc);
						fz_empty_store(ctx);
					}
					pDoc = nullptr;
					if (pFile)
						fclose(pFile);
					pFile = nullptr;
					pLoadedSource.reset();
					lock.lock();
					m_hasDocument = false;
					m_resetDocument = false;
					m_changed.notify_all();
					if (m_stopping)
						break;
					continue;
				}
				request = m_requests.front();
				m_requests.pop_front();
				pSource = m_source;
				m_runningGeneration = pSource->generation;
				m_runningKey = request.key;
				m_cookie = {};
				m_processing = true;
			}

			if (ctx && (!pLoadedSource || pLoadedSource->generation != pSource->generation))
			{
				fz_drop_document(ctx, pDoc);
				pDoc = nullptr;
				if (pFile)
					fclose(pFile);
				pFile = nullptr;
				pLoadedSource = pSource;
				fz_stream* pStream = nullptr;
				fz_var(pStream);
				fz_try(ctx)
				{
					if (pSource->snapshot)
					{
						pStream = fz_open_memory(ctx, pSource->snapshot->data(), pSource->snapshot->size());
						pDoc = fz_open_document_with_stream(ctx, "application/pdf", pStream);
					}
					else
					{
						HANDLE hFile = INVALID_HANDLE_VALUE;
						if (!::DuplicateHandle(::GetCurrentProcess(), pSource->hFile, ::GetCurrentProcess(),
							&hFile, 0, FALSE, DUPLICATE_SAME_ACCESS))
							fz_throw(ctx, FZ_ERROR_GENERIC, "Cannot duplicate render file");
						const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(hFile), _O_RDONLY | _O_BINARY);
						if (fd < 0)
						{
							::CloseHandle(hFile);
							fz_throw(ctx, FZ_ERROR_GENERIC, "Cannot open render file descriptor");
						}
						pFile = _fdopen(fd, "rb");
						if (!pFile)
						{
							_close(fd);
							fz_throw(ctx, FZ_ERROR_GENERIC, "Cannot open render file stream");
						}
						// DuplicateHandle 共享文件位置，每次重新打开前显式归零。
						if (_fseeki64(pFile, 0, SEEK_SET) != 0)
							fz_throw(ctx, FZ_ERROR_GENERIC, "Cannot seek render file");
						pStream = fz_open_file_ptr_no_close(ctx, pFile);
						pDoc = fz_open_document_with_stream(ctx, "application/pdf", pStream);
					}
					if (fz_needs_password(ctx, pDoc) && (pSource->password.empty() ||
						!fz_authenticate_password(ctx, pDoc, pSource->password.data())))
						fz_throw(ctx, FZ_ERROR_GENERIC, "Cannot authenticate render document");
				}
				fz_always(ctx)
				{
					fz_drop_stream(ctx, pStream);
				}
				fz_catch(ctx)
				{
					fz_drop_document(ctx, pDoc);
					pDoc = nullptr;
					if (pFile)
						fclose(pFile);
					pFile = nullptr;
				}
			}

			auto pResult = std::make_unique<PDFPageRenderResult>();
			pResult->generation = pSource->generation;
			pResult->key = request.key;
			bool shouldRender = false;
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_hasDocument = pDoc != nullptr;
				shouldRender = !m_cookie.abort && wantedLocked(pSource->generation, request.key);
			}
			if (ctx && pDoc && shouldRender)
				pResult->hBitmap = render(ctx, pDoc, request);

			HWND notifyWnd = nullptr;
			{
				std::lock_guard<std::mutex> lock(m_mutex);
				m_processing = false;
				if (!m_cookie.abort && wantedLocked(pSource->generation, request.key))
				{
					if (!pResult->hBitmap)
						m_failed.insert(request.key);
					m_results.push_back(std::move(pResult));
					notifyWnd = m_notifyWnd;
				}
				m_changed.notify_all();
			}
			if (notifyWnd)
				::PostMessage(notifyWnd, WM_PAGE_RENDER_READY, 0, 0);
		}
	}
	catch (...)
	{
		// C++ 分配失败不能逃出线程入口，也不能令 Pause/退出一直等待。
		std::lock_guard<std::mutex> lock(m_mutex);
		m_stopping = true;
		cancelLocked();
	}
	if (ctx)
	{
		fz_drop_document(ctx, pDoc);
		fz_drop_context(ctx);
	}
	if (pFile)
		fclose(pFile);
	HWND notifyWnd = nullptr;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		m_stopped = true;
		m_processing = false;
		m_hasDocument = false;
		notifyWnd = m_notifyWnd;
		m_changed.notify_all();
	}
	if (notifyWnd)
		::PostMessage(notifyWnd, WM_PAGE_RENDER_READY, 0, 0);
}
