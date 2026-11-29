// AreaCaptureController.cpp: 框选区域高清截图状态与渲染控制器实现
//

#include "pch.h"
#include "framework.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mupdf/fitz.h>
#include "AreaCaptureController.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

CAreaCaptureController::~CAreaCaptureController()
{
	if (m_barFont.GetSafeHandle())
		m_barFont.DeleteObject();
}

void CAreaCaptureController::OnDpiChanged(UINT dpi)
{
	const UINT safeDpi = (dpi > 0) ? dpi : XGP_BASE_DPI;
	if (m_dpi == safeDpi)
		return;
	m_dpi = safeDpi;
	if (m_barFont.GetSafeHandle())
		m_barFont.DeleteObject();
}

void CAreaCaptureController::ensureFont()
{
	if (m_barFont.GetSafeHandle())
		return;
	m_barFont.CreateFont(-DpiScale(13, m_dpi), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, 0,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑"));
}

void CAreaCaptureController::Start()
{
	m_isActive = true;
	m_isDraggingRect = false;
	m_hasCaptureRect = false;
	m_hoverAction = CAPTURE_ACT_NONE;
	m_pressedAction = CAPTURE_ACT_NONE;
	for (auto& r : m_actionRects)
		r.SetRectEmpty();
}

bool CAreaCaptureController::Cancel()
{
	const bool wasActive = m_isActive || m_isDraggingRect || m_hasCaptureRect;
	m_isActive = false;
	m_isDraggingRect = false;
	m_hasCaptureRect = false;
	m_hoverAction = CAPTURE_ACT_NONE;
	m_pressedAction = CAPTURE_ACT_NONE;
	for (auto& r : m_actionRects)
		r.SetRectEmpty();
	return wasActive;
}

bool CAreaCaptureController::ClearActiveRect()
{
	if (!m_isDraggingRect && !m_hasCaptureRect)
		return false;
	m_isDraggingRect = false;
	m_hasCaptureRect = false;
	m_hoverAction = CAPTURE_ACT_NONE;
	m_pressedAction = CAPTURE_ACT_NONE;
	for (auto& r : m_actionRects)
		r.SetRectEmpty();
	return true;
}

CRect CAreaCaptureController::GetNormalizedViewRect(const CRect& viewClient) const
{
	CRect r(
		min(m_startView.x, m_endView.x),
		min(m_startView.y, m_endView.y),
		max(m_startView.x, m_endView.x),
		max(m_startView.y, m_endView.y));
	if (!viewClient.IsRectEmpty())
		r.IntersectRect(&r, &viewClient);
	return r;
}

int CAreaCaptureController::HitTestActionBar(CPoint viewPt) const
{
	if (!m_isActive || !m_hasCaptureRect || m_isDraggingRect)
		return CAPTURE_ACT_NONE;
	for (int i = 0; i < 3; ++i)
	{
		if (!m_actionRects[i].IsRectEmpty() && m_actionRects[i].PtInRect(viewPt))
			return i;
	}
	return CAPTURE_ACT_NONE;
}

bool CAreaCaptureController::BeginPointerDown(CPoint viewPt, bool& outHitActionButton)
{
	outHitActionButton = false;
	if (!m_isActive)
		return false;

	if (m_hasCaptureRect && !m_isDraggingRect)
	{
		const int hitAction = HitTestActionBar(viewPt);
		if (hitAction != CAPTURE_ACT_NONE)
		{
			m_pressedAction = hitAction;
			outHitActionButton = true;
			return true;
		}
	}

	m_pressedAction = CAPTURE_ACT_NONE;
	m_hoverAction = CAPTURE_ACT_NONE;
	m_isDraggingRect = true;
	m_hasCaptureRect = false;
	for (auto& r : m_actionRects)
		r.SetRectEmpty();
	m_startView = viewPt;
	m_endView = viewPt;
	return true;
}

bool CAreaCaptureController::UpdatePointerMove(
	UINT nFlags, CPoint viewPt, const CRect& viewClient, bool& outNeedRedraw)
{
	outNeedRedraw = false;
	if (!m_isActive)
		return false;

	if (m_isDraggingRect && (nFlags & MK_LBUTTON))
	{
		m_endView.x = max(0L, min(viewClient.right, viewPt.x));
		m_endView.y = max(0L, min(viewClient.bottom, viewPt.y));
		outNeedRedraw = true;
		return true;
	}

	if (m_hasCaptureRect && !m_isDraggingRect)
	{
		const int hoverAct = HitTestActionBar(viewPt);
		if (hoverAct != m_hoverAction)
		{
			m_hoverAction = hoverAct;
			outNeedRedraw = true;
		}
	}
	return false;
}

CAreaCaptureController::ReleaseOutcome CAreaCaptureController::EndPointerUp(
	CPoint viewPt, const CRect& viewClient, CPDFDocument* pDoc,
	const CPDFLayoutEngine& layout, CPoint panOffset,
	CCriticalSection& renderLock, CSize& outPreviewPx, int& outPreviewDpi)
{
	outPreviewPx = CSize(0, 0);
	outPreviewDpi = 300;
	if (!m_isActive)
		return ReleaseOutcome::None;

	if (m_pressedAction != CAPTURE_ACT_NONE)
	{
		const int pressedAct = m_pressedAction;
		m_pressedAction = CAPTURE_ACT_NONE;
		const int releaseAct = HitTestActionBar(viewPt);
		if (releaseAct == pressedAct)
		{
			if (releaseAct == CAPTURE_ACT_COPY)
				return ReleaseOutcome::ActionCopy;
			if (releaseAct == CAPTURE_ACT_SAVE)
				return ReleaseOutcome::ActionSave;
			if (releaseAct == CAPTURE_ACT_CANCEL)
				return ReleaseOutcome::ActionCancel;
		}
		return ReleaseOutcome::None;
	}

	if (m_isDraggingRect)
	{
		m_endView.x = max(0L, min(viewClient.right, viewPt.x));
		m_endView.y = max(0L, min(viewClient.bottom, viewPt.y));
		m_isDraggingRect = false;

		const CRect selRect = GetNormalizedViewRect(viewClient);
		const int minDragPx = DpiScale(6, m_dpi);
		if (selRect.Width() >= minDragPx && selRect.Height() >= minDragPx &&
			ComputePixelSizePreview(selRect, viewClient.Width(), pDoc, layout, panOffset,
				renderLock, outPreviewPx, outPreviewDpi))
		{
			m_hasCaptureRect = true;
			return ReleaseOutcome::RectSelected;
		}

		m_hasCaptureRect = false;
		return ReleaseOutcome::RectTooSmall;
	}
	return ReleaseOutcome::None;
}

void CAreaCaptureController::OnCaptureLost(bool& outNeedRedraw)
{
	outNeedRedraw = false;
	m_pressedAction = CAPTURE_ACT_NONE;
	if (m_isDraggingRect)
	{
		m_isDraggingRect = false;
		outNeedRedraw = true;
	}
}

void CAreaCaptureController::OnMouseLeave(bool& outNeedRedraw)
{
	outNeedRedraw = false;
	if (m_hoverAction != CAPTURE_ACT_NONE)
	{
		m_hoverAction = CAPTURE_ACT_NONE;
		outNeedRedraw = true;
	}
}

bool CAreaCaptureController::ComputePixelSizePreview(
	const CRect& viewSelRect, int viewWidth, CPDFDocument* pDoc,
	const CPDFLayoutEngine& layout, CPoint panOffset,
	CCriticalSection& renderLock, CSize& outPixelSize, int& outDpi) const
{
	outPixelSize = CSize(0, 0);
	outDpi = 300;
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0 ||
		viewSelRect.Width() < 2 || viewSelRect.Height() < 2)
	{
		return false;
	}

	const int totalPages = pDoc->GetTotalPages();
	const auto& pageYPos = layout.GetPageYPositions();
	const auto& pageHeights = layout.GetPageHeights();
	const int scrollPos = pDoc->GetScrollPosition();

	CRect unionClipped(0, 0, 0, 0);
	float sampleViewScale = pDoc->GetUniformScale();
	int hitCount = 0;

	for (int p = 0; p < totalPages; ++p)
	{
		if (p < static_cast<int>(pageYPos.size()) && p < static_cast<int>(pageHeights.size()))
		{
			const int pageTopView = pageYPos[p] - scrollPos + panOffset.y;
			const int pageBottomView = pageTopView + pageHeights[p];
			if (pageBottomView < viewSelRect.top || pageTopView > viewSelRect.bottom)
				continue;
		}

		fz_rect bounds = {};
		float viewScale = 0.0f;
		int offsetX = 0;
		int offsetY = 0;
		if (!layout.GetPageTransform(pDoc, p, viewWidth, panOffset, m_dpi,
			bounds, viewScale, offsetX, offsetY, &renderLock))
		{
			continue;
		}

		const int rotation = pDoc->GetPageRotation(p);
		const float origW = bounds.x1 - bounds.x0;
		const float origH = bounds.y1 - bounds.y0;
		const float effW = (rotation == 90 || rotation == 270) ? origH : origW;
		const float effH = (rotation == 90 || rotation == 270) ? origW : origH;
		CRect pageRect(offsetX, offsetY,
			offsetX + ClampRenderDimension(effW * viewScale),
			offsetY + ClampRenderDimension(effH * viewScale));

		CRect inter;
		if (inter.IntersectRect(&viewSelRect, &pageRect) && !inter.IsRectEmpty())
		{
			if (hitCount == 0)
				unionClipped = inter;
			else
				unionClipped.UnionRect(&unionClipped, &inter);
			sampleViewScale = viewScale;
			++hitCount;
		}
	}

	if (hitCount == 0 || unionClipped.Width() < 2 || unionClipped.Height() < 2 || sampleViewScale <= 0.0f)
		return false;

	constexpr float MIN_SCALE = 300.0f / 72.0f;
	constexpr float MAX_SCALE = 600.0f / 72.0f;
	constexpr double MAX_CAPTURE_PIXELS = 36.0 * 1024.0 * 1024.0;

	float renderScale = min(MAX_SCALE, max(MIN_SCALE, sampleViewScale * 1.5f));
	float ratio = renderScale / sampleViewScale;
	const double estPixels = static_cast<double>(unionClipped.Width()) *
		static_cast<double>(unionClipped.Height()) * ratio * ratio;
	if (estPixels > MAX_CAPTURE_PIXELS)
	{
		ratio *= static_cast<float>(std::sqrt(MAX_CAPTURE_PIXELS / estPixels));
		renderScale = sampleViewScale * ratio;
	}

	outPixelSize.cx = max(1, static_cast<int>(std::round(unionClipped.Width() * ratio)));
	outPixelSize.cy = max(1, static_cast<int>(std::round(unionClipped.Height() * ratio)));
	outDpi = max(72, static_cast<int>(renderScale * 72.0f + 0.5f));
	return true;
}

void CAreaCaptureController::DrawOverlay(CDC* pDC, const CRect& clientRect, bool darkTheme,
	CPDFDocument* pDoc, const CPDFLayoutEngine& layout, CPoint panOffset,
	CCriticalSection& renderLock)
{
	if (!pDC || !IsOverlayVisible() || clientRect.IsRectEmpty())
		return;

	CRect selRect = GetNormalizedViewRect(clientRect);
	if (selRect.IsRectEmpty())
		return;

	// 1. 绘制选区四周的半透明暗角遮罩
	CDC maskDC;
	CBitmap maskBmp;
	if (maskDC.CreateCompatibleDC(pDC) && maskBmp.CreateCompatibleBitmap(pDC, 1, 1))
	{
		CBitmap* pOldMask = maskDC.SelectObject(&maskBmp);
		maskDC.FillSolidRect(0, 0, 1, 1, RGB(0, 0, 0));
		BLENDFUNCTION bf = { AC_SRC_OVER, 0, 88, 0 };

		auto dimRect = [&](int l, int t, int r, int b)
		{
			if (r > l && b > t)
				pDC->AlphaBlend(l, t, r - l, b - t, &maskDC, 0, 0, 1, 1, bf);
		};
		dimRect(clientRect.left, clientRect.top, clientRect.right, selRect.top);
		dimRect(clientRect.left, selRect.bottom, clientRect.right, clientRect.bottom);
		dimRect(clientRect.left, selRect.top, selRect.left, selRect.bottom);
		dimRect(selRect.right, selRect.top, clientRect.right, selRect.bottom);

		maskDC.SelectObject(pOldMask);
	}

	Gdiplus::Graphics graphics(pDC->GetSafeHdc());
	graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

	// 2. 绘制蓝色高亮选框及 8 个控制点锚点
	Gdiplus::Pen borderPen(Gdiplus::Color(255, 26, 115, 232), DpiScaleF(1.8f, m_dpi));
	graphics.DrawRectangle(&borderPen,
		selRect.left, selRect.top, max(1, selRect.Width() - 1), max(1, selRect.Height() - 1));

	const CPoint anchors[8] = {
		{ selRect.left, selRect.top },
		{ (selRect.left + selRect.right) / 2, selRect.top },
		{ selRect.right - 1, selRect.top },
		{ selRect.right - 1, (selRect.top + selRect.bottom) / 2 },
		{ selRect.right - 1, selRect.bottom - 1 },
		{ (selRect.left + selRect.right) / 2, selRect.bottom - 1 },
		{ selRect.left, selRect.bottom - 1 },
		{ selRect.left, (selRect.top + selRect.bottom) / 2 }
	};
	const int anchorHalf = DpiScale(3, m_dpi);
	const int anchorSize = anchorHalf * 2;
	Gdiplus::SolidBrush handleFill(Gdiplus::Color(255, 255, 255, 255));
	Gdiplus::Pen handlePen(Gdiplus::Color(255, 26, 115, 232), DpiScaleF(1.2f, m_dpi));
	for (const CPoint& pt : anchors)
	{
		Gdiplus::Rect hr(pt.x - anchorHalf, pt.y - anchorHalf, anchorSize, anchorSize);
		graphics.FillRectangle(&handleFill, hr);
		graphics.DrawRectangle(&handlePen, hr);
	}

	ensureFont();

	auto drawRoundPill = [&](const CRect& rc, float radius, Gdiplus::Color fill,
		Gdiplus::Color border, bool withBorder)
	{
		if (rc.Width() <= 2 || rc.Height() <= 2)
			return;
		const float r = max(1.0f, min(radius, min(rc.Width(), rc.Height()) * 0.5f));
		const float d = r * 2.0f;
		Gdiplus::RectF rf(static_cast<Gdiplus::REAL>(rc.left) + 0.5f,
			static_cast<Gdiplus::REAL>(rc.top) + 0.5f,
			static_cast<Gdiplus::REAL>(rc.Width() - 1),
			static_cast<Gdiplus::REAL>(rc.Height() - 1));
		Gdiplus::GraphicsPath path;
		path.AddArc(rf.X, rf.Y, d, d, 180.0f, 90.0f);
		path.AddArc(rf.GetRight() - d, rf.Y, d, d, 270.0f, 90.0f);
		path.AddArc(rf.GetRight() - d, rf.GetBottom() - d, d, d, 0.0f, 90.0f);
		path.AddArc(rf.X, rf.GetBottom() - d, d, d, 90.0f, 90.0f);
		path.CloseFigure();
		Gdiplus::SolidBrush b(fill);
		graphics.FillPath(&b, &path);
		if (withBorder)
		{
			Gdiplus::Pen p(border, 1.0f);
			graphics.DrawPath(&p, &path);
		}
	};

	pDC->SetBkMode(TRANSPARENT);
	CFont* pOldFont = pDC->SelectObject(&m_barFont);

	// 3. 左上角输出像素尺寸提示胶囊
	CSize pxSize(0, 0);
	int outDpi = 300;
	if (ComputePixelSizePreview(selRect, clientRect.Width(), pDoc, layout, panOffset,
		renderLock, pxSize, outDpi))
	{
		CString badgeText;
		badgeText.Format(_T("%d × %d px (%d DPI)"), pxSize.cx, pxSize.cy, outDpi);
		const CSize ext = pDC->GetTextExtent(badgeText);
		const int badgeW = ext.cx + DpiScale(18, m_dpi);
		const int badgeH = DpiScale(24, m_dpi);
		const int edgePad = DpiScale(6, m_dpi);
		int badgeX = max(clientRect.left + edgePad, min(selRect.left, clientRect.right - badgeW - edgePad));
		int badgeY = (selRect.top >= badgeH + DpiScale(8, m_dpi)) ?
			(selRect.top - badgeH - edgePad) : (selRect.top + edgePad);
		CRect badgeRect(badgeX, badgeY, badgeX + badgeW, badgeY + badgeH);
		drawRoundPill(badgeRect, DpiScaleF(5.0f, m_dpi), Gdiplus::Color(220, 28, 33, 40),
			Gdiplus::Color(180, 70, 80, 95), false);
		pDC->SetTextColor(RGB(245, 248, 252));
		pDC->DrawText(badgeText, &badgeRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
	}

	// 4. 释放鼠标后在选框右下角显示浮动操作条
	for (auto& r : m_actionRects)
		r.SetRectEmpty();

	if (m_hasCaptureRect && !m_isDraggingRect)
	{
		const int barH = DpiScale(36, m_dpi);
		const int pad = DpiScale(5, m_dpi);
		const int btnGap = DpiScale(6, m_dpi);
		const int btnCopyW = DpiScale(86, m_dpi);
		const int btnSaveW = DpiScale(86, m_dpi);
		const int btnCancelW = DpiScale(56, m_dpi);
		const int barW = pad * 2 + btnCopyW + btnSaveW + btnCancelW + btnGap * 2;
		const int margin8 = DpiScale(8, m_dpi);
		const int margin6 = DpiScale(6, m_dpi);

		int barX = selRect.right - barW;
		barX = max(clientRect.left + margin8, min(barX, clientRect.right - barW - margin8));
		int barY = selRect.bottom + margin8;
		if (barY + barH + margin6 > clientRect.bottom)
		{
			barY = (selRect.top >= barH + DpiScale(14, m_dpi)) ?
				(selRect.top - barH - margin8) : (selRect.bottom - barH - margin8);
		}
		barY = max(clientRect.top + margin6, min(barY, clientRect.bottom - barH - margin6));

		CRect barRect(barX, barY, barX + barW, barY + barH);
		drawRoundPill(barRect, DpiScaleF(8.0f, m_dpi),
			darkTheme ? Gdiplus::Color(245, 40, 44, 50) : Gdiplus::Color(248, 255, 255, 255),
			darkTheme ? Gdiplus::Color(255, 72, 79, 88) : Gdiplus::Color(255, 206, 218, 235),
			true);

		const int btnTop = barY + pad;
		const int btnBottom = barY + barH - pad;
		m_actionRects[CAPTURE_ACT_COPY].SetRect(barX + pad, btnTop,
			barX + pad + btnCopyW, btnBottom);
		m_actionRects[CAPTURE_ACT_SAVE].SetRect(
			m_actionRects[CAPTURE_ACT_COPY].right + btnGap, btnTop,
			m_actionRects[CAPTURE_ACT_COPY].right + btnGap + btnSaveW, btnBottom);
		m_actionRects[CAPTURE_ACT_CANCEL].SetRect(
			m_actionRects[CAPTURE_ACT_SAVE].right + btnGap, btnTop,
			m_actionRects[CAPTURE_ACT_SAVE].right + btnGap + btnCancelW, btnBottom);

		const LPCTSTR labels[3] = { _T("复制截图"), _T("保存 PNG"), _T("取消") };
		for (int i = 0; i < 3; ++i)
		{
			const bool hovered = (m_hoverAction == i);
			const bool pressed = (m_pressedAction == i);
			if (i == CAPTURE_ACT_COPY)
			{
				Gdiplus::Color fill = pressed ? Gdiplus::Color(255, 18, 92, 192) :
					(hovered ? Gdiplus::Color(255, 22, 105, 215) : Gdiplus::Color(255, 29, 124, 243));
				drawRoundPill(m_actionRects[i], DpiScaleF(5.0f, m_dpi), fill, fill, false);
				pDC->SetTextColor(RGB(255, 255, 255));
			}
			else
			{
				if (hovered || pressed)
				{
					Gdiplus::Color fill = darkTheme ?
						(pressed ? Gdiplus::Color(255, 68, 75, 85) : Gdiplus::Color(255, 56, 62, 70)) :
						(pressed ? Gdiplus::Color(255, 216, 230, 248) : Gdiplus::Color(255, 234, 242, 253));
					drawRoundPill(m_actionRects[i], DpiScaleF(5.0f, m_dpi), fill, fill, false);
				}
				pDC->SetTextColor(darkTheme ? RGB(228, 233, 238) : RGB(36, 44, 54));
			}
			pDC->DrawText(labels[i], &m_actionRects[i],
				DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		}
	}

	pDC->SelectObject(pOldFont);
}

bool CAreaCaptureController::RenderCapturedRegionBuffer(
	const CRect& viewClient, CPDFDocument* pDoc, const CPDFLayoutEngine& layout,
	CPoint panOffset, CCriticalSection& renderLock,
	ExportBitmapBuffer& outBuffer, int& outDpi) const
{
	outBuffer = ExportBitmapBuffer{};
	outDpi = 300;
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return false;

	const CRect viewSelRect = GetNormalizedViewRect(viewClient);
	if (viewSelRect.Width() < 2 || viewSelRect.Height() < 2)
		return false;

	fz_context* ctx = pDoc->GetContext();
	fz_document* doc = pDoc->GetDocument();
	const int totalPages = pDoc->GetTotalPages();
	if (!ctx || !doc)
		return false;

	struct PageSliceHit
	{
		int pageNumber;
		fz_rect bounds;
		int rotation;
		float effW;
		float effH;
		float viewScale;
		int offsetX;
		int offsetY;
		CRect inter;
	};
	std::vector<PageSliceHit> hits;
	CRect unionClipped(0, 0, 0, 0);

	const auto& pageYPos = layout.GetPageYPositions();
	const auto& pageHeights = layout.GetPageHeights();
	const int scrollPos = pDoc->GetScrollPosition();

	for (int p = 0; p < totalPages; ++p)
	{
		if (p < static_cast<int>(pageYPos.size()) && p < static_cast<int>(pageHeights.size()))
		{
			const int pageTopView = pageYPos[p] - scrollPos + panOffset.y;
			const int pageBottomView = pageTopView + pageHeights[p];
			if (pageBottomView < viewSelRect.top || pageTopView > viewSelRect.bottom)
				continue;
		}

		fz_rect bounds = {};
		float viewScale = 0.0f;
		int offsetX = 0;
		int offsetY = 0;
		if (!layout.GetPageTransform(pDoc, p, viewClient.Width(), panOffset, m_dpi,
			bounds, viewScale, offsetX, offsetY, &renderLock))
		{
			continue;
		}

		const int rotation = pDoc->GetPageRotation(p);
		const float origW = bounds.x1 - bounds.x0;
		const float origH = bounds.y1 - bounds.y0;
		const float effW = (rotation == 90 || rotation == 270) ? origH : origW;
		const float effH = (rotation == 90 || rotation == 270) ? origW : origH;
		CRect pageRect(offsetX, offsetY,
			offsetX + ClampRenderDimension(effW * viewScale),
			offsetY + ClampRenderDimension(effH * viewScale));

		CRect inter;
		if (inter.IntersectRect(&viewSelRect, &pageRect) && !inter.IsRectEmpty())
		{
			if (hits.empty())
				unionClipped = inter;
			else
				unionClipped.UnionRect(&unionClipped, &inter);
			hits.push_back({ p, bounds, rotation, effW, effH, viewScale, offsetX, offsetY, inter });
		}
	}

	if (hits.empty() || unionClipped.Width() < 2 || unionClipped.Height() < 2)
		return false;

	constexpr float MIN_SCALE = 300.0f / 72.0f;
	constexpr float MAX_SCALE = 600.0f / 72.0f;
	constexpr double MAX_CAPTURE_PIXELS = 36.0 * 1024.0 * 1024.0;

	const float baseViewScale = max(0.01f, hits.front().viewScale);
	float renderScale = min(MAX_SCALE, max(MIN_SCALE, baseViewScale * 1.5f));
	float ratio = renderScale / baseViewScale;
	const double estPixels = static_cast<double>(unionClipped.Width()) *
		static_cast<double>(unionClipped.Height()) * ratio * ratio;
	if (estPixels > MAX_CAPTURE_PIXELS)
	{
		ratio *= static_cast<float>(std::sqrt(MAX_CAPTURE_PIXELS / estPixels));
		renderScale = baseViewScale * ratio;
	}
	outDpi = max(72, static_cast<int>(renderScale * 72.0f + 0.5f));

	auto renderSubPage = [&](const PageSliceHit& h, ExportBitmapBuffer& sliceBuf) -> bool
	{
		const float ptLeft = max(0.0f, min(h.effW, (h.inter.left - h.offsetX) / h.viewScale));
		const float ptTop = max(0.0f, min(h.effH, (h.inter.top - h.offsetY) / h.viewScale));
		const float ptRight = max(ptLeft, min(h.effW, (h.inter.right - h.offsetX) / h.viewScale));
		const float ptBottom = max(ptTop, min(h.effH, (h.inter.bottom - h.offsetY) / h.viewScale));

		const int cropX = static_cast<int>(std::floor(ptLeft * renderScale));
		const int cropY = static_cast<int>(std::floor(ptTop * renderScale));
		const int cropW = max(1, static_cast<int>(std::ceil(ptRight * renderScale)) - cropX);
		const int cropH = max(1, static_cast<int>(std::ceil(ptBottom * renderScale)) - cropY);
		const int stride = cropW * 4;

		try
		{
			sliceBuf.bgra.assign(static_cast<size_t>(stride) * static_cast<size_t>(cropH), 0xFF);
		}
		catch (...)
		{
			return false;
		}
		sliceBuf.width = cropW;
		sliceBuf.height = cropH;
		sliceBuf.stride = stride;

		BYTE* pSamples = sliceBuf.bgra.data();
		bool rendered = false;
		fz_var(rendered);

		CSingleLock lock(&renderLock, TRUE);
		fz_page* pPage = nullptr;
		fz_pixmap* pPixmap = nullptr;
		fz_device* pDev = nullptr;
		fz_var(pPage);
		fz_var(pPixmap);
		fz_var(pDev);
		fz_try(ctx)
		{
			pPage = fz_load_page(ctx, doc, h.pageNumber);
			if (!pPage)
				fz_throw(ctx, FZ_ERROR_GENERIC, "Failed to load page for region capture");
			pPixmap = fz_new_pixmap_with_data(ctx, fz_device_bgr(ctx),
				cropW, cropH, nullptr, 1, stride, pSamples);
			fz_clear_pixmap_with_value(ctx, pPixmap, 0xff);
			fz_matrix ctm = BuildPageRenderMatrix(h.bounds, renderScale, h.rotation);
			ctm = fz_concat(ctm, fz_translate(static_cast<float>(-cropX), static_cast<float>(-cropY)));
			pDev = fz_new_draw_device(ctx, ctm, pPixmap);
			fz_run_page(ctx, pPage, pDev, fz_identity, nullptr);
			fz_close_device(ctx, pDev);
			rendered = true;
		}
		fz_always(ctx)
		{
			if (pDev)
				fz_drop_device(ctx, pDev);
			if (pPixmap)
				fz_drop_pixmap(ctx, pPixmap);
			if (pPage)
				fz_drop_page(ctx, pPage);
		}
		fz_catch(ctx)
		{
			rendered = false;
		}
		return rendered;
	};

	if (hits.size() == 1)
		return renderSubPage(hits.front(), outBuffer);

	const int canvasW = max(1, static_cast<int>(std::round(unionClipped.Width() * ratio)));
	const int canvasH = max(1, static_cast<int>(std::round(unionClipped.Height() * ratio)));
	const int canvasStride = canvasW * 4;
	try
	{
		outBuffer.bgra.assign(static_cast<size_t>(canvasStride) * static_cast<size_t>(canvasH), 0xFF);
	}
	catch (...)
	{
		return false;
	}
	outBuffer.width = canvasW;
	outBuffer.height = canvasH;
	outBuffer.stride = canvasStride;

	for (const PageSliceHit& h : hits)
	{
		ExportBitmapBuffer slice;
		if (!renderSubPage(h, slice))
			return false;

		const int dstX = max(0, static_cast<int>(std::round((h.inter.left - unionClipped.left) * ratio)));
		const int dstY = max(0, static_cast<int>(std::round((h.inter.top - unionClipped.top) * ratio)));
		const int copyW = min(slice.width, canvasW - dstX);
		const int copyH = min(slice.height, canvasH - dstY);
		for (int row = 0; row < copyH; ++row)
		{
			BYTE* pDst = outBuffer.bgra.data() +
				static_cast<size_t>(dstY + row) * canvasStride +
				static_cast<size_t>(dstX) * 4;
			const BYTE* pSrc = slice.bgra.data() + static_cast<size_t>(row) * slice.stride;
			std::memcpy(pDst, pSrc, static_cast<size_t>(copyW) * 4);
		}
	}
	return true;
}

bool CAreaCaptureController::CopyToClipboard(HWND hOwnerWnd, const CRect& viewClient,
	CPDFDocument* pDoc, const CPDFLayoutEngine& layout, CPoint panOffset,
	CCriticalSection& renderLock, CString& outStatusMsg, CString& outErrorMsg,
	bool& outFatalClipboardErr)
{
	outStatusMsg.Empty();
	outErrorMsg.Empty();
	outFatalClipboardErr = false;
	if (!m_isActive || !m_hasCaptureRect)
		return false;

	ExportBitmapBuffer buffer;
	int outDpi = 300;
	if (!RenderCapturedRegionBuffer(viewClient, pDoc, layout, panOffset, renderLock, buffer, outDpi))
	{
		outErrorMsg = _T("渲染所选区域失败，请重试。");
		return false;
	}

	if (!CopyBgrxBufferToClipboard(hOwnerWnd, buffer.bgra.data(),
		buffer.width, buffer.height, buffer.stride))
	{
		outErrorMsg = _T("无法将截图写入剪贴板。");
		outFatalClipboardErr = true;
		return false;
	}

	Cancel();
	outStatusMsg.Format(_T("已复制高清区域截图到剪贴板 (%d×%d px, %d DPI)"),
		buffer.width, buffer.height, outDpi);
	return true;
}

bool CAreaCaptureController::SaveAsPng(CWnd* pParentWnd, const CRect& viewClient,
	CPDFDocument* pDoc, const CPDFLayoutEngine& layout, CPoint panOffset,
	CCriticalSection& renderLock,
	const std::function<CString(const CString& /*defaultPath*/)>& promptSavePathFn,
	CString& outStatusMsg, CString& outErrorMsg, bool& outUserCancelled)
{
	UNREFERENCED_PARAMETER(pParentWnd);
	outStatusMsg.Empty();
	outErrorMsg.Empty();
	outUserCancelled = false;
	if (!m_isActive || !m_hasCaptureRect)
		return false;

	ExportBitmapBuffer buffer;
	int outDpi = 300;
	if (!RenderCapturedRegionBuffer(viewClient, pDoc, layout, panOffset, renderLock, buffer, outDpi))
	{
		outErrorMsg = _T("渲染所选区域失败，请重试。");
		return false;
	}

	CString baseName(_T("PDF截图"));
	CString initialDir;
	int curPageOneBased = 1;
	if (pDoc)
	{
		curPageOneBased = pDoc->GetCurrentPage() + 1;
		const CString fullPath = pDoc->GetFilePath();
		const int slash = max(fullPath.ReverseFind(_T('\\')), fullPath.ReverseFind(_T('/')));
		if (slash > 0)
			initialDir = fullPath.Left(slash);
		CString fileName = pDoc->GetFileName();
		const int dot = fileName.ReverseFind(_T('.'));
		if (dot > 0)
			fileName = fileName.Left(dot);
		if (!fileName.IsEmpty())
			baseName = fileName;
	}

	CString defaultName;
	defaultName.Format(_T("%s_第%d页_区域截图.png"), baseName.GetString(), curPageOneBased);
	if (!initialDir.IsEmpty())
		defaultName = initialDir + _T("\\") + defaultName;

	const CString savePath = promptSavePathFn ? promptSavePathFn(defaultName) : CString();
	if (savePath.IsEmpty())
	{
		outUserCancelled = true;
		return false;
	}

	if (!SaveBgrxBufferToImageFile(buffer.bgra.data(), buffer.width, buffer.height,
		buffer.stride, savePath, ExportImageFormat::Png, outDpi))
	{
		outErrorMsg = _T("保存 PNG 图片失败，请检查目标路径权限与磁盘空间。");
		return false;
	}

	Cancel();
	outStatusMsg.Format(_T("高清区域截图已保存：%s (%d×%d px)"),
		savePath.GetString(), buffer.width, buffer.height);
	return true;
}
