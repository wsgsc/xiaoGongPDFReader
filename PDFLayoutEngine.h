// PDFLayoutEngine.h: 单双页连续滚动排版、坐标变换与页面超链接命中测试引擎
//

#pragma once

#include <afxwin.h>
#include <afxmt.h>
#include <vector>
#include <mupdf/fitz.h>
#include "DpiHelper.h"
#include "PDFDocument.h"

struct QuadPointF
{
	float x;
	float y;
};

int ClampRenderDimension(float value);
bool CalculatePageCacheRenderSize(float pageWidth, float pageHeight, float viewScale,
	int& outWidth, int& outHeight, float& outRenderScale);
fz_matrix BuildPageRenderMatrix(const fz_rect& bounds, float scale, int rotation);
QuadPointF TransformPdfPointToBitmap(float x, float y, const fz_rect& bounds,
	int rotation, float scale);
CRect TransformQuadToBitmapRect(const fz_quad& quad, const fz_rect& bounds,
	int rotation, float scale);
bool TryGetDocumentPageBaseBounds(CPDFDocument* pDoc, int pageNumber,
	fz_rect& outBounds, CCriticalSection* pRenderLock);

enum class PdfLinkKind
{
	None = 0,
	Internal,
	External
};

struct PdfLinkHit
{
	PdfLinkKind kind = PdfLinkKind::None;
	int targetPage = -1;
	float targetX = -1.0f;
	float targetY = -1.0f;
	CString externalUri;
};

class CPDFLayoutEngine
{
public:
	static constexpr int BASE_PAGE_SPACING = 10;
	static constexpr int BASE_SPREAD_GAP = 14;
	static constexpr int BASE_FIT_WIDTH_SIDE_PADDING = 12;
	static constexpr int BASE_VIEW_MARGIN = 20;

	static int PageSpacing(UINT dpi) { return DpiScale(BASE_PAGE_SPACING, dpi); }
	static int SpreadGap(UINT dpi) { return DpiScale(BASE_SPREAD_GAP, dpi); }

	CPDFLayoutEngine() = default;

	void Clear();
	bool IsEmpty() const { return m_pageYPositions.empty(); }
	size_t PageCount() const { return m_pageYPositions.size(); }

	const std::vector<int>& GetPageYPositions() const { return m_pageYPositions; }
	const std::vector<int>& GetPageHeights() const { return m_pageHeights; }
	const std::vector<int>& GetPageRowTops() const { return m_pageRowTops; }
	const std::vector<int>& GetPageRowHeights() const { return m_pageRowHeights; }
	int GetTotalScrollHeight() const { return m_totalScrollHeight; }
	int GetTotalScrollWidth() const { return m_totalScrollWidth; }

	void CalculatePagePositions(CPDFDocument* pDoc, CSize viewSize, UINT dpi,
		bool recalcScale, CCriticalSection* pRenderLock);

	float ComputeZoomBaseForStep(const CPDFDocument* pDoc, CSize viewSize, UINT dpi) const;

	void GetLayoutRowPages(const CPDFDocument* pDoc, int pageNumber,
		int& outLeftPage, int& outRightPage) const;
	bool IsSameLayoutRow(const CPDFDocument* pDoc, int pageA, int pageB) const;
	int GetPrevSpreadPage(const CPDFDocument* pDoc, int pageNumber) const;
	int GetNextSpreadPage(const CPDFDocument* pDoc, int pageNumber) const;

	int GetLayoutRowPixelWidth(const CPDFDocument* pDoc, int pageNumber, UINT dpi) const;
	int GetVisibleHorizontalContentWidth(const CPDFDocument* pDoc, int viewHeight, UINT dpi) const;
	int GetPageAtPosition(const CPDFDocument* pDoc, int yPos) const;

	bool GetPageViewPlacement(CPDFDocument* pDoc, int pageNumber, int viewWidth,
		CPoint panOffset, UINT dpi, int& outOffsetX, int& outOffsetY,
		int* pOutWidth = nullptr, int* pOutHeight = nullptr,
		CCriticalSection* pRenderLock = nullptr) const;

	int GetPageAtViewPoint(CPDFDocument* pDoc, CPoint viewPt, int viewWidth,
		CPoint panOffset, UINT dpi, bool allowNearestFallback = true,
		CCriticalSection* pRenderLock = nullptr) const;

	bool GetPageTransform(CPDFDocument* pDoc, int pageNumber, int viewWidth,
		CPoint panOffset, UINT dpi, fz_rect& outBounds, float& outScale,
		int& outOffsetX, int& outOffsetY,
		CCriticalSection* pRenderLock = nullptr) const;

	bool ScreenPointToPdfCoords(CPDFDocument* pDoc, CPoint viewPt, int pageNumber,
		int viewWidth, CPoint panOffset, UINT dpi, float& outPdfX, float& outPdfY,
		CCriticalSection* pRenderLock = nullptr) const;

private:
	std::vector<int> m_pageYPositions;
	std::vector<int> m_pageHeights;
	std::vector<int> m_pageRowTops;
	std::vector<int> m_pageRowHeights;
	int m_totalScrollHeight = 0;
	int m_totalScrollWidth = 0;
};

class CPDFLinkHitTester
{
public:
	void Invalidate();
	bool HitTest(CPDFDocument* pDoc, const CPDFLayoutEngine& layout,
		CPoint viewPt, int viewWidth, CPoint panOffset, UINT dpi,
		CCriticalSection& renderLock, PdfLinkHit& outHit);

private:
	struct CachedPageLinkItem
	{
		fz_rect rect = { 0.0f, 0.0f, 0.0f, 0.0f };
		PdfLinkHit hit;
	};

	void ensurePageLinksCached(CPDFDocument* pDoc, int pageNumber, CCriticalSection& renderLock);

	int m_cachedPage = -1;
	fz_document* m_cachedDoc = nullptr;
	std::vector<CachedPageLinkItem> m_cachedLinks;
};
