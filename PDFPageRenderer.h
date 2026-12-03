#pragma once

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include "PDFDocument.h"

constexpr UINT WM_PAGE_RENDER_READY = WM_APP + 110;

struct PDFPageRenderRequest
{
	PageCacheKey key;
	fz_rect bounds = {};
	float scale = 0.0f;
};

struct PDFPageRenderResult
{
	PDFPageRenderResult() = default;
	PDFPageRenderResult(const PDFPageRenderResult&) = delete;
	PDFPageRenderResult& operator=(const PDFPageRenderResult&) = delete;
	ULONGLONG generation = 0;
	PageCacheKey key;
	HBITMAP hBitmap = nullptr;
	~PDFPageRenderResult()
	{
		if (hBitmap)
			::DeleteObject(hBitmap);
	}
};

// 单工作线程；请求和完成队列有界，窗口消息只用于唤醒，不转移裸指针所有权。
class CPDFPageRenderer
{
public:
	~CPDFPageRenderer();
	bool SetRequests(HWND notifyWnd, std::shared_ptr<const PDFRenderSource> pSource,
		const std::vector<PDFPageRenderRequest>& requests);
	std::vector<std::unique_ptr<PDFPageRenderResult>> TakeResults();
	void Cancel();
	void Pause();
	void Resume();
	bool IsPaused();
	void BeginShutdown();
	bool IsStopped();
	void Stop();

private:
	void cancelLocked();
	void run();
	HBITMAP render(fz_context* ctx, fz_document* pDoc, const PDFPageRenderRequest& request);
	bool wantedLocked(ULONGLONG generation, const PageCacheKey& key) const;

	std::mutex m_mutex;
	std::condition_variable m_changed;
	std::thread m_thread;
	HWND m_notifyWnd = nullptr;
	bool m_stopping = false;
	bool m_stopped = true;
	bool m_processing = false;
	bool m_hasDocument = false;
	bool m_resetDocument = false;
	int m_pauseCount = 0;
	std::shared_ptr<const PDFRenderSource> m_source;
	std::deque<PDFPageRenderRequest> m_requests;
	std::set<PageCacheKey> m_wanted;
	std::set<PageCacheKey> m_failed;
	std::deque<std::unique_ptr<PDFPageRenderResult>> m_results;
	ULONGLONG m_runningGeneration = 0;
	PageCacheKey m_runningKey;
	fz_cookie m_cookie = {};
};
