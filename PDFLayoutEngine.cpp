// PDFLayoutEngine.cpp: 单双页连续滚动排版、坐标变换与页面超链接命中测试引擎实现
//

#include "pch.h"
#include "framework.h"
#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <mupdf/fitz.h>
#include "PDFLayoutEngine.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{
	constexpr float FIT_WIDTH_FACTOR = 0.99f;

	float FitWidthScale(int viewWidth, float pageWidth, int sidePadding)
	{
		return pageWidth > 0.0f ?
			max(1, viewWidth - 2 * sidePadding) / pageWidth * FIT_WIDTH_FACTOR : 1.0f;
	}
}

int ClampRenderDimension(float value)
{
	const int dimension = static_cast<int>(value);
	return (dimension > 0) ? dimension : 1;
}

bool CalculatePageCacheRenderSize(float pageWidth, float pageHeight, float viewScale,
	int& outWidth, int& outHeight, float& outRenderScale)
{
	outWidth = 0;
	outHeight = 0;
	outRenderScale = 0.0f;
	if (!std::isfinite(pageWidth) || !std::isfinite(pageHeight) || !std::isfinite(viewScale) ||
		pageWidth <= 0.0f || pageHeight <= 0.0f || viewScale <= 0.0f)
	{
		return false;
	}

	// 先以 double 限制缩放，再转换为整数，防止浮点转整数及 stride/像素乘法溢出。
	constexpr int MAX_BITMAP_DIMENSION = 16384;
	constexpr size_t MAX_PIXELS = CPDFDocument::MAX_PAGE_BITMAP_BYTES / 4;
	double renderScale = viewScale;
	renderScale = min(renderScale, static_cast<double>(MAX_BITMAP_DIMENSION) / pageWidth);
	renderScale = min(renderScale, static_cast<double>(MAX_BITMAP_DIMENSION) / pageHeight);
	renderScale = min(renderScale,
		std::sqrt(static_cast<double>(MAX_PIXELS) / (static_cast<double>(pageWidth) * pageHeight)));
	outRenderScale = static_cast<float>(renderScale);
	if (!std::isfinite(outRenderScale) || outRenderScale <= 0.0f)
		return false;

	// float 舍入可能使缩放略微超过边界，向零收缩后再求实际渲染尺寸。
	if (static_cast<double>(outRenderScale) > renderScale)
		outRenderScale = std::nextafter(outRenderScale, 0.0f);
	outWidth = max(1, static_cast<int>(static_cast<double>(pageWidth) * outRenderScale));
	outHeight = max(1, static_cast<int>(static_cast<double>(pageHeight) * outRenderScale));
	return outWidth <= MAX_BITMAP_DIMENSION && outHeight <= MAX_BITMAP_DIMENSION &&
		static_cast<size_t>(outWidth) <= MAX_PIXELS / static_cast<size_t>(outHeight);
}

fz_matrix BuildPageRenderMatrix(const fz_rect& bounds, float scale, int rotation)
{
	const int normRotation = ((rotation % 360) + 360) % 360;
	fz_matrix ctm = fz_scale(scale, scale);
	if (normRotation != 0)
	{
		fz_matrix rotate = fz_rotate(static_cast<float>(normRotation));
		if (normRotation == 90)
			rotate = fz_pre_translate(rotate, -bounds.x0, -bounds.y1);
		else if (normRotation == 180)
			rotate = fz_pre_translate(rotate, -bounds.x1, -bounds.y1);
		else if (normRotation == 270)
			rotate = fz_pre_translate(rotate, -bounds.x1, -bounds.y0);
		ctm = fz_concat(rotate, ctm);
	}
	else if (bounds.x0 != 0.0f || bounds.y0 != 0.0f)
	{
		ctm = fz_pre_translate(ctm, -bounds.x0, -bounds.y0);
	}
	return ctm;
}

QuadPointF TransformPdfPointToBitmap(float x, float y, const fz_rect& bounds,
	int rotation, float scale)
{
	const float localX = x - bounds.x0;
	const float localY = y - bounds.y0;
	const float pageWidth = bounds.x1 - bounds.x0;
	const float pageHeight = bounds.y1 - bounds.y0;

	switch ((rotation % 360 + 360) % 360)
	{
	case 90:
		return { (pageHeight - localY) * scale, localX * scale };
	case 180:
		return { (pageWidth - localX) * scale, (pageHeight - localY) * scale };
	case 270:
		return { localY * scale, (pageWidth - localX) * scale };
	default:
		return { localX * scale, localY * scale };
	}
}

CRect TransformQuadToBitmapRect(const fz_quad& quad, const fz_rect& bounds,
	int rotation, float scale)
{
	const QuadPointF points[] = {
		TransformPdfPointToBitmap(quad.ul.x, quad.ul.y, bounds, rotation, scale),
		TransformPdfPointToBitmap(quad.ur.x, quad.ur.y, bounds, rotation, scale),
		TransformPdfPointToBitmap(quad.ll.x, quad.ll.y, bounds, rotation, scale),
		TransformPdfPointToBitmap(quad.lr.x, quad.lr.y, bounds, rotation, scale)
	};

	float minX = points[0].x;
	float maxX = points[0].x;
	float minY = points[0].y;
	float maxY = points[0].y;
	for (int i = 1; i < _countof(points); ++i)
	{
		minX = min(minX, points[i].x);
		maxX = max(maxX, points[i].x);
		minY = min(minY, points[i].y);
		maxY = max(maxY, points[i].y);
	}

	return CRect(static_cast<int>(std::floor(minX)), static_cast<int>(std::floor(minY)),
		static_cast<int>(std::ceil(maxX)), static_cast<int>(std::ceil(maxY)));
}

bool TryGetDocumentPageBaseBounds(CPDFDocument* pDoc, int pageNumber,
	fz_rect& outBounds, CCriticalSection* pRenderLock)
{
	if (!pDoc || !pDoc->IsOpen())
		return false;

	if (pDoc->GetPageBaseBounds(pageNumber, outBounds))
		return true;

	fz_context* ctx = pDoc->GetContext();
	fz_document* doc = pDoc->GetDocument();
	const int totalPages = pDoc->GetTotalPages();
	if (!ctx || !doc || pageNumber < 0 || pageNumber >= totalPages)
		return false;

	fz_page* pPage = nullptr;
	bool gotBounds = false;
	fz_var(pPage);
	fz_var(gotBounds);
	CSingleLock lock(pRenderLock, pRenderLock != nullptr);
	fz_try(ctx)
	{
		pPage = fz_load_page(ctx, doc, pageNumber);
		if (pPage)
		{
			outBounds = fz_bound_page(ctx, pPage);
			gotBounds = true;
		}
	}
	fz_always(ctx)
	{
		if (pPage)
			fz_drop_page(ctx, pPage);
	}
	fz_catch(ctx)
	{
		gotBounds = false;
	}
	return gotBounds;
}

// ============================================================================
// CPDFLayoutEngine 实现
// ============================================================================

void CPDFLayoutEngine::Clear()
{
	m_pageYPositions.clear();
	m_pageHeights.clear();
	m_pageRowTops.clear();
	m_pageRowHeights.clear();
	m_totalScrollHeight = 0;
	m_totalScrollWidth = 0;
}

void CPDFLayoutEngine::GetLayoutRowPages(const CPDFDocument* pDoc, int pageNumber,
	int& outLeftPage, int& outRightPage) const
{
	const int totalPages = pDoc ? pDoc->GetTotalPages() : 0;
	outLeftPage = max(0, min(pageNumber, max(0, totalPages - 1)));
	outRightPage = -1;
	if (!pDoc || totalPages <= 0 || pDoc->GetLayoutMode() == LAYOUT_SINGLE_CONTINUOUS)
		return;

	if (pDoc->GetLayoutMode() == LAYOUT_TWO_PAGE_SPREAD)
	{
		outLeftPage = (outLeftPage / 2) * 2;
		outRightPage = (outLeftPage + 1 < totalPages) ? (outLeftPage + 1) : -1;
	}
}

bool CPDFLayoutEngine::IsSameLayoutRow(const CPDFDocument* pDoc, int pageA, int pageB) const
{
	const int totalPages = pDoc ? pDoc->GetTotalPages() : 0;
	if (!pDoc || pageA < 0 || pageB < 0 || pageA >= totalPages || pageB >= totalPages)
		return false;
	if (pageA == pageB)
		return true;
	int leftP = -1;
	int rightP = -1;
	GetLayoutRowPages(pDoc, pageA, leftP, rightP);
	return (pageB == leftP || pageB == rightP);
}

int CPDFLayoutEngine::GetPrevSpreadPage(const CPDFDocument* pDoc, int pageNumber) const
{
	const int totalPages = pDoc ? pDoc->GetTotalPages() : 0;
	if (!pDoc || totalPages <= 0)
		return 0;
	if (pDoc->GetLayoutMode() == LAYOUT_SINGLE_CONTINUOUS || totalPages <= 1)
		return max(0, pageNumber - 1);

	int leftP = 0;
	int rightP = -1;
	GetLayoutRowPages(pDoc, pageNumber, leftP, rightP);
	if (leftP <= 0)
		return 0;

	int prevLeft = 0;
	int prevRight = -1;
	GetLayoutRowPages(pDoc, leftP - 1, prevLeft, prevRight);
	return prevLeft;
}

int CPDFLayoutEngine::GetNextSpreadPage(const CPDFDocument* pDoc, int pageNumber) const
{
	const int totalPages = pDoc ? pDoc->GetTotalPages() : 0;
	if (!pDoc || totalPages <= 0)
		return 0;
	if (pDoc->GetLayoutMode() == LAYOUT_SINGLE_CONTINUOUS || totalPages <= 1)
		return min(totalPages - 1, pageNumber + 1);

	int leftP = 0;
	int rightP = -1;
	GetLayoutRowPages(pDoc, pageNumber, leftP, rightP);
	const int nextCandidate = (rightP >= 0) ? (rightP + 1) : (leftP + 1);
	return (nextCandidate < totalPages) ? nextCandidate : pageNumber;
}

float CPDFLayoutEngine::ComputeZoomBaseForStep(
	const CPDFDocument* pDoc, CSize viewSize, UINT dpi) const
{
	if (!pDoc)
		return 1.0f;
	if (pDoc->GetZoomMode() == ZOOM_CUSTOM)
		return pDoc->GetCustomZoom();
	if (viewSize.cx <= 0 || viewSize.cy <= 0)
		return pDoc->GetCustomZoom();

	const int totalPages = pDoc->GetTotalPages();
	float maxRowPtWidth = pDoc->GetMaxPageWidth();
	int rowGapPx = 0;
	if (pDoc->GetLayoutMode() == LAYOUT_TWO_PAGE_SPREAD && pDoc->HasPageBoundsCache())
	{
		maxRowPtWidth = 0.0f;
		int idx = 0;
		while (idx < totalPages)
		{
			int leftP = idx;
			int rightP = -1;
			GetLayoutRowPages(pDoc, idx, leftP, rightP);
			float wL = 0.0f, hL = 0.0f;
			pDoc->GetPageBounds(leftP, wL, hL);
			float rowW = wL;
			if (rightP >= 0)
			{
				float wR = 0.0f, hR = 0.0f;
				pDoc->GetPageBounds(rightP, wR, hR);
				rowW += wR;
			}
			else
			{
				rowW += wL;
			}
			if (rowW > maxRowPtWidth)
				maxRowPtWidth = rowW;
			idx = (rightP >= 0) ? (rightP + 1) : (leftP + 1);
		}
		rowGapPx = SpreadGap(dpi);
	}

	const int marginPx = 2 * DpiScale(BASE_VIEW_MARGIN, dpi);
	const int contentViewWidth = max(1, viewSize.cx - marginPx - rowGapPx);
	const float baseScale = (maxRowPtWidth > 0.0f) ?
		(static_cast<float>(contentViewWidth) / maxRowPtWidth * 0.95f) : 1.0f;
	const float uniformScale = pDoc->GetUniformScale();
	if (baseScale > 0.0f && uniformScale > 0.0f)
		return uniformScale / baseScale;
	return pDoc->GetCustomZoom();
}

void CPDFLayoutEngine::CalculatePagePositions(CPDFDocument* pDoc, CSize viewSize,
	UINT dpi, bool recalcScale, CCriticalSection* pRenderLock)
{
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		Clear();
		return;
	}

	const int totalPages = pDoc->GetTotalPages();
	fz_context* ctx = pDoc->GetContext();
	fz_document* doc = pDoc->GetDocument();
	const int pageSpacing = PageSpacing(dpi);
	const int spreadGap = SpreadGap(dpi);
	const int marginPx = 2 * DpiScale(BASE_VIEW_MARGIN, dpi);
	const int sidePaddingPx = DpiScale(BASE_FIT_WIDTH_SIDE_PADDING, dpi);

	m_pageYPositions.assign(totalPages, 0);
	m_pageHeights.assign(totalPages, 0);
	m_pageRowTops.assign(totalPages, 0);
	m_pageRowHeights.assign(totalPages, 0);

	const int viewWidth = max(1, viewSize.cx - marginPx);

	if (!pDoc->HasPageBoundsCache())
	{
		CSingleLock lock(pRenderLock, pRenderLock != nullptr);
		pDoc->CachePagesBounds();
	}

	auto getEffectivePagePtSize = [&](int pageIdx, float& outWidth, float& outHeight) -> bool
	{
		outWidth = 0.0f;
		outHeight = 0.0f;
		if (pDoc->GetPageBounds(pageIdx, outWidth, outHeight) &&
			outWidth > 0.0f && outHeight > 0.0f)
		{
			return true;
		}
		if (!ctx || !doc)
			return false;

		fz_page* page = nullptr;
		bool ok = false;
		fz_var(page);
		fz_var(ok);
		CSingleLock lock(pRenderLock, pRenderLock != nullptr);
		fz_try(ctx)
		{
			page = fz_load_page(ctx, doc, pageIdx);
			if (page)
			{
				fz_rect bounds = fz_bound_page(ctx, page);
				float w = bounds.x1 - bounds.x0;
				float h = bounds.y1 - bounds.y0;
				const int rotation = pDoc->GetPageRotation(pageIdx);
				if (rotation == 90 || rotation == 270)
					std::swap(w, h);
				outWidth = w;
				outHeight = h;
				ok = (w > 0.0f && h > 0.0f);
			}
		}
		fz_always(ctx)
		{
			if (page)
				fz_drop_page(ctx, page);
		}
		fz_catch(ctx)
		{
			ok = false;
		}
		return ok;
	};

	float maxRowPtWidth = 0.0f;
	const bool isTwoPageSpread = (pDoc->GetLayoutMode() == LAYOUT_TWO_PAGE_SPREAD);
	if (!isTwoPageSpread)
	{
		if (pDoc->HasPageBoundsCache())
		{
			maxRowPtWidth = pDoc->GetMaxPageWidth();
		}
		else
		{
			for (int i = 0; i < totalPages; ++i)
			{
				float w = 0.0f, h = 0.0f;
				if (getEffectivePagePtSize(i, w, h) && w > maxRowPtWidth)
					maxRowPtWidth = w;
			}
		}
	}
	else
	{
		int idx = 0;
		while (idx < totalPages)
		{
			int leftP = idx;
			int rightP = -1;
			GetLayoutRowPages(pDoc, idx, leftP, rightP);
			float wL = 0.0f, hL = 0.0f;
			getEffectivePagePtSize(leftP, wL, hL);
			float rowW = wL;
			if (rightP >= 0)
			{
				float wR = 0.0f, hR = 0.0f;
				getEffectivePagePtSize(rightP, wR, hR);
				rowW += wR;
			}
			else
			{
				rowW += wL;
			}
			if (rowW > maxRowPtWidth)
				maxRowPtWidth = rowW;
			idx = (rightP >= 0) ? (rightP + 1) : (leftP + 1);
		}
	}

	float uniformScale = pDoc->GetUniformScale();
	if (recalcScale || uniformScale <= 0.0f)
	{
		const int rowGapPx = isTwoPageSpread ? spreadGap : 0;
		const int availViewWidth = max(1, viewWidth - rowGapPx);
		const float baseScale = (maxRowPtWidth > 0.0f) ?
			(static_cast<float>(availViewWidth) / maxRowPtWidth * 0.95f) : 1.0f;
		uniformScale = baseScale * pDoc->GetCustomZoom();

		const ZoomMode zoomMode = pDoc->GetZoomMode();
		if (zoomMode == ZOOM_FIT_WIDTH)
		{
			uniformScale = FitWidthScale(max(1, viewSize.cx - rowGapPx), maxRowPtWidth, sidePaddingPx);
		}
		else if (zoomMode == ZOOM_FIT_PAGE)
		{
			const int viewHeight = max(1, viewSize.cy - marginPx);
			float fitScale = 0.0f;
			int idx = 0;
			while (idx < totalPages)
			{
				int leftP = idx;
				int rightP = -1;
				GetLayoutRowPages(pDoc, idx, leftP, rightP);
				float wL = 0.0f, hL = 0.0f;
				const bool okL = getEffectivePagePtSize(leftP, wL, hL);
				float rowPtW = wL;
				float rowPtH = hL;
				if (rightP >= 0)
				{
					float wR = 0.0f, hR = 0.0f;
					if (getEffectivePagePtSize(rightP, wR, hR))
					{
						rowPtW += wR;
						rowPtH = max(rowPtH, hR);
					}
				}
				else if (isTwoPageSpread)
				{
					rowPtW += wL;
				}
				if (okL && rowPtW > 0.0f && rowPtH > 0.0f)
				{
					const int rowAvailW = max(1, viewWidth - (isTwoPageSpread ? spreadGap : 0));
					const float rowScale = min(
						static_cast<float>(rowAvailW) / rowPtW,
						static_cast<float>(viewHeight) / rowPtH);
					if (fitScale == 0.0f || rowScale < fitScale)
						fitScale = rowScale;
				}
				idx = (rightP >= 0) ? (rightP + 1) : (leftP + 1);
			}
			if (fitScale > 0.0f)
				uniformScale = fitScale * 0.95f;
		}
		pDoc->SetUniformScale(uniformScale);
	}

	int currentY = pageSpacing;
	int maxRowWidthPx = 0;
	int idx = 0;
	while (idx < totalPages)
	{
		int leftP = idx;
		int rightP = -1;
		GetLayoutRowPages(pDoc, idx, leftP, rightP);

		float wL = 0.0f, hL = 0.0f;
		getEffectivePagePtSize(leftP, wL, hL);
		const int wLeftPx = ClampRenderDimension(wL * uniformScale);
		const int hLeftPx = max(0, static_cast<int>(hL * uniformScale));

		if (rightP >= 0)
		{
			float wR = 0.0f, hR = 0.0f;
			getEffectivePagePtSize(rightP, wR, hR);
			const int wRightPx = ClampRenderDimension(wR * uniformScale);
			const int hRightPx = max(0, static_cast<int>(hR * uniformScale));
			const int rowHeight = max(hLeftPx, hRightPx);
			const int rowWidthPx = wLeftPx + spreadGap + wRightPx;

			m_pageRowTops[leftP] = currentY;
			m_pageRowTops[rightP] = currentY;
			m_pageRowHeights[leftP] = rowHeight;
			m_pageRowHeights[rightP] = rowHeight;
			m_pageHeights[leftP] = hLeftPx;
			m_pageHeights[rightP] = hRightPx;
			m_pageYPositions[leftP] = currentY + (rowHeight - hLeftPx) / 2;
			m_pageYPositions[rightP] = currentY + (rowHeight - hRightPx) / 2;

			maxRowWidthPx = max(maxRowWidthPx, rowWidthPx);
			currentY += rowHeight + pageSpacing;
			idx = rightP + 1;
		}
		else
		{
			m_pageRowTops[leftP] = currentY;
			m_pageRowHeights[leftP] = hLeftPx;
			m_pageHeights[leftP] = hLeftPx;
			m_pageYPositions[leftP] = currentY;

			const int soloRowWidthPx = isTwoPageSpread ?
				(wLeftPx + spreadGap + wLeftPx) : wLeftPx;
			maxRowWidthPx = max(maxRowWidthPx, soloRowWidthPx);
			currentY += hLeftPx + pageSpacing;
			idx = leftP + 1;
		}
	}

	m_totalScrollHeight = currentY;
	m_totalScrollWidth = maxRowWidthPx;
}

int CPDFLayoutEngine::GetLayoutRowPixelWidth(
	const CPDFDocument* pDoc, int pageNumber, UINT dpi) const
{
	if (!pDoc || !pDoc->IsOpen())
		return 0;

	const int totalPages = pDoc->GetTotalPages();
	if (pageNumber < 0 || pageNumber >= totalPages)
		return 0;

	int leftP = pageNumber;
	int rightP = -1;
	GetLayoutRowPages(pDoc, pageNumber, leftP, rightP);

	float wL = 0.0f, hL = 0.0f;
	if (!pDoc->GetPageBounds(leftP, wL, hL))
		return 0;

	const float uniformScale = pDoc->GetUniformScale();
	const int spreadGap = SpreadGap(dpi);
	const int leftWidthPx = ClampRenderDimension(wL * uniformScale);
	int rowW = leftWidthPx;
	if (rightP >= 0)
	{
		float wR = 0.0f, hR = 0.0f;
		if (!pDoc->GetPageBounds(rightP, wR, hR))
			return 0;
		rowW += spreadGap + ClampRenderDimension(wR * uniformScale);
	}
	else if (pDoc->GetLayoutMode() == LAYOUT_TWO_PAGE_SPREAD)
	{
		rowW += spreadGap + leftWidthPx;
	}
	return rowW;
}

int CPDFLayoutEngine::GetVisibleHorizontalContentWidth(
	const CPDFDocument* pDoc, int viewHeight, UINT dpi) const
{
	if (!pDoc || !pDoc->IsOpen())
		return 0;

	const int totalPages = pDoc->GetTotalPages();
	if (totalPages <= 0)
		return 0;
	if (m_pageRowTops.size() != static_cast<size_t>(totalPages) ||
		m_pageRowHeights.size() != static_cast<size_t>(totalPages))
	{
		return m_totalScrollWidth;
	}

	const int visibleTop = max(0, pDoc->GetScrollPosition());
	const int visibleBottom = visibleTop + max(1, viewHeight);
	auto first = std::lower_bound(m_pageRowTops.begin(), m_pageRowTops.end(), visibleTop);
	int firstIndex = static_cast<int>(first - m_pageRowTops.begin());
	if (firstIndex >= totalPages)
		firstIndex = totalPages - 1;
	if (firstIndex > 0)
		--firstIndex;
	while (firstIndex > 0 && m_pageRowTops[firstIndex - 1] == m_pageRowTops[firstIndex])
		--firstIndex;

	int visibleWidth = 0;
	bool boundsMissing = false;
	int idx = max(0, firstIndex);
	while (idx < totalPages && m_pageRowTops[idx] <= visibleBottom)
	{
		int leftP = idx;
		int rightP = -1;
		GetLayoutRowPages(pDoc, idx, leftP, rightP);
		if (m_pageRowTops[leftP] + m_pageRowHeights[leftP] >= visibleTop)
		{
			const int rowW = GetLayoutRowPixelWidth(pDoc, leftP, dpi);
			if (rowW <= 0)
			{
				boundsMissing = true;
				break;
			}
			visibleWidth = max(visibleWidth, rowW);
		}
		idx = (rightP >= 0) ? (rightP + 1) : (leftP + 1);
	}

	if (boundsMissing)
		return m_totalScrollWidth;

	const int curPage = pDoc->GetCurrentPage();
	if (visibleWidth <= 0 && curPage >= 0 && curPage < totalPages)
	{
		const int curRowW = GetLayoutRowPixelWidth(pDoc, curPage, dpi);
		if (curRowW > 0)
			visibleWidth = curRowW;
	}
	return visibleWidth;
}

int CPDFLayoutEngine::GetPageAtPosition(const CPDFDocument* pDoc, int yPos) const
{
	const int totalPages = pDoc ? pDoc->GetTotalPages() : 0;
	if (!pDoc || totalPages <= 0 ||
		static_cast<int>(m_pageRowTops.size()) < totalPages ||
		static_cast<int>(m_pageHeights.size()) < totalPages)
	{
		return 0;
	}

	auto it = std::upper_bound(m_pageRowTops.begin(),
		m_pageRowTops.begin() + totalPages, yPos);
	int idx = static_cast<int>(it - m_pageRowTops.begin()) - 1;
	if (idx < 0)
		idx = 0;
	if (idx >= totalPages)
		idx = totalPages - 1;

	int leftPage = idx;
	int rightPage = -1;
	GetLayoutRowPages(pDoc, idx, leftPage, rightPage);
	return leftPage;
}

bool CPDFLayoutEngine::GetPageViewPlacement(CPDFDocument* pDoc, int pageNumber, int viewWidth,
	CPoint panOffset, UINT dpi, int& outOffsetX, int& outOffsetY,
	int* pOutWidth, int* pOutHeight, CCriticalSection* pRenderLock) const
{
	if (!pDoc || !pDoc->IsOpen())
		return false;

	const int totalPages = pDoc->GetTotalPages();
	const float uniformScale = pDoc->GetUniformScale();
	if (pageNumber < 0 || pageNumber >= totalPages ||
		pageNumber >= static_cast<int>(m_pageYPositions.size()) || uniformScale <= 0.0f)
	{
		return false;
	}

	auto getPixelSize = [&](int pIdx, int& outW, int& outH) -> bool
	{
		float wPt = 0.0f;
		float hPt = 0.0f;
		if (!pDoc->GetPageBounds(pIdx, wPt, hPt))
		{
			fz_rect base = {};
			if (!TryGetDocumentPageBaseBounds(pDoc, pIdx, base, pRenderLock))
				return false;
			wPt = base.x1 - base.x0;
			hPt = base.y1 - base.y0;
			const int rot = pDoc->GetPageRotation(pIdx);
			if (rot == 90 || rot == 270)
				std::swap(wPt, hPt);
		}
		outW = ClampRenderDimension(wPt * uniformScale);
		outH = ClampRenderDimension(hPt * uniformScale);
		return true;
	};

	int pageW = 0;
	int pageH = 0;
	if (!getPixelSize(pageNumber, pageW, pageH))
		return false;

	int leftP = pageNumber;
	int rightP = -1;
	GetLayoutRowPages(pDoc, pageNumber, leftP, rightP);

	const int spreadGap = SpreadGap(dpi);
	int rowWidth = pageW;
	int offsetInRow = 0;
	if (rightP >= 0)
	{
		int wLeft = pageW;
		int hLeft = pageH;
		int wRight = pageW;
		int hRight = pageH;
		if (pageNumber == leftP)
		{
			if (!getPixelSize(rightP, wRight, hRight))
				wRight = pageW;
		}
		else
		{
			if (!getPixelSize(leftP, wLeft, hLeft))
				wLeft = pageW;
		}
		rowWidth = wLeft + spreadGap + wRight;
		offsetInRow = (pageNumber == rightP) ? (wLeft + spreadGap) : 0;
	}
	else if (pDoc->GetLayoutMode() == LAYOUT_TWO_PAGE_SPREAD)
	{
		rowWidth = pageW + spreadGap + pageW;
		offsetInRow = 0;
	}

	const int scrollPosH = pDoc->GetHorizontalScrollPosition();
	const int scrollPosV = pDoc->GetScrollPosition();
	const int rowStartX = (rowWidth < viewWidth ? (viewWidth - rowWidth) / 2 :
		-min(scrollPosH, rowWidth - viewWidth)) + panOffset.x;
	outOffsetX = rowStartX + offsetInRow;
	outOffsetY = m_pageYPositions[pageNumber] - scrollPosV + panOffset.y;
	if (pOutWidth)
		*pOutWidth = pageW;
	if (pOutHeight)
		*pOutHeight = pageH;
	return true;
}

int CPDFLayoutEngine::GetPageAtViewPoint(CPDFDocument* pDoc, CPoint viewPt, int viewWidth,
	CPoint panOffset, UINT dpi, bool allowNearestFallback, CCriticalSection* pRenderLock) const
{
	if (!pDoc || !pDoc->IsOpen())
		return -1;

	const int totalPages = pDoc->GetTotalPages();
	if (totalPages <= 0 || static_cast<int>(m_pageRowTops.size()) < totalPages)
		return -1;

	const int docY = viewPt.y + pDoc->GetScrollPosition() - panOffset.y;
	const int basePage = GetPageAtPosition(pDoc, docY);
	int leftP = basePage;
	int rightP = -1;
	GetLayoutRowPages(pDoc, basePage, leftP, rightP);

	int lx = 0, ly = 0, lw = 0, lh = 0;
	const bool okLeft = GetPageViewPlacement(pDoc, leftP, viewWidth, panOffset, dpi,
		lx, ly, &lw, &lh, pRenderLock);
	if (okLeft && CRect(lx, ly, lx + lw, ly + lh).PtInRect(viewPt))
		return leftP;

	int rx = 0, ry = 0, rw = 0, rh = 0;
	const bool okRight = (rightP >= 0) && GetPageViewPlacement(pDoc, rightP, viewWidth, panOffset, dpi,
		rx, ry, &rw, &rh, pRenderLock);
	if (okRight && CRect(rx, ry, rx + rw, ry + rh).PtInRect(viewPt))
		return rightP;

	if (!allowNearestFallback)
		return -1;

	if (okLeft && okRight)
	{
		const int midX = (lx + lw + rx) / 2;
		return (viewPt.x >= midX) ? rightP : leftP;
	}
	return leftP;
}

bool CPDFLayoutEngine::GetPageTransform(CPDFDocument* pDoc, int pageNumber, int viewWidth,
	CPoint panOffset, UINT dpi, fz_rect& outBounds, float& outScale,
	int& outOffsetX, int& outOffsetY, CCriticalSection* pRenderLock) const
{
	if (!pDoc || !TryGetDocumentPageBaseBounds(pDoc, pageNumber, outBounds, pRenderLock))
		return false;
	if (pageNumber < 0 || pageNumber >= static_cast<int>(m_pageYPositions.size()))
		return false;

	outScale = pDoc->GetUniformScale();
	if (!GetPageViewPlacement(pDoc, pageNumber, viewWidth, panOffset, dpi,
		outOffsetX, outOffsetY, nullptr, nullptr, pRenderLock))
	{
		return false;
	}
	return outScale > 0.0f;
}

bool CPDFLayoutEngine::ScreenPointToPdfCoords(CPDFDocument* pDoc, CPoint viewPt, int pageNumber,
	int viewWidth, CPoint panOffset, UINT dpi, float& outPdfX, float& outPdfY,
	CCriticalSection* pRenderLock) const
{
	fz_rect bounds = {};
	float scale = 0.0f;
	int offsetX = 0, offsetY = 0;
	if (!GetPageTransform(pDoc, pageNumber, viewWidth, panOffset, dpi,
		bounds, scale, offsetX, offsetY, pRenderLock))
	{
		return false;
	}

	const float pageWidth = bounds.x1 - bounds.x0;
	const float pageHeight = bounds.y1 - bounds.y0;
	const int rotation = pDoc->GetPageRotation(pageNumber);
	const float effectiveWidth = (rotation == 90 || rotation == 270) ? pageHeight : pageWidth;
	const float effectiveHeight = (rotation == 90 || rotation == 270) ? pageWidth : pageHeight;
	const float localX = max(0.0f, min(effectiveWidth, (viewPt.x - offsetX) / scale));
	const float localY = max(0.0f, min(effectiveHeight, (viewPt.y - offsetY) / scale));

	switch ((rotation % 360 + 360) % 360)
	{
	case 90:
		outPdfX = bounds.x0 + localY;
		outPdfY = bounds.y0 + pageHeight - localX;
		break;
	case 180:
		outPdfX = bounds.x0 + pageWidth - localX;
		outPdfY = bounds.y0 + pageHeight - localY;
		break;
	case 270:
		outPdfX = bounds.x0 + pageWidth - localY;
		outPdfY = bounds.y0 + localX;
		break;
	default:
		outPdfX = bounds.x0 + localX;
		outPdfY = bounds.y0 + localY;
		break;
	}
	return true;
}

// ============================================================================
// CPDFLinkHitTester 实现
// ============================================================================

void CPDFLinkHitTester::Invalidate()
{
	m_cachedPage = -1;
	m_cachedDoc = nullptr;
	m_cachedLinks.clear();
}

void CPDFLinkHitTester::ensurePageLinksCached(
	CPDFDocument* pDoc, int pageNumber, CCriticalSection& renderLock)
{
	if (!pDoc || !pDoc->IsOpen())
	{
		Invalidate();
		return;
	}

	fz_context* ctx = pDoc->GetContext();
	fz_document* doc = pDoc->GetDocument();
	const int totalPages = pDoc->GetTotalPages();
	if (!ctx || !doc || pageNumber < 0 || pageNumber >= totalPages)
	{
		Invalidate();
		return;
	}
	if (m_cachedDoc == doc && m_cachedPage == pageNumber)
		return;

	m_cachedDoc = doc;
	m_cachedPage = pageNumber;
	m_cachedLinks.clear();

	struct RawLinkEntry
	{
		fz_rect rect;
		bool isExternal;
		int destPage;
		float destX;
		float destY;
		std::string utf8Uri;
	};
	std::vector<RawLinkEntry> rawLinks;

	{
		fz_page* pPage = nullptr;
		fz_link* pLinks = nullptr;
		fz_var(pPage);
		fz_var(pLinks);
		CSingleLock lock(&renderLock, TRUE);
		fz_try(ctx)
		{
			pPage = fz_load_page(ctx, doc, pageNumber);
			pLinks = fz_load_links(ctx, pPage);
			for (fz_link* pLink = pLinks; pLink; pLink = pLink->next)
			{
				if (!pLink->uri || !*pLink->uri)
					continue;

				RawLinkEntry entry = {};
				entry.rect = pLink->rect;
				entry.destPage = -1;
				entry.destX = -1.0f;
				entry.destY = -1.0f;
				entry.isExternal = fz_is_external_link(ctx, pLink->uri) != 0;

				if (entry.isExternal)
				{
					entry.utf8Uri.assign(pLink->uri);
					rawLinks.push_back(std::move(entry));
				}
				else
				{
					int resolvedPage = -1;
					float resolvedX = -1.0f;
					float resolvedY = -1.0f;
					fz_var(resolvedPage);
					fz_var(resolvedX);
					fz_var(resolvedY);
					fz_try(ctx)
					{
						const fz_link_dest dest = fz_resolve_link_dest(ctx, doc, pLink->uri);
						if (dest.loc.chapter >= 0 && dest.loc.page >= 0)
						{
							const int pg = fz_page_number_from_location(ctx, doc, dest.loc);
							if (pg >= 0 && pg < totalPages)
							{
								resolvedPage = pg;
								if (dest.type == FZ_LINK_DEST_XYZ)
									resolvedX = dest.x;
								if (dest.type == FZ_LINK_DEST_XYZ ||
									dest.type == FZ_LINK_DEST_FIT_H ||
									dest.type == FZ_LINK_DEST_FIT_BH)
								{
									resolvedY = dest.y;
								}
							}
						}
					}
					fz_catch(ctx)
					{
						resolvedPage = -1;
					}
					if (resolvedPage >= 0)
					{
						entry.destPage = resolvedPage;
						entry.destX = resolvedX;
						entry.destY = resolvedY;
						rawLinks.push_back(std::move(entry));
					}
				}
			}
		}
		fz_always(ctx)
		{
			if (pLinks)
				fz_drop_link(ctx, pLinks);
			if (pPage)
				fz_drop_page(ctx, pPage);
		}
		fz_catch(ctx)
		{
			rawLinks.clear();
		}
	}

	m_cachedLinks.reserve(rawLinks.size());
	for (const RawLinkEntry& raw : rawLinks)
	{
		CachedPageLinkItem item;
		item.rect = raw.rect;
		if (raw.isExternal)
		{
			item.hit.kind = PdfLinkKind::External;
			const int wideLen = ::MultiByteToWideChar(CP_UTF8, 0, raw.utf8Uri.c_str(), -1, nullptr, 0);
			if (wideLen > 1)
			{
				CString wideUri;
				LPWSTR pBuf = wideUri.GetBuffer(wideLen);
				::MultiByteToWideChar(CP_UTF8, 0, raw.utf8Uri.c_str(), -1, pBuf, wideLen);
				wideUri.ReleaseBuffer();
				wideUri.Trim();
				item.hit.externalUri = wideUri;
			}
			if (!item.hit.externalUri.IsEmpty())
				m_cachedLinks.push_back(std::move(item));
		}
		else if (raw.destPage >= 0)
		{
			item.hit.kind = PdfLinkKind::Internal;
			item.hit.targetPage = raw.destPage;
			item.hit.targetX = raw.destX;
			item.hit.targetY = raw.destY;
			m_cachedLinks.push_back(std::move(item));
		}
	}
}

bool CPDFLinkHitTester::HitTest(CPDFDocument* pDoc, const CPDFLayoutEngine& layout,
	CPoint viewPt, int viewWidth, CPoint panOffset, UINT dpi,
	CCriticalSection& renderLock, PdfLinkHit& outHit)
{
	outHit = PdfLinkHit{};
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return false;

	const int sourcePage = layout.GetPageAtViewPoint(
		pDoc, viewPt, viewWidth, panOffset, dpi, false, &renderLock);
	if (sourcePage < 0 || sourcePage >= pDoc->GetTotalPages())
		return false;

	float pdfX = 0.0f;
	float pdfY = 0.0f;
	if (!layout.ScreenPointToPdfCoords(
		pDoc, viewPt, sourcePage, viewWidth, panOffset, dpi, pdfX, pdfY, &renderLock))
	{
		return false;
	}

	ensurePageLinksCached(pDoc, sourcePage, renderLock);
	const fz_point pdfPoint = { pdfX, pdfY };
	for (const CachedPageLinkItem& item : m_cachedLinks)
	{
		if (fz_is_point_inside_rect(pdfPoint, item.rect))
		{
			outHit = item.hit;
			return outHit.kind != PdfLinkKind::None;
		}
	}
	return false;
}
