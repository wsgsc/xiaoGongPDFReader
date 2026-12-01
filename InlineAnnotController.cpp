// InlineAnnotController.cpp: 页面内联文字批注交互、折行自绘与持久化控制器实现
//

#include "pch.h"
#include "framework.h"
#include <algorithm>
#include <cmath>
#include <vector>
#include <mupdf/fitz.h>
#include "InlineAnnotController.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{
	const COLORREF kAnnotPalette[CInlineAnnotController::SWATCH_COUNT] = {
		RGB(0, 114, 206),
		RGB(216, 43, 43),
		RGB(32, 33, 36),
		RGB(22, 148, 72),
		RGB(230, 106, 18),
		RGB(124, 58, 202),
		RGB(198, 32, 104),
		RGB(95, 107, 122)
	};
}

CInlineAnnotController::~CInlineAnnotController()
{
	if (m_tipFont.GetSafeHandle())
		m_tipFont.DeleteObject();
	if (m_iconLetterFont.GetSafeHandle())
		m_iconLetterFont.DeleteObject();
	if (m_avSmallFont.GetSafeHandle())
		m_avSmallFont.DeleteObject();
}

bool CInlineAnnotController::Initialize(CWnd* pParentDlg, CWnd* pPdfView, UINT editCtrlId,
	CCriticalSection* pRenderLock, HostCallbacks callbacks)
{
	m_pParentDlg = pParentDlg;
	m_pPdfView = pPdfView;
	m_pRenderLock = pRenderLock;
	m_cb = std::move(callbacks);

	if (!m_pParentDlg)
		return false;

	if (!m_edit.CreateHiddenProxy(m_pParentDlg, editCtrlId))
		return false;

	m_edit.m_onTextOrCaretChanged = [this]()
	{
		if (m_state.active)
		{
			m_state.caretVisible = true;
			if (m_cb.invalidateView)
				m_cb.invalidateView();
		}
	};
	m_edit.m_onEscapePressed = [this]()
	{
		if (!m_state.active)
			return;
		if (m_state.colorPopupOpen)
		{
			m_state.colorPopupOpen = false;
			if (m_cb.invalidateView)
				m_cb.invalidateView();
			return;
		}
		Finish(false);
	};
	m_edit.m_onVerticalOrLineNav = [this](UINT vk, bool shift) -> bool
	{
		if (!m_pLastLayout)
			return false;
		return handleKeyNav(vk, shift, m_lastKnownPanOffset, *m_pLastLayout);
	};
	return true;
}

void CInlineAnnotController::OnDpiChanged(UINT dpi)
{
	const UINT safeDpi = (dpi > 0) ? dpi : XGP_BASE_DPI;
	if (m_dpi == safeDpi)
		return;
	m_dpi = safeDpi;
	if (m_tipFont.GetSafeHandle())
		m_tipFont.DeleteObject();
	if (m_iconLetterFont.GetSafeHandle())
		m_iconLetterFont.DeleteObject();
	if (m_avSmallFont.GetSafeHandle())
		m_avSmallFont.DeleteObject();
}

void CInlineAnnotController::ensureUiFonts()
{
	if (!m_tipFont.GetSafeHandle())
	{
		m_tipFont.CreateFont(-DpiScale(13, m_dpi), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, 0,
			DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑"));
	}
	if (!m_iconLetterFont.GetSafeHandle())
	{
		m_iconLetterFont.CreateFont(-DpiScale(15, m_dpi), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, 0,
			DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("Segoe UI"));
	}
	if (!m_avSmallFont.GetSafeHandle())
	{
		m_avSmallFont.CreateFont(-DpiScale(11, m_dpi), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, 0,
			DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("Segoe UI"));
	}
}

int CInlineAnnotController::getViewWidth() const
{
	if (!m_pPdfView || !m_pPdfView->GetSafeHwnd())
		return 0;
	CRect rc;
	m_pPdfView->GetClientRect(&rc);
	return rc.Width();
}

void CInlineAnnotController::CloseColorPopup()
{
	if (m_state.colorPopupOpen)
	{
		m_state.colorPopupOpen = false;
		if (m_cb.invalidateView)
			m_cb.invalidateView();
	}
}

void CInlineAnnotController::ToggleCaretBlink()
{
	if (!m_state.active)
		return;
	m_state.caretVisible = !m_state.caretVisible;
	if (m_cb.invalidateView)
		m_cb.invalidateView();
}

void CInlineAnnotController::OnEditChanged()
{
	if (!m_state.active)
		return;
	m_state.justCreatedFromMenu = false;
	m_state.caretVisible = true;
	if (m_cb.invalidateView)
		m_cb.invalidateView();
}

void CInlineAnnotController::StartAt(int pageNumber, float fitzX, float fitzY,
	const CString& initialText, bool fromToolbarMenu, const CPDFLayoutEngine& layout)
{
	m_pLastLayout = &layout;
	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!pDoc || !pDoc->IsOpen() || pageNumber < 0 || pageNumber >= pDoc->GetTotalPages())
		return;

	if (m_state.active)
		Finish(false);

	fz_rect bounds = {};
	if (!TryGetDocumentPageBaseBounds(pDoc, pageNumber, bounds, m_pRenderLock))
		return;

	const int rot = pDoc->GetPageRotation(pageNumber);
	const float origW = bounds.x1 - bounds.x0;
	const float origH = bounds.y1 - bounds.y0;
	const float effW = max(60.0f, (rot == 90 || rot == 270) ? origH : origW);
	const float effH = max(60.0f, (rot == 90 || rot == 270) ? origW : origH);

	const QuadPointF rotPt = TransformPdfPointToBitmap(fitzX, fitzY, bounds, rot, 1.0f);

	m_state = State{};
	m_state.active = true;
	m_state.pageNumber = pageNumber;
	m_state.existingAnnotIndex = -1;
	m_state.color = m_defaultTextColor;
	m_state.fontSizePt = m_defaultFontSizePt;
	m_state.charSpacingPt = m_defaultCharSpacingPt;
	m_state.widthPt = min(effW - 8.0f, max(125.0f, m_state.fontSizePt * 9.5f));
	m_state.userResizedWidth = false;
	m_state.localXPt = max(4.0f, min(rotPt.x, max(4.0f, effW - m_state.widthPt - 4.0f)));
	m_state.localYPt = max(4.0f, min(rotPt.y, max(4.0f, effH - m_state.fontSizePt * 2.0f - 4.0f)));
	m_state.justCreatedFromMenu = fromToolbarMenu;
	m_state.caretVisible = true;

	if (m_edit.GetSafeHwnd())
	{
		m_edit.SetWindowText(initialText);
		m_edit.ShowWindow(SW_SHOWNOACTIVATE);
		m_edit.SetFocus();
		const int len = initialText.GetLength();
		m_edit.SetSel(len, len);
	}

	if (m_cb.setCaretTimer)
		m_cb.setCaretTimer(true);
	if (m_cb.setStatusMessage)
	{
		m_cb.setStatusMessage(
			_T("文字批注编辑中：直接输入文字，拖左侧蓝条移动，拖右侧圆点调宽，点 ✕ 或按 Esc 完成"));
	}
	if (m_cb.invalidateView)
		m_cb.invalidateView();
}

void CInlineAnnotController::StartFromExisting(int pageNumber, const PageAnnotHitInfo& hitInfo)
{
	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!pDoc || !pDoc->IsOpen() || pageNumber < 0 || pageNumber >= pDoc->GetTotalPages() ||
		hitInfo.annotIndex < 0 || hitInfo.type != PDF_ANNOT_FREE_TEXT)
	{
		return;
	}

	if (m_state.active)
		Finish(false);

	fz_rect bounds = {};
	if (!TryGetDocumentPageBaseBounds(pDoc, pageNumber, bounds, m_pRenderLock))
		return;

	const int rot = pDoc->GetPageRotation(pageNumber);
	const fz_quad annotQuad = fz_quad_from_rect(hitInfo.fitzBounds);
	const QuadPointF pts[4] = {
		TransformPdfPointToBitmap(annotQuad.ul.x, annotQuad.ul.y, bounds, rot, 1.0f),
		TransformPdfPointToBitmap(annotQuad.ur.x, annotQuad.ur.y, bounds, rot, 1.0f),
		TransformPdfPointToBitmap(annotQuad.ll.x, annotQuad.ll.y, bounds, rot, 1.0f),
		TransformPdfPointToBitmap(annotQuad.lr.x, annotQuad.lr.y, bounds, rot, 1.0f)
	};
	float minX = pts[0].x, maxX = pts[0].x;
	float minY = pts[0].y, maxY = pts[0].y;
	for (int i = 1; i < 4; ++i)
	{
		minX = min(minX, pts[i].x);
		maxX = max(maxX, pts[i].x);
		minY = min(minY, pts[i].y);
		maxY = max(maxY, pts[i].y);
	}

	{
		CSingleLock lock(m_pRenderLock, m_pRenderLock != nullptr);
		SetPageAnnotationEditingHidden(pDoc, pageNumber, hitInfo.annotIndex, true);
	}
	if (m_cb.renderVisiblePages)
		m_cb.renderVisiblePages();

	m_state = State{};
	m_state.active = true;
	m_state.pageNumber = pageNumber;
	m_state.existingAnnotIndex = hitInfo.annotIndex;
	m_state.color = hitInfo.textColor;
	m_state.fontSizePt = hitInfo.fontSizePt;
	m_state.charSpacingPt = hitInfo.charSpacingPt;
	m_state.localXPt = max(1.0f, minX);
	m_state.localYPt = max(1.0f, minY);
	m_state.widthPt = max(56.0f, maxX - minX);
	m_state.userResizedWidth = true;
	m_state.caretVisible = true;

	m_defaultTextColor = m_state.color;
	m_defaultFontSizePt = m_state.fontSizePt;
	m_defaultCharSpacingPt = m_state.charSpacingPt;

	if (m_edit.GetSafeHwnd())
	{
		m_edit.SetWindowText(hitInfo.contents);
		m_edit.ShowWindow(SW_SHOWNOACTIVATE);
		m_edit.SetFocus();
		const int len = hitInfo.contents.GetLength();
		m_edit.SetSel(len, len);
	}

	if (m_cb.setCaretTimer)
		m_cb.setCaretTimer(true);
	if (m_cb.setStatusMessage)
	{
		m_cb.setStatusMessage(
			_T("编辑文字批注：可移动位置、修改文字/颜色/字号/文字间距、删除或点 ✕ 完成退出"));
	}
	if (m_cb.invalidateView)
		m_cb.invalidateView();
}

void CInlineAnnotController::Finish(bool discard)
{
	if (!m_state.active)
		return;

	const State st = m_state;
	m_state = State{};
	if (m_cb.setCaretTimer)
		m_cb.setCaretTimer(false);

	CString finalText;
	if (m_edit.GetSafeHwnd())
	{
		m_edit.GetWindowText(finalText);
		m_edit.SetWindowText(_T(""));
		m_edit.ShowWindow(SW_HIDE);
	}
	if (::GetFocus() == m_edit.GetSafeHwnd())
	{
		if (m_pPdfView && m_pPdfView->GetSafeHwnd())
			m_pPdfView->SetFocus();
		else if (m_pParentDlg && m_pParentDlg->GetSafeHwnd())
			m_pParentDlg->SetFocus();
	}

	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!pDoc || !pDoc->IsOpen() || st.pageNumber < 0 || st.pageNumber >= pDoc->GetTotalPages())
	{
		if (m_cb.invalidateView)
			m_cb.invalidateView();
		return;
	}

	CString trimmed = finalText;
	trimmed.Trim();

	if (discard)
	{
		if (st.existingAnnotIndex >= 0)
		{
			CSingleLock lock(m_pRenderLock, m_pRenderLock != nullptr);
			SetPageAnnotationEditingHidden(pDoc, st.pageNumber, st.existingAnnotIndex, false);
		}
		if (m_cb.renderVisiblePages)
			m_cb.renderVisiblePages();
		return;
	}

	if (trimmed.IsEmpty())
	{
		if (st.existingAnnotIndex >= 0)
		{
			{
				CSingleLock lock(m_pRenderLock, m_pRenderLock != nullptr);
				DeletePageAnnotationAt(pDoc, st.pageNumber, st.existingAnnotIndex);
			}
			if (m_cb.onDocumentAnnotationMutated)
				m_cb.onDocumentAnnotationMutated(st.pageNumber);
			if (m_cb.setStatusMessage)
				m_cb.setStatusMessage(_T("文字为空，已移除该文字批注（按 Ctrl+S 保存写回原 PDF）"));
		}
		else
		{
			if (m_cb.restoreDefaultStatus)
				m_cb.restoreDefaultStatus();
			if (m_cb.invalidateView)
				m_cb.invalidateView();
		}
		return;
	}

	fz_rect bounds = {};
	if (!pDoc->GetPageBaseBounds(st.pageNumber, bounds) &&
		!TryGetDocumentPageBaseBounds(pDoc, st.pageNumber, bounds, m_pRenderLock))
	{
		if (st.existingAnnotIndex >= 0)
		{
			CSingleLock lock(m_pRenderLock, m_pRenderLock != nullptr);
			SetPageAnnotationEditingHidden(pDoc, st.pageNumber, st.existingAnnotIndex, false);
		}
		if (m_cb.renderVisiblePages)
			m_cb.renderVisiblePages();
		return;
	}

	const int rot = pDoc->GetPageRotation(st.pageNumber);
	const float origW = bounds.x1 - bounds.x0;
	const float origH = bounds.y1 - bounds.y0;
	const float effW = max(20.0f, (rot == 90 || rot == 270) ? origH : origW);
	const float effH = max(20.0f, (rot == 90 || rot == 270) ? origW : origH);

	float targetWidthPt = st.widthPt;
	if (!st.userResizedWidth && !finalText.IsEmpty())
	{
		const int firstBreak = finalText.FindOneOf(_T("\r\n"));
		const CString firstPara = (firstBreak >= 0) ? finalText.Left(firstBreak) : finalText;
		const float paraWidthPt = MeasureFreeTextSpanPt(
			firstPara, firstPara.GetLength(), st.fontSizePt, st.charSpacingPt) + 18.0f;
		const float autoMaxW = min(300.0f, max(80.0f, effW - st.localXPt - 4.0f));
		if (paraWidthPt > targetWidthPt)
			targetWidthPt = min(autoMaxW, paraWidthPt);
	}

	std::vector<FreeTextVisualLine> wrappedLines;
	LayoutFreeTextVisualLines(nullptr, nullptr, 1.0f, finalText, st.fontSizePt, st.charSpacingPt,
		max(20.0f, targetWidthPt - 8.0f), wrappedLines);

	float maxLineW = 0.0f;
	for (const auto& ln : wrappedLines)
	{
		if (!ln.text.IsEmpty())
		{
			maxLineW = max(maxLineW, MeasureFreeTextSpanPt(
				ln.text, ln.text.GetLength(), st.fontSizePt, st.charSpacingPt));
		}
	}

	const float boxW = max(32.0f, min(effW - 4.0f, max(targetWidthPt, maxLineW + 8.0f)));
	const float boxH = max(st.fontSizePt * 1.45f + 6.0f,
		min(effH - 4.0f,
			static_cast<float>(wrappedLines.size()) * st.fontSizePt * 1.32f +
			st.fontSizePt * 0.16f + 6.0f));
	const float localXPt = max(2.0f, min(st.localXPt, max(2.0f, effW - boxW - 2.0f)));
	const float localYPt = max(2.0f, min(st.localYPt, max(2.0f, effH - boxH - 2.0f)));

	auto rotPtToFitz = [&](float rx, float ry, float& outFx, float& outFy)
	{
		switch ((rot % 360 + 360) % 360)
		{
		case 90:
			outFx = bounds.x0 + ry;
			outFy = bounds.y0 + origH - rx;
			break;
		case 180:
			outFx = bounds.x0 + origW - rx;
			outFy = bounds.y0 + origH - ry;
			break;
		case 270:
			outFx = bounds.x0 + origW - ry;
			outFy = bounds.y0 + rx;
			break;
		default:
			outFx = bounds.x0 + rx;
			outFy = bounds.y0 + ry;
			break;
		}
	};

	float fx[4] = {}, fy[4] = {};
	rotPtToFitz(localXPt, localYPt, fx[0], fy[0]);
	rotPtToFitz(localXPt + boxW, localYPt, fx[1], fy[1]);
	rotPtToFitz(localXPt, localYPt + boxH, fx[2], fy[2]);
	rotPtToFitz(localXPt + boxW, localYPt + boxH, fx[3], fy[3]);

	float minFx = fx[0], maxFx = fx[0], minFy = fy[0], maxFy = fy[0];
	for (int i = 1; i < 4; ++i)
	{
		minFx = min(minFx, fx[i]);
		maxFx = max(maxFx, fx[i]);
		minFy = min(minFy, fy[i]);
		maxFy = max(maxFy, fy[i]);
	}
	const fz_rect fitzRect = fz_make_rect(
		max(bounds.x0, minFx), max(bounds.y0, minFy),
		min(bounds.x1, maxFx), min(bounds.y1, maxFy));

	bool ok = false;
	{
		CSingleLock lock(m_pRenderLock, m_pRenderLock != nullptr);
		ok = UpsertFreeTextAnnotation(pDoc, st.pageNumber, st.existingAnnotIndex, fitzRect,
			finalText, st.color, st.fontSizePt, st.charSpacingPt);
		if (!ok && st.existingAnnotIndex >= 0)
			SetPageAnnotationEditingHidden(pDoc, st.pageNumber, st.existingAnnotIndex, false);
	}

	if (ok)
	{
		if (m_cb.onDocumentAnnotationMutated)
			m_cb.onDocumentAnnotationMutated(st.pageNumber);
		if (m_cb.setStatusMessage)
		{
			m_cb.setStatusMessage(
				_T("已保存文字批注到页面（点击文字可再次移动或修改，按 Ctrl+S 写回原 PDF）"));
		}
	}
	else
	{
		if (m_cb.renderVisiblePages)
			m_cb.renderVisiblePages();
		if (m_pParentDlg && m_pParentDlg->GetSafeHwnd())
		{
			m_pParentDlg->MessageBox(
				_T("无法在当前文档中写入文字批注，请确认该文件为可编辑的 PDF 格式。"),
				_T("批注失败"), MB_OK | MB_ICONWARNING);
		}
	}
}

void CInlineAnnotController::DeleteActive()
{
	if (!m_state.active)
		return;

	const int pageNum = m_state.pageNumber;
	const int existingIdx = m_state.existingAnnotIndex;
	m_state = State{};
	if (m_cb.setCaretTimer)
		m_cb.setCaretTimer(false);

	if (m_edit.GetSafeHwnd())
	{
		m_edit.SetWindowText(_T(""));
		m_edit.ShowWindow(SW_HIDE);
	}
	if (m_pPdfView && m_pPdfView->GetSafeHwnd())
		m_pPdfView->SetFocus();
	else if (m_pParentDlg && m_pParentDlg->GetSafeHwnd())
		m_pParentDlg->SetFocus();

	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (pDoc && pDoc->IsOpen() && existingIdx >= 0 && pageNum >= 0 && pageNum < pDoc->GetTotalPages())
	{
		bool deleted = false;
		{
			CSingleLock lock(m_pRenderLock, m_pRenderLock != nullptr);
			deleted = DeletePageAnnotationAt(pDoc, pageNum, existingIdx);
		}
		if (deleted)
		{
			if (m_cb.onDocumentAnnotationMutated)
				m_cb.onDocumentAnnotationMutated(pageNum);
			if (m_cb.setStatusMessage)
				m_cb.setStatusMessage(_T("已删除文字批注（按 Ctrl+S 保存写回原 PDF）"));
			return;
		}
	}

	if (m_cb.restoreDefaultStatus)
		m_cb.restoreDefaultStatus();
	if (m_cb.invalidateView)
		m_cb.invalidateView();
}

bool CInlineAnnotController::hitTestMoveBorder(CPoint viewPt) const
{
	if (!m_state.active || m_state.boxViewRect.IsRectEmpty())
		return false;

	const int outerPad = DpiScale(3, m_dpi);
	const int innerPad = DpiScale(4, m_dpi);
	const int resizePad = DpiScale(5, m_dpi);

	CRect outer = m_state.boxViewRect;
	outer.InflateRect(outerPad, outerPad);
	if (!outer.PtInRect(viewPt))
		return false;

	CRect resizeHit = m_state.resizeHandleViewRect;
	if (!resizeHit.IsRectEmpty())
	{
		resizeHit.InflateRect(resizePad, resizePad);
		if (resizeHit.PtInRect(viewPt))
			return false;
	}

	CRect inner = m_state.boxViewRect;
	inner.DeflateRect(innerPad, innerPad);
	return !inner.PtInRect(viewPt);
}

int CInlineAnnotController::hitTestToolbar(CPoint viewPt) const
{
	if (!m_state.active)
		return BTN_NONE;
	for (int i = 0; i < BTN_COUNT; ++i)
	{
		if (!m_state.toolbarBtnRects[i].IsRectEmpty() &&
			m_state.toolbarBtnRects[i].PtInRect(viewPt))
		{
			return i;
		}
	}
	return BTN_NONE;
}

int CInlineAnnotController::hitTestColorSwatch(CPoint viewPt) const
{
	if (!m_state.active || !m_state.colorPopupOpen)
		return -1;
	for (int i = 0; i < SWATCH_COUNT; ++i)
	{
		if (!m_state.colorSwatchRects[i].IsRectEmpty() &&
			m_state.colorSwatchRects[i].PtInRect(viewPt))
		{
			return i;
		}
	}
	return -1;
}

int CInlineAnnotController::hitTestCharIndex(
	CPoint viewPt, CPoint panOffset, const CPDFLayoutEngine& layout)
{
	if (!m_state.active || !m_edit.GetSafeHwnd() || !m_pPdfView || !m_pPdfView->GetSafeHwnd())
		return 0;

	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!pDoc || !pDoc->IsOpen())
		return 0;

	CString fullText;
	m_edit.GetWindowText(fullText);
	if (fullText.IsEmpty())
		return 0;

	fz_rect bounds = {};
	float scale = 0.0f;
	int offsetX = 0, offsetY = 0;
	if (!layout.GetPageTransform(pDoc, m_state.pageNumber, getViewWidth(), panOffset, m_dpi,
		bounds, scale, offsetX, offsetY, m_pRenderLock) || scale <= 0.01f)
	{
		return fullText.GetLength();
	}

	CClientDC dc(m_pPdfView);
	const int fontPx = max(8, static_cast<int>(std::round(m_state.fontSizePt * scale)));
	CFont font;
	font.CreateFont(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, 0,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑"));

	std::vector<FreeTextVisualLine> lines;
	LayoutFreeTextVisualLines(dc.GetSafeHdc(), static_cast<HFONT>(font.GetSafeHandle()), scale,
		fullText, m_state.fontSizePt, m_state.charSpacingPt,
		max(20.0f, m_state.widthPt - 8.0f), lines);
	if (lines.empty())
		return 0;

	const float padXPt = 4.0f;
	const float padYPt = 3.0f;
	const float lineStepPx = max(10.0f, m_state.fontSizePt * 1.32f * scale);
	const int textTopPx = offsetY + static_cast<int>(std::round((m_state.localYPt + padYPt) * scale));
	const int textLeftPx = offsetX + static_cast<int>(std::round((m_state.localXPt + padXPt) * scale));

	int lineIdx = static_cast<int>(std::floor((viewPt.y - textTopPx) / lineStepPx));
	lineIdx = max(0, min(static_cast<int>(lines.size()) - 1, lineIdx));

	const FreeTextVisualLine& ln = lines[lineIdx];
	const int relX = viewPt.x - textLeftPx;
	if (relX <= 0 || ln.text.IsEmpty())
		return ln.startChar;

	HFONT hFont = static_cast<HFONT>(font.GetSafeHandle());
	int bestOffset = ln.text.GetLength();
	int prevW = 0;
	for (int i = 1; i <= ln.text.GetLength(); ++i)
	{
		if (i < ln.text.GetLength() && ln.text[i - 1] >= 0xD800 && ln.text[i - 1] <= 0xDBFF)
			continue;
		const int w = MeasureTextWithCharSpacingPx(dc.GetSafeHdc(), hFont, ln.text, i,
			m_state.fontSizePt, m_state.charSpacingPt, scale);
		if (relX <= (prevW + w) / 2)
		{
			bestOffset = i - ((i >= 2 && ln.text[i - 2] >= 0xD800 && ln.text[i - 2] <= 0xDBFF) ? 2 : 1);
			break;
		}
		prevW = w;
	}
	return ln.startChar + bestOffset;
}

bool CInlineAnnotController::handleKeyNav(
	UINT vk, bool shift, CPoint panOffset, const CPDFLayoutEngine& layout)
{
	if (!m_state.active || !m_edit.GetSafeHwnd() || !m_pPdfView || !m_pPdfView->GetSafeHwnd())
		return false;

	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!pDoc || !pDoc->IsOpen())
		return false;

	CString fullText;
	m_edit.GetWindowText(fullText);
	int selStart = 0, selEnd = 0;
	m_edit.GetSel(selStart, selEnd);

	fz_rect bounds = {};
	float scale = 0.0f;
	int offsetX = 0, offsetY = 0;
	if (!layout.GetPageTransform(pDoc, m_state.pageNumber, getViewWidth(), panOffset, m_dpi,
		bounds, scale, offsetX, offsetY, m_pRenderLock) || scale <= 0.01f)
	{
		return false;
	}

	CClientDC dc(m_pPdfView);
	const int fontPx = max(8, static_cast<int>(std::round(m_state.fontSizePt * scale)));
	CFont font;
	font.CreateFont(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, 0,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑"));

	HFONT hFont = static_cast<HFONT>(font.GetSafeHandle());
	std::vector<FreeTextVisualLine> lines;
	LayoutFreeTextVisualLines(dc.GetSafeHdc(), hFont, scale,
		fullText, m_state.fontSizePt, m_state.charSpacingPt,
		max(20.0f, m_state.widthPt - 8.0f), lines);
	if (lines.empty())
		return false;

	int curLine = 0;
	for (int i = 0; i < static_cast<int>(lines.size()); ++i)
	{
		if (selEnd >= lines[i].startChar && selEnd <= lines[i].endChar)
		{
			curLine = i;
			const bool softWrappedNext = (i + 1 < static_cast<int>(lines.size())) &&
				(lines[i + 1].startChar == lines[i].endChar) &&
				(selEnd == lines[i].endChar);
			if (!softWrappedNext)
				break;
		}
	}

	int newCaret = selEnd;
	if (vk == VK_HOME)
	{
		newCaret = lines[curLine].startChar;
	}
	else if (vk == VK_END)
	{
		newCaret = lines[curLine].endChar;
	}
	else if (vk == VK_UP || vk == VK_DOWN)
	{
		const int targetLine = (vk == VK_UP) ? max(0, curLine - 1) :
			min(static_cast<int>(lines.size()) - 1, curLine + 1);
		if (targetLine == curLine)
			return true;

		const int colChars = max(0, min(lines[curLine].text.GetLength(), selEnd - lines[curLine].startChar));
		const int curX = (colChars > 0) ? MeasureTextWithCharSpacingPx(
			dc.GetSafeHdc(), hFont, lines[curLine].text, colChars,
			m_state.fontSizePt, m_state.charSpacingPt, scale) : 0;

		const FreeTextVisualLine& dst = lines[targetLine];
		int bestOff = dst.text.GetLength();
		int prevW = 0;
		for (int i = 1; i <= dst.text.GetLength(); ++i)
		{
			if (i < dst.text.GetLength() && dst.text[i - 1] >= 0xD800 && dst.text[i - 1] <= 0xDBFF)
				continue;
			const int w = MeasureTextWithCharSpacingPx(dc.GetSafeHdc(), hFont, dst.text, i,
				m_state.fontSizePt, m_state.charSpacingPt, scale);
			if (curX <= (prevW + w) / 2)
			{
				bestOff = i - ((i >= 2 && dst.text[i - 2] >= 0xD800 && dst.text[i - 2] <= 0xDBFF) ? 2 : 1);
				break;
			}
			prevW = w;
		}
		newCaret = dst.startChar + bestOff;
	}
	else
	{
		return false;
	}

	if (shift)
		m_edit.SetSel(selStart, newCaret);
	else
		m_edit.SetSel(newCaret, newCaret);
	return true;
}

bool CInlineAnnotController::OnLButtonDown(UINT nFlags, CPoint viewPt, CPoint panOffset,
	const CPDFLayoutEngine& layout, bool& outNeedSetCapture)
{
	outNeedSetCapture = false;
	m_lastKnownPanOffset = panOffset;
	m_pLastLayout = &layout;

	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!IsVisible(pDoc))
		return false;

	if (m_state.colorPopupOpen)
	{
		const int hitSwatch = hitTestColorSwatch(viewPt);
		if (hitSwatch >= 0)
		{
			m_state.pressedColorSwatch = hitSwatch;
			outNeedSetCapture = true;
			if (m_cb.invalidateView)
				m_cb.invalidateView();
			return true;
		}
		if (!m_state.colorPopupViewRect.IsRectEmpty() &&
			m_state.colorPopupViewRect.PtInRect(viewPt))
		{
			if (m_edit.GetSafeHwnd())
				m_edit.SetFocus();
			return true;
		}
		if (hitTestToolbar(viewPt) != BTN_COLOR)
		{
			m_state.colorPopupOpen = false;
			if (m_cb.invalidateView)
				m_cb.invalidateView();
		}
	}

	const int hitBarBtn = hitTestToolbar(viewPt);
	if (hitBarBtn != BTN_NONE)
	{
		m_state.pressedToolbarBtn = hitBarBtn;
		outNeedSetCapture = true;
		if (m_cb.invalidateView)
			m_cb.invalidateView();
		return true;
	}
	if (!m_state.toolbarViewRect.IsRectEmpty() &&
		m_state.toolbarViewRect.PtInRect(viewPt))
	{
		if (m_edit.GetSafeHwnd())
			m_edit.SetFocus();
		return true;
	}

	CRect resizeHit = m_state.resizeHandleViewRect;
	const int resizePad = DpiScale(4, m_dpi);
	if (!resizeHit.IsRectEmpty())
		resizeHit.InflateRect(resizePad, resizePad);
	if (!resizeHit.IsRectEmpty() && resizeHit.PtInRect(viewPt))
	{
		m_state.draggingResizeW = true;
		m_state.justCreatedFromMenu = false;
		m_state.dragStartView = viewPt;
		m_state.dragStartWidthPt = m_state.widthPt;
		outNeedSetCapture = true;
		::SetCursor(::LoadCursor(nullptr, IDC_SIZEWE));
		return true;
	}

	if ((!m_state.moveHandleViewRect.IsRectEmpty() &&
		m_state.moveHandleViewRect.PtInRect(viewPt)) ||
		hitTestMoveBorder(viewPt))
	{
		m_state.draggingMove = true;
		m_state.justCreatedFromMenu = false;
		m_state.dragStartView = viewPt;
		m_state.dragStartLocalXPt = m_state.localXPt;
		m_state.dragStartLocalYPt = m_state.localYPt;
		outNeedSetCapture = true;
		::SetCursor(::LoadCursor(nullptr, IDC_SIZEALL));
		return true;
	}

	if (!m_state.boxViewRect.IsRectEmpty() &&
		m_state.boxViewRect.PtInRect(viewPt))
	{
		m_state.justCreatedFromMenu = false;
		const int charIdx = hitTestCharIndex(viewPt, panOffset, layout);
		if (m_edit.GetSafeHwnd())
		{
			if (nFlags & MK_SHIFT)
			{
				int curStart = 0, curEnd = 0;
				m_edit.GetSel(curStart, curEnd);
				m_edit.SetSel(curStart, charIdx);
				m_state.selectAnchorChar = curStart;
			}
			else
			{
				m_edit.SetSel(charIdx, charIdx);
				m_state.selectAnchorChar = charIdx;
			}
			m_edit.SetFocus();
		}
		m_state.selectingText = true;
		m_state.caretVisible = true;
		outNeedSetCapture = true;
		if (m_cb.invalidateView)
			m_cb.invalidateView();
		return true;
	}

	// 点击输入框外：支持刚从菜单创建空批注时重定位，或直接切换到另一处 FreeText 批注
	CString curAnnotText;
	if (m_edit.GetSafeHwnd())
		m_edit.GetWindowText(curAnnotText);

	const int viewWidth = getViewWidth();
	int clickAnnotPage = -1;
	PageAnnotHitInfo clickAnnotHit;
	bool hitOtherFreeText = false;
	const int hitPage = layout.GetPageAtViewPoint(pDoc, viewPt, viewWidth, panOffset, m_dpi, false, m_pRenderLock);
	if (hitPage >= 0)
	{
		float fitzX = 0.0f, fitzY = 0.0f;
		if (layout.ScreenPointToPdfCoords(pDoc, viewPt, hitPage, viewWidth, panOffset, m_dpi,
			fitzX, fitzY, m_pRenderLock))
		{
			CSingleLock lock(m_pRenderLock, m_pRenderLock != nullptr);
			if (HitTestPageAnnotation(pDoc, hitPage, fitzX, fitzY, clickAnnotHit) &&
				clickAnnotHit.type == PDF_ANNOT_FREE_TEXT)
			{
				clickAnnotPage = hitPage;
				hitOtherFreeText = true;
			}
		}
	}

	if (m_state.justCreatedFromMenu && curAnnotText.IsEmpty() && !hitOtherFreeText)
	{
		float targetFitzX = 0.0f, targetFitzY = 0.0f;
		if (hitPage >= 0 && layout.ScreenPointToPdfCoords(pDoc, viewPt, hitPage, viewWidth,
			panOffset, m_dpi, targetFitzX, targetFitzY, m_pRenderLock))
		{
			StartAt(hitPage, targetFitzX, targetFitzY, CString(), false, layout);
			return true;
		}
	}

	Finish(false);
	if (hitOtherFreeText)
		StartFromExisting(clickAnnotPage, clickAnnotHit);
	return true;
}

bool CInlineAnnotController::OnMouseMove(UINT nFlags, CPoint viewPt, CPoint panOffset,
	const CPDFLayoutEngine& layout, bool isHandDragging)
{
	m_lastKnownPanOffset = panOffset;
	m_pLastLayout = &layout;

	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!IsVisible(pDoc))
		return false;

	const int viewWidth = getViewWidth();

	if (m_state.draggingMove && (nFlags & MK_LBUTTON))
	{
		fz_rect bounds = {};
		float scale = 0.0f;
		int offsetX = 0, offsetY = 0;
		if (layout.GetPageTransform(pDoc, m_state.pageNumber, viewWidth, panOffset, m_dpi,
			bounds, scale, offsetX, offsetY, m_pRenderLock) && scale > 0.01f)
		{
			const int rot = pDoc->GetPageRotation(m_state.pageNumber);
			const float origW = bounds.x1 - bounds.x0;
			const float origH = bounds.y1 - bounds.y0;
			const float effW = (rot == 90 || rot == 270) ? origH : origW;
			const float effH = (rot == 90 || rot == 270) ? origW : origH;
			const float dxPt = static_cast<float>(viewPt.x - m_state.dragStartView.x) / scale;
			const float dyPt = static_cast<float>(viewPt.y - m_state.dragStartView.y) / scale;
			const float estH = max(m_state.fontSizePt * 1.5f,
				m_state.boxViewRect.Height() / scale);
			m_state.localXPt = max(2.0f, min(max(2.0f, effW - m_state.widthPt - 2.0f),
				m_state.dragStartLocalXPt + dxPt));
			m_state.localYPt = max(2.0f, min(max(2.0f, effH - estH - 2.0f),
				m_state.dragStartLocalYPt + dyPt));
			if (m_cb.invalidateView)
				m_cb.invalidateView();
		}
		return true;
	}

	if (m_state.draggingResizeW && (nFlags & MK_LBUTTON))
	{
		fz_rect bounds = {};
		float scale = 0.0f;
		int offsetX = 0, offsetY = 0;
		if (layout.GetPageTransform(pDoc, m_state.pageNumber, viewWidth, panOffset, m_dpi,
			bounds, scale, offsetX, offsetY, m_pRenderLock) && scale > 0.01f)
		{
			const int rot = pDoc->GetPageRotation(m_state.pageNumber);
			const float origW = bounds.x1 - bounds.x0;
			const float origH = bounds.y1 - bounds.y0;
			const float effW = (rot == 90 || rot == 270) ? origH : origW;
			const float dxPt = static_cast<float>(viewPt.x - m_state.dragStartView.x) / scale;
			const float minW = max(44.0f, m_state.fontSizePt * 2.5f + 10.0f);
			const float maxW = max(minW, effW - m_state.localXPt - 4.0f);
			m_state.widthPt = max(minW, min(maxW, m_state.dragStartWidthPt + dxPt));
			m_state.userResizedWidth = true;
			if (m_cb.invalidateView)
				m_cb.invalidateView();
		}
		return true;
	}

	if (m_state.selectingText && (nFlags & MK_LBUTTON))
	{
		const int charIdx = hitTestCharIndex(viewPt, panOffset, layout);
		if (m_edit.GetSafeHwnd())
		{
			m_edit.SetSel(m_state.selectAnchorChar, charIdx);
			m_state.caretVisible = true;
		}
		if (m_cb.invalidateView)
			m_cb.invalidateView();
		return true;
	}

	if (!isHandDragging)
	{
		const int hoverBtn = hitTestToolbar(viewPt);
		const int hoverSwatch = m_state.colorPopupOpen ? hitTestColorSwatch(viewPt) : -1;
		CRect resizeHit = m_state.resizeHandleViewRect;
		const int resizePad = DpiScale(4, m_dpi);
		if (!resizeHit.IsRectEmpty())
			resizeHit.InflateRect(resizePad, resizePad);
		const bool hoverResize = !resizeHit.IsRectEmpty() && resizeHit.PtInRect(viewPt);
		const bool hoverMove = !hoverResize &&
			!m_state.moveHandleViewRect.IsRectEmpty() &&
			m_state.moveHandleViewRect.PtInRect(viewPt);
		const bool hoverBorder = !hoverResize && !hoverMove &&
			hitTestMoveBorder(viewPt);

		if (hoverBtn != m_state.hoverToolbarBtn ||
			hoverSwatch != m_state.hoverColorSwatch ||
			hoverResize != m_state.hoverResizeHandle ||
			hoverMove != m_state.hoverMoveHandle ||
			hoverBorder != m_state.hoverBorderMove)
		{
			m_state.hoverToolbarBtn = hoverBtn;
			m_state.hoverColorSwatch = hoverSwatch;
			m_state.hoverResizeHandle = hoverResize;
			m_state.hoverMoveHandle = hoverMove;
			m_state.hoverBorderMove = hoverBorder;
			if (m_cb.invalidateView)
				m_cb.invalidateView();
		}
	}
	return false;
}

bool CInlineAnnotController::OnLButtonUp(
	CPoint viewPt, bool& outNeedReleaseCapture, bool& outNeedRefreshCursor)
{
	outNeedReleaseCapture = false;
	outNeedRefreshCursor = false;

	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!IsVisible(pDoc))
		return false;

	if (m_state.pressedColorSwatch >= 0)
	{
		const int pressedIdx = m_state.pressedColorSwatch;
		m_state.pressedColorSwatch = -1;
		outNeedReleaseCapture = true;
		const int releaseIdx = hitTestColorSwatch(viewPt);
		if (releaseIdx == pressedIdx)
		{
			m_state.color = kAnnotPalette[releaseIdx];
			m_defaultTextColor = m_state.color;
			m_state.colorPopupOpen = false;
			if (m_cb.setStatusMessage)
				m_cb.setStatusMessage(_T("文字批注：已更新字体颜色"));
		}
		if (m_edit.GetSafeHwnd())
			m_edit.SetFocus();
		if (m_cb.invalidateView)
			m_cb.invalidateView();
		return true;
	}

	if (m_state.pressedToolbarBtn != BTN_NONE)
	{
		const int pressedBtn = m_state.pressedToolbarBtn;
		m_state.pressedToolbarBtn = BTN_NONE;
		outNeedReleaseCapture = true;
		const int releaseBtn = hitTestToolbar(viewPt);
		if (releaseBtn == pressedBtn)
		{
			if (releaseBtn == BTN_COLOR)
			{
				m_state.colorPopupOpen = !m_state.colorPopupOpen;
			}
			else if (releaseBtn == BTN_FONT_INC)
			{
				m_state.colorPopupOpen = false;
				m_state.fontSizePt = min(48.0f, m_state.fontSizePt + 2.0f);
				m_defaultFontSizePt = m_state.fontSizePt;
				if (m_cb.setStatusMessage)
				{
					CString tip;
					tip.Format(_T("文字批注：字号 %.0f pt"), m_state.fontSizePt);
					m_cb.setStatusMessage(tip);
				}
			}
			else if (releaseBtn == BTN_FONT_DEC)
			{
				m_state.colorPopupOpen = false;
				m_state.fontSizePt = max(8.0f, m_state.fontSizePt - 2.0f);
				m_defaultFontSizePt = m_state.fontSizePt;
				if (m_cb.setStatusMessage)
				{
					CString tip;
					tip.Format(_T("文字批注：字号 %.0f pt"), m_state.fontSizePt);
					m_cb.setStatusMessage(tip);
				}
			}
			else if (releaseBtn == BTN_CHAR_SPACE_INC)
			{
				m_state.colorPopupOpen = false;
				m_state.charSpacingPt = min(24.0f, m_state.charSpacingPt + 1.2f);
				m_defaultCharSpacingPt = m_state.charSpacingPt;
				if (m_cb.setStatusMessage)
				{
					CString tip;
					tip.Format(_T("文字批注：文字间距 +%.1f pt"), m_state.charSpacingPt);
					m_cb.setStatusMessage(tip);
				}
			}
			else if (releaseBtn == BTN_CHAR_SPACE_DEC)
			{
				m_state.colorPopupOpen = false;
				m_state.charSpacingPt = max(0.0f, m_state.charSpacingPt - 1.2f);
				m_defaultCharSpacingPt = m_state.charSpacingPt;
				if (m_cb.setStatusMessage)
				{
					CString tip;
					tip.Format(_T("文字批注：文字间距 +%.1f pt"), m_state.charSpacingPt);
					m_cb.setStatusMessage(tip);
				}
			}
			else if (releaseBtn == BTN_DELETE)
			{
				DeleteActive();
				return true;
			}
			else if (releaseBtn == BTN_EXIT)
			{
				Finish(false);
				return true;
			}
		}
		if (m_state.active && m_edit.GetSafeHwnd())
			m_edit.SetFocus();
		if (m_cb.invalidateView)
			m_cb.invalidateView();
		return true;
	}

	if (m_state.draggingMove || m_state.draggingResizeW || m_state.selectingText)
	{
		m_state.draggingMove = false;
		m_state.draggingResizeW = false;
		m_state.selectingText = false;
		outNeedReleaseCapture = true;
		outNeedRefreshCursor = true;
		if (m_edit.GetSafeHwnd())
			m_edit.SetFocus();
		if (m_cb.invalidateView)
			m_cb.invalidateView();
		return true;
	}
	return false;
}

void CInlineAnnotController::OnCaptureLost()
{
	m_state.pressedToolbarBtn = BTN_NONE;
	m_state.pressedColorSwatch = -1;
	m_state.draggingMove = false;
	m_state.draggingResizeW = false;
	m_state.selectingText = false;
}

void CInlineAnnotController::OnMouseLeave(bool& outNeedRedraw)
{
	outNeedRedraw = false;
	if (m_state.hoverToolbarBtn != BTN_NONE ||
		m_state.hoverColorSwatch != -1 ||
		m_state.hoverMoveHandle ||
		m_state.hoverResizeHandle ||
		m_state.hoverBorderMove)
	{
		m_state.hoverToolbarBtn = BTN_NONE;
		m_state.hoverColorSwatch = -1;
		m_state.hoverMoveHandle = false;
		m_state.hoverResizeHandle = false;
		m_state.hoverBorderMove = false;
		outNeedRedraw = true;
	}
}

bool CInlineAnnotController::QueryCursor(
	CPoint viewPt, HCURSOR hHandCursor, HCURSOR& outCursor) const
{
	if (!m_state.active)
		return false;

	const HCURSOR handCur = hHandCursor ? hHandCursor : ::LoadCursor(nullptr, IDC_HAND);
	if (m_state.draggingMove)
	{
		outCursor = ::LoadCursor(nullptr, IDC_SIZEALL);
		return true;
	}
	if (m_state.draggingResizeW)
	{
		outCursor = ::LoadCursor(nullptr, IDC_SIZEWE);
		return true;
	}
	if (m_state.colorPopupOpen && hitTestColorSwatch(viewPt) >= 0)
	{
		outCursor = handCur;
		return true;
	}
	const int hitAnnotBtn = hitTestToolbar(viewPt);
	if (hitAnnotBtn != BTN_NONE)
	{
		const bool btnDisabled =
			(hitAnnotBtn == BTN_FONT_INC && m_state.fontSizePt >= 47.9f) ||
			(hitAnnotBtn == BTN_FONT_DEC && m_state.fontSizePt <= 8.1f) ||
			(hitAnnotBtn == BTN_CHAR_SPACE_INC && m_state.charSpacingPt >= 23.9f) ||
			(hitAnnotBtn == BTN_CHAR_SPACE_DEC && m_state.charSpacingPt <= 0.01f);
		outCursor = btnDisabled ? ::LoadCursor(nullptr, IDC_ARROW) : handCur;
		return true;
	}
	if (!m_state.toolbarViewRect.IsRectEmpty() && m_state.toolbarViewRect.PtInRect(viewPt))
	{
		outCursor = ::LoadCursor(nullptr, IDC_ARROW);
		return true;
	}
	CRect resizeHit = m_state.resizeHandleViewRect;
	const int resizePad = DpiScale(4, m_dpi);
	if (!resizeHit.IsRectEmpty())
		resizeHit.InflateRect(resizePad, resizePad);
	if (!resizeHit.IsRectEmpty() && resizeHit.PtInRect(viewPt))
	{
		outCursor = ::LoadCursor(nullptr, IDC_SIZEWE);
		return true;
	}
	if ((!m_state.moveHandleViewRect.IsRectEmpty() && m_state.moveHandleViewRect.PtInRect(viewPt)) ||
		hitTestMoveBorder(viewPt))
	{
		outCursor = ::LoadCursor(nullptr, IDC_SIZEALL);
		return true;
	}
	if (!m_state.boxViewRect.IsRectEmpty() && m_state.boxViewRect.PtInRect(viewPt))
	{
		outCursor = ::LoadCursor(nullptr, IDC_IBEAM);
		return true;
	}
	return false;
}

bool CInlineAnnotController::TryShowContextMenu(CWnd* pParentDlg, CPoint viewPt, CPoint screenPt)
{
	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!IsVisible(pDoc) || m_state.boxViewRect.IsRectEmpty() ||
		!m_state.boxViewRect.PtInRect(viewPt) || !m_edit.GetSafeHwnd())
	{
		return false;
	}

	enum InlineEditMenuCmd
	{
		CMD_INLINE_CUT = 1,
		CMD_INLINE_COPY,
		CMD_INLINE_PASTE,
		CMD_INLINE_SELECT_ALL,
		CMD_INLINE_DELETE_ANNOT,
		CMD_INLINE_FINISH
	};
	int selS = 0, selE = 0;
	m_edit.GetSel(selS, selE);
	const UINT hasSelFlag = (selS != selE) ? 0 : MF_GRAYED;
	const UINT canPasteFlag = ::IsClipboardFormatAvailable(CF_UNICODETEXT) ? 0 : MF_GRAYED;
	CMenu editPopup;
	if (editPopup.CreatePopupMenu())
	{
		editPopup.AppendMenu(MF_STRING | hasSelFlag, CMD_INLINE_CUT, _T("剪切\tCtrl+X"));
		editPopup.AppendMenu(MF_STRING | hasSelFlag, CMD_INLINE_COPY, _T("复制\tCtrl+C"));
		editPopup.AppendMenu(MF_STRING | canPasteFlag, CMD_INLINE_PASTE, _T("粘贴\tCtrl+V"));
		editPopup.AppendMenu(MF_STRING, CMD_INLINE_SELECT_ALL, _T("全选\tCtrl+A"));
		editPopup.AppendMenu(MF_SEPARATOR);
		editPopup.AppendMenu(MF_STRING, CMD_INLINE_DELETE_ANNOT, _T("删除该文字批注"));
		editPopup.AppendMenu(MF_STRING, CMD_INLINE_FINISH, _T("完成并退出编辑\tEsc"));
		const UINT editCmd = static_cast<UINT>(editPopup.TrackPopupMenu(
			TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
			screenPt.x, screenPt.y, pParentDlg));
		if (editCmd == CMD_INLINE_CUT)
			m_edit.SendMessage(WM_CUT);
		else if (editCmd == CMD_INLINE_COPY)
			m_edit.SendMessage(WM_COPY);
		else if (editCmd == CMD_INLINE_PASTE)
			m_edit.SendMessage(WM_PASTE);
		else if (editCmd == CMD_INLINE_SELECT_ALL)
		{
			m_edit.SetSel(0, -1);
			if (m_cb.invalidateView)
				m_cb.invalidateView();
		}
		else if (editCmd == CMD_INLINE_DELETE_ANNOT)
		{
			DeleteActive();
			return true;
		}
		else if (editCmd == CMD_INLINE_FINISH)
		{
			Finish(false);
			return true;
		}
		if (m_state.active && m_edit.GetSafeHwnd())
			m_edit.SetFocus();
	}
	return true;
}

void CInlineAnnotController::DrawOverlay(CDC* pDC, const CRect& clientRect,
	bool darkUi, CPoint panOffset, const CPDFLayoutEngine& layout)
{
	m_lastKnownPanOffset = panOffset;
	m_pLastLayout = &layout;

	m_state.boxViewRect.SetRectEmpty();
	m_state.moveHandleViewRect.SetRectEmpty();
	m_state.resizeHandleViewRect.SetRectEmpty();
	m_state.toolbarViewRect.SetRectEmpty();
	m_state.colorPopupViewRect.SetRectEmpty();
	for (auto& rc : m_state.toolbarBtnRects)
		rc.SetRectEmpty();
	for (auto& rc : m_state.colorSwatchRects)
		rc.SetRectEmpty();

	CPDFDocument* pDoc = m_cb.getActiveDocument ? m_cb.getActiveDocument() : nullptr;
	if (!pDC || !IsVisible(pDoc) || clientRect.IsRectEmpty())
		return;

	fz_rect bounds = {};
	float scale = 0.0f;
	int offsetX = 0, offsetY = 0;
	if (!layout.GetPageTransform(pDoc, m_state.pageNumber, clientRect.Width(), panOffset, m_dpi,
		bounds, scale, offsetX, offsetY, m_pRenderLock) || scale <= 0.01f)
	{
		return;
	}

	const int rot = pDoc->GetPageRotation(m_state.pageNumber);
	const float origW = bounds.x1 - bounds.x0;
	const float origH = bounds.y1 - bounds.y0;
	const float effW = max(40.0f, (rot == 90 || rot == 270) ? origH : origW);

	CString fullText;
	int selStart = 0, selEnd = 0;
	if (m_edit.GetSafeHwnd())
	{
		m_edit.GetWindowText(fullText);
		m_edit.GetSel(selStart, selEnd);
	}

	const int fontPx = max(8, static_cast<int>(std::round(m_state.fontSizePt * scale)));
	CFont textFont;
	textFont.CreateFont(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, 0,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑"));

	const float padXPt = 4.0f;
	const float padYPt = 3.0f;
	HFONT hTextFont = static_cast<HFONT>(textFont.GetSafeHandle());

	if (!m_state.userResizedWidth && !fullText.IsEmpty())
	{
		const int firstBreak = fullText.FindOneOf(_T("\r\n"));
		const CString firstPara = (firstBreak >= 0) ? fullText.Left(firstBreak) : fullText;
		const float textW = MeasureFreeTextSpanPt(
			firstPara, firstPara.GetLength(), m_state.fontSizePt, m_state.charSpacingPt) +
			padXPt * 2.0f + 10.0f;
		const float autoMaxW = min(300.0f, max(80.0f, effW - m_state.localXPt - 4.0f));
		if (textW > m_state.widthPt)
			m_state.widthPt = min(autoMaxW, textW);
	}

	std::vector<FreeTextVisualLine> lines;
	LayoutFreeTextVisualLines(pDC->GetSafeHdc(), hTextFont, scale,
		fullText, m_state.fontSizePt, m_state.charSpacingPt,
		max(20.0f, m_state.widthPt - padXPt * 2.0f), lines);

	const float lineStepPt = m_state.fontSizePt * 1.32f;
	const float boxHeightPt = max(m_state.fontSizePt * 1.45f + padYPt * 2.0f,
		static_cast<float>(lines.size()) * lineStepPt +
		m_state.fontSizePt * 0.16f + padYPt * 2.0f);

	const int boxLeft = offsetX + static_cast<int>(std::round(m_state.localXPt * scale));
	const int boxTop = offsetY + static_cast<int>(std::round(m_state.localYPt * scale));
	const int boxRight = boxLeft + max(DpiScale(44, m_dpi), static_cast<int>(std::round(m_state.widthPt * scale)));
	const int boxBottom = boxTop + max(DpiScale(22, m_dpi), static_cast<int>(std::round(boxHeightPt * scale)));

	CRect boxRect(boxLeft, boxTop, boxRight, boxBottom);
	const int handleBarW = DpiScale(12, m_dpi);
	CRect handleRect(boxRect.left - handleBarW, boxRect.top, boxRect.left, boxRect.bottom);
	const int resizeCenterY = (boxRect.top + boxRect.bottom) / 2;
	const int resizeHalf = DpiScale(6, m_dpi);
	CRect resizeRect(boxRect.right - resizeHalf, resizeCenterY - resizeHalf,
		boxRect.right + resizeHalf, resizeCenterY + resizeHalf);

	CRect visTest;
	CRect combinedBox = boxRect;
	combinedBox.UnionRect(&combinedBox, &handleRect);
	if (!visTest.IntersectRect(&combinedBox, &clientRect))
		return;

	m_state.boxViewRect = boxRect;
	m_state.moveHandleViewRect = handleRect;
	m_state.resizeHandleViewRect = resizeRect;

	Gdiplus::Graphics graphics(pDC->GetSafeHdc());
	graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

	auto fillRoundPath = [&](const Gdiplus::RectF& rf, float radius,
		Gdiplus::Color fill, Gdiplus::Color border, float borderW)
	{
		if (rf.Width <= 1.0f || rf.Height <= 1.0f)
			return;
		const float r = max(0.5f, min(radius, min(rf.Width, rf.Height) * 0.5f));
		const float d = r * 2.0f;
		Gdiplus::GraphicsPath path;
		path.AddArc(rf.X, rf.Y, d, d, 180.0f, 90.0f);
		path.AddArc(rf.GetRight() - d, rf.Y, d, d, 270.0f, 90.0f);
		path.AddArc(rf.GetRight() - d, rf.GetBottom() - d, d, d, 0.0f, 90.0f);
		path.AddArc(rf.X, rf.GetBottom() - d, d, d, 90.0f, 90.0f);
		path.CloseFigure();
		if (fill.GetAlpha() > 0)
		{
			Gdiplus::SolidBrush b(fill);
			graphics.FillPath(&b, &path);
		}
		if (borderW > 0.0f && border.GetAlpha() > 0)
		{
			Gdiplus::Pen p(border, borderW);
			graphics.DrawPath(&p, &path);
		}
	};

	const Gdiplus::Color edgeBlue(255, 0, 120, 212);
	{
		Gdiplus::Pen dashPen(edgeBlue, DpiScaleF(1.5f, m_dpi));
		const Gdiplus::REAL dashPattern[2] = { 4.0f, 3.0f };
		dashPen.SetDashPattern(dashPattern, 2);
		Gdiplus::RectF boxRf(
			static_cast<Gdiplus::REAL>(boxRect.left) + 0.5f,
			static_cast<Gdiplus::REAL>(boxRect.top) + 0.5f,
			static_cast<Gdiplus::REAL>(max(1, boxRect.Width() - 1)),
			static_cast<Gdiplus::REAL>(max(1, boxRect.Height() - 1)));
		graphics.DrawRectangle(&dashPen, boxRf);
	}

	{
		const Gdiplus::Color gripColor = (m_state.draggingMove || m_state.hoverMoveHandle) ?
			Gdiplus::Color(255, 0, 96, 176) : edgeBlue;
		Gdiplus::GraphicsPath gripPath;
		const float gx = static_cast<Gdiplus::REAL>(handleRect.left);
		const float gy = static_cast<Gdiplus::REAL>(handleRect.top);
		const float gw = static_cast<Gdiplus::REAL>(handleRect.Width());
		const float gh = static_cast<Gdiplus::REAL>(max(8, handleRect.Height()));
		const float gr = min(DpiScaleF(3.5f, m_dpi), gh * 0.25f);
		gripPath.AddArc(gx, gy, gr * 2.0f, gr * 2.0f, 180.0f, 90.0f);
		gripPath.AddLine(gx + gr, gy, gx + gw + 0.5f, gy);
		gripPath.AddLine(gx + gw + 0.5f, gy, gx + gw + 0.5f, gy + gh);
		gripPath.AddLine(gx + gw + 0.5f, gy + gh, gx + gr, gy + gh);
		gripPath.AddArc(gx, gy + gh - gr * 2.0f, gr * 2.0f, gr * 2.0f, 90.0f, 90.0f);
		gripPath.CloseFigure();
		Gdiplus::SolidBrush gripBrush(gripColor);
		graphics.FillPath(&gripBrush, &gripPath);

		Gdiplus::SolidBrush dotBrush(Gdiplus::Color(245, 255, 255, 255));
		const float dotOffsetX = DpiScaleF(2.0f, m_dpi);
		const float dotStepY = DpiScaleF(4.2f, m_dpi);
		const float dotR = DpiScaleF(1.0f, m_dpi);
		const float cxLeft = gx + gw * 0.5f - dotOffsetX;
		const float cxRight = gx + gw * 0.5f + dotOffsetX;
		const float cyMid = gy + gh * 0.5f;
		for (int row = -1; row <= 1; ++row)
		{
			const float dy = cyMid + row * dotStepY;
			graphics.FillEllipse(&dotBrush, cxLeft - dotR, dy - dotR, dotR * 2.0f, dotR * 2.0f);
			graphics.FillEllipse(&dotBrush, cxRight - dotR, dy - dotR, dotR * 2.0f, dotR * 2.0f);
		}
	}

	{
		Gdiplus::SolidBrush circleFill(
			(m_state.draggingResizeW || m_state.hoverResizeHandle) ?
			Gdiplus::Color(255, 224, 240, 255) : Gdiplus::Color(255, 255, 255, 255));
		Gdiplus::Pen circlePen(edgeBlue, DpiScaleF(2.0f, m_dpi));
		const float circleHalf = DpiScaleF(5.2f, m_dpi);
		const Gdiplus::RectF circleRf(
			static_cast<Gdiplus::REAL>(boxRect.right) - circleHalf,
			static_cast<Gdiplus::REAL>(resizeCenterY) - circleHalf,
			circleHalf * 2.0f, circleHalf * 2.0f);
		graphics.FillEllipse(&circleFill, circleRf);
		graphics.DrawEllipse(&circlePen, circleRf);
	}

	pDC->SetBkMode(TRANSPARENT);
	CFont* pOldFont = pDC->SelectObject(&textFont);

	const int textLeftPx = boxLeft + static_cast<int>(std::round(padXPt * scale));
	const int textTopBasePx = boxTop + static_cast<int>(std::round(padYPt * scale));
	const float lineStepPx = lineStepPt * scale;
	const int glyphHeightPx = max(12, static_cast<int>(std::round(m_state.fontSizePt * 1.32f * scale)));

	COLORREF drawTextColor = m_state.color;
	if (darkUi)
	{
		const int lum = (GetRValue(drawTextColor) * 299 +
			GetGValue(drawTextColor) * 587 + GetBValue(drawTextColor) * 114) / 1000;
		if (lum < 55)
			drawTextColor = RGB(232, 236, 242);
	}

	const int minSel = min(selStart, selEnd);
	const int maxSel = max(selStart, selEnd);
	if (minSel < maxSel && !fullText.IsEmpty())
	{
		Gdiplus::SolidBrush selBrush(Gdiplus::Color(115, 51, 153, 255));
		for (size_t i = 0; i < lines.size(); ++i)
		{
			const FreeTextVisualLine& ln = lines[i];
			const int ovStart = max(minSel, ln.startChar);
			const int ovEnd = min(maxSel, ln.endChar);
			if (ovStart < ovEnd)
			{
				const int preLen = ovStart - ln.startChar;
				const int selLen = ovEnd - ovStart;
				const int x1 = textLeftPx + (preLen > 0 ? MeasureTextWithCharSpacingPx(
					pDC->GetSafeHdc(), hTextFont, ln.text, preLen,
					m_state.fontSizePt, m_state.charSpacingPt, scale) : 0);
				const int x2 = textLeftPx + MeasureTextWithCharSpacingPx(
					pDC->GetSafeHdc(), hTextFont, ln.text, preLen + selLen,
					m_state.fontSizePt, m_state.charSpacingPt, scale);
				const int y1 = textTopBasePx + static_cast<int>(std::round(i * lineStepPx));
				graphics.FillRectangle(&selBrush, x1, y1, max(2, x2 - x1), glyphHeightPx);
			}
		}
	}

	const int savedDc = pDC->SaveDC();
	pDC->IntersectClipRect(boxRect.left + 1, boxRect.top + 1, boxRect.right - 1, boxRect.bottom - 1);
	pDC->SelectObject(&textFont);
	pDC->SetBkMode(TRANSPARENT);
	if (fullText.IsEmpty())
	{
		pDC->SetTextColor(darkUi ? RGB(130, 140, 152) : RGB(158, 168, 180));
		CRect phRect(textLeftPx, textTopBasePx, boxRect.right - 4, boxRect.bottom - 2);
		pDC->DrawText(_T("输入文字..."), &phRect, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
	}
	else
	{
		pDC->SetTextColor(drawTextColor);
		for (size_t i = 0; i < lines.size(); ++i)
		{
			if (lines[i].text.IsEmpty())
				continue;
			const int yPx = textTopBasePx + static_cast<int>(std::round(i * lineStepPx));
			DrawTextWithCharSpacingPx(pDC->GetSafeHdc(), textLeftPx, yPx, lines[i].text,
				m_state.fontSizePt, m_state.charSpacingPt, scale);
		}
	}
	pDC->RestoreDC(savedDc);

	int caretLineIdx = 0;
	for (int i = 0; i < static_cast<int>(lines.size()); ++i)
	{
		if (selEnd >= lines[i].startChar && selEnd <= lines[i].endChar)
		{
			caretLineIdx = i;
			const bool softWrappedNext = (i + 1 < static_cast<int>(lines.size())) &&
				(lines[i + 1].startChar == lines[i].endChar) &&
				(selEnd == lines[i].endChar);
			if (!softWrappedNext)
				break;
		}
	}
	const FreeTextVisualLine& caretLine = lines[caretLineIdx];
	const int caretCharsInLine = max(0, min(caretLine.text.GetLength(), selEnd - caretLine.startChar));
	const int caretViewX = textLeftPx + (caretCharsInLine > 0 ? MeasureTextWithCharSpacingPx(
		pDC->GetSafeHdc(), hTextFont, caretLine.text, caretCharsInLine,
		m_state.fontSizePt, m_state.charSpacingPt, scale) : 0);
	const int caretViewY = textTopBasePx + static_cast<int>(std::round(caretLineIdx * lineStepPx));

	if (m_edit.GetSafeHwnd() && m_pParentDlg && m_pPdfView)
	{
		CRect pdfViewInDlg;
		m_pPdfView->GetWindowRect(&pdfViewInDlg);
		m_pParentDlg->ScreenToClient(&pdfViewInDlg);
		m_edit.SetWindowPos(nullptr,
			pdfViewInDlg.left + boxRect.left,
			pdfViewInDlg.top + boxRect.top,
			max(20, boxRect.Width()),
			max(20, boxRect.Height()),
			SWP_NOZORDER | SWP_NOACTIVATE);
		m_edit.SetCaretAnchorInEdit(
			CPoint(max(0, caretViewX - boxRect.left), max(0, caretViewY - boxRect.top)),
			glyphHeightPx);
	}

	if (m_state.caretVisible && m_edit.GetSafeHwnd() &&
		::GetFocus() == m_edit.GetSafeHwnd())
	{
		Gdiplus::SolidBrush caretBrush(Gdiplus::Color(245,
			GetRValue(drawTextColor), GetGValue(drawTextColor), GetBValue(drawTextColor)));
		graphics.FillRectangle(&caretBrush, caretViewX, caretViewY + 1,
			max(2, DpiScale(2, m_dpi)), max(10, glyphHeightPx - 2));
	}

	// 绘制顶部圆角悬浮工具栏
	ensureUiFonts();
	const int barH = DpiScale(38, m_dpi);
	const int barPadX = DpiScale(6, m_dpi);
	const int btnH = DpiScale(28, m_dpi);
	const int wColor = DpiScale(42, m_dpi);
	const int wIcon = DpiScale(32, m_dpi);
	const int innerGap = DpiScale(2, m_dpi);
	const int btnWidths[BTN_COUNT] = { wColor, wIcon, wIcon, wIcon, wIcon, wIcon, wIcon };
	const int divSpace = DpiScale(9, m_dpi);
	int barW = barPadX * 2;
	for (int w : btnWidths)
		barW += w;
	barW += divSpace * 2 + innerGap * 4;

	const int margin8 = DpiScale(8, m_dpi);
	const int margin6 = DpiScale(6, m_dpi);
	const int margin10 = DpiScale(10, m_dpi);
	int barX = handleRect.left;
	barX = max(clientRect.left + margin8, min(barX, clientRect.right - barW - margin8));
	int barY = boxRect.top - barH - margin10;
	bool toolbarPlacedBelow = false;
	if (barY < clientRect.top + margin8)
	{
		barY = boxRect.bottom + margin10;
		toolbarPlacedBelow = true;
	}
	barY = max(clientRect.top + margin6, min(barY, clientRect.bottom - barH - margin6));

	CRect barRect(barX, barY, barX + barW, barY + barH);
	m_state.toolbarViewRect = barRect;

	for (int s = 3; s >= 1; --s)
	{
		Gdiplus::RectF shRf(
			static_cast<Gdiplus::REAL>(barRect.left - s),
			static_cast<Gdiplus::REAL>(barRect.top - s + 2),
			static_cast<Gdiplus::REAL>(barRect.Width() + s * 2),
			static_cast<Gdiplus::REAL>(barRect.Height() + s * 2));
		fillRoundPath(shRf, DpiScaleF(6.0f, m_dpi) + s, Gdiplus::Color(darkUi ? 28 : 14, 15, 23, 42),
			Gdiplus::Color(0, 0, 0, 0), 0.0f);
	}
	fillRoundPath(
		Gdiplus::RectF(static_cast<Gdiplus::REAL>(barRect.left) + 0.5f,
			static_cast<Gdiplus::REAL>(barRect.top) + 0.5f,
			static_cast<Gdiplus::REAL>(barRect.Width() - 1),
			static_cast<Gdiplus::REAL>(barRect.Height() - 1)),
		DpiScaleF(6.0f, m_dpi),
		darkUi ? Gdiplus::Color(250, 42, 46, 52) : Gdiplus::Color(252, 255, 255, 255),
		darkUi ? Gdiplus::Color(255, 72, 79, 88) : Gdiplus::Color(255, 222, 227, 235),
		1.0f);

	const Gdiplus::Color divColor = darkUi ?
		Gdiplus::Color(255, 68, 74, 82) : Gdiplus::Color(255, 224, 228, 234);
	Gdiplus::Pen divPen(divColor, 1.0f);
	const int divInsetY = DpiScale(9, m_dpi);
	auto drawBarDivider = [&](int xPos)
	{
		graphics.DrawLine(&divPen, xPos, barY + divInsetY, xPos, barY + barH - divInsetY);
	};

	const int btnTop = barY + (barH - btnH) / 2;
	int curX = barX + barPadX;
	m_state.toolbarBtnRects[BTN_COLOR].SetRect(
		curX, btnTop, curX + btnWidths[0], btnTop + btnH);
	curX += btnWidths[0];
	drawBarDivider(curX + divSpace / 2);
	curX += divSpace;

	m_state.toolbarBtnRects[BTN_FONT_INC].SetRect(
		curX, btnTop, curX + btnWidths[1], btnTop + btnH);
	curX += btnWidths[1] + innerGap;
	m_state.toolbarBtnRects[BTN_FONT_DEC].SetRect(
		curX, btnTop, curX + btnWidths[2], btnTop + btnH);
	curX += btnWidths[2] + innerGap;
	m_state.toolbarBtnRects[BTN_CHAR_SPACE_INC].SetRect(
		curX, btnTop, curX + btnWidths[3], btnTop + btnH);
	curX += btnWidths[3] + innerGap;
	m_state.toolbarBtnRects[BTN_CHAR_SPACE_DEC].SetRect(
		curX, btnTop, curX + btnWidths[4], btnTop + btnH);
	curX += btnWidths[4];
	drawBarDivider(curX + divSpace / 2);
	curX += divSpace;

	m_state.toolbarBtnRects[BTN_DELETE].SetRect(
		curX, btnTop, curX + btnWidths[5], btnTop + btnH);
	curX += btnWidths[5] + innerGap;
	m_state.toolbarBtnRects[BTN_EXIT].SetRect(
		curX, btnTop, curX + btnWidths[6], btnTop + btnH);

	const float sF = static_cast<float>(m_dpi) / static_cast<float>(XGP_BASE_DPI);

	for (int i = 0; i < BTN_COUNT; ++i)
	{
		const CRect& rc = m_state.toolbarBtnRects[i];
		const bool disabled =
			(i == BTN_FONT_INC && m_state.fontSizePt >= 47.9f) ||
			(i == BTN_FONT_DEC && m_state.fontSizePt <= 8.1f) ||
			(i == BTN_CHAR_SPACE_INC && m_state.charSpacingPt >= 23.9f) ||
			(i == BTN_CHAR_SPACE_DEC && m_state.charSpacingPt <= 0.01f);
		const bool hovered = !disabled && (m_state.hoverToolbarBtn == i);
		const bool pressed = !disabled && (m_state.pressedToolbarBtn == i);
		const bool toggled = (i == BTN_COLOR && m_state.colorPopupOpen);

		if (hovered || pressed || toggled)
		{
			Gdiplus::Color btnBg;
			if (i == BTN_DELETE && (hovered || pressed))
			{
				btnBg = pressed ? Gdiplus::Color(255, 254, 215, 215) :
					Gdiplus::Color(255, 254, 232, 232);
			}
			else if (darkUi)
			{
				btnBg = pressed ? Gdiplus::Color(255, 70, 77, 88) : Gdiplus::Color(255, 58, 64, 73);
			}
			else
			{
				btnBg = pressed ? Gdiplus::Color(255, 218, 230, 247) : Gdiplus::Color(255, 236, 242, 251);
			}
			fillRoundPath(Gdiplus::RectF(
				static_cast<Gdiplus::REAL>(rc.left),
				static_cast<Gdiplus::REAL>(rc.top),
				static_cast<Gdiplus::REAL>(rc.Width()),
				static_cast<Gdiplus::REAL>(rc.Height())),
				4.5f * sF, btnBg, Gdiplus::Color(0, 0, 0, 0), 0.0f);
		}

		const COLORREF fgCol = disabled ?
			(darkUi ? RGB(105, 112, 122) : RGB(188, 195, 205)) :
			((i == BTN_DELETE && hovered) ? RGB(210, 38, 48) :
				(darkUi ? RGB(228, 233, 240) : RGB(52, 58, 68)));
		const Gdiplus::Color gdipFg(255, GetRValue(fgCol), GetGValue(fgCol), GetBValue(fgCol));
		Gdiplus::Pen iconPen(gdipFg, 1.35f * sF);
		iconPen.SetStartCap(Gdiplus::LineCapRound);
		iconPen.SetEndCap(Gdiplus::LineCapRound);
		iconPen.SetLineJoin(Gdiplus::LineJoinRound);

		const float cx = (rc.left + rc.right) * 0.5f;
		const float cy = (rc.top + rc.bottom) * 0.5f;

		if (i == BTN_COLOR)
		{
			pDC->SelectObject(&m_iconLetterFont);
			pDC->SetTextColor(fgCol);
			CRect aRect(rc.left + DpiScale(3, m_dpi), rc.top + DpiScale(1, m_dpi),
				rc.left + DpiScale(23, m_dpi), rc.bottom - DpiScale(6, m_dpi));
			pDC->DrawText(_T("A"), &aRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

			fillRoundPath(Gdiplus::RectF(
				static_cast<Gdiplus::REAL>(rc.left + DpiScale(6, m_dpi)),
				static_cast<Gdiplus::REAL>(rc.bottom - DpiScale(7, m_dpi)),
				14.0f * sF, 3.6f * sF),
				1.5f * sF,
				Gdiplus::Color(255, GetRValue(m_state.color),
					GetGValue(m_state.color), GetBValue(m_state.color)),
				Gdiplus::Color(0, 0, 0, 0), 0.0f);

			const float vx = static_cast<Gdiplus::REAL>(rc.right - DpiScale(11, m_dpi));
			const float vy = cy + 0.5f * sF;
			graphics.DrawLine(&iconPen, vx - 3.0f * sF, vy - 1.5f * sF, vx, vy + 1.8f * sF);
			graphics.DrawLine(&iconPen, vx, vy + 1.8f * sF, vx + 3.0f * sF, vy - 1.5f * sF);
		}
		else if (i == BTN_FONT_INC || i == BTN_FONT_DEC)
		{
			pDC->SelectObject(&m_iconLetterFont);
			pDC->SetTextColor(fgCol);
			CRect aRect(rc.left + DpiScale(2, m_dpi), rc.top + DpiScale(2, m_dpi),
				rc.right - DpiScale(7, m_dpi), rc.bottom - DpiScale(1, m_dpi));
			pDC->DrawText(_T("A"), &aRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

			const float ax = static_cast<Gdiplus::REAL>(rc.right - DpiScale(8, m_dpi));
			const float ay = static_cast<Gdiplus::REAL>(rc.top + DpiScale(9, m_dpi));
			if (i == BTN_FONT_INC)
			{
				graphics.DrawLine(&iconPen, ax - 2.6f * sF, ay + 1.4f * sF, ax, ay - 1.5f * sF);
				graphics.DrawLine(&iconPen, ax, ay - 1.5f * sF, ax + 2.6f * sF, ay + 1.4f * sF);
			}
			else
			{
				graphics.DrawLine(&iconPen, ax - 2.6f * sF, ay - 1.4f * sF, ax, ay + 1.5f * sF);
				graphics.DrawLine(&iconPen, ax, ay + 1.5f * sF, ax + 2.6f * sF, ay - 1.4f * sF);
			}
		}
		else if (i == BTN_CHAR_SPACE_INC || i == BTN_CHAR_SPACE_DEC)
		{
			pDC->SelectObject(&m_avSmallFont);
			pDC->SetTextColor(fgCol);
			CRect avRect(rc.left, rc.top + DpiScale(2, m_dpi), rc.right, rc.bottom - DpiScale(8, m_dpi));
			pDC->DrawText(_T("AV"), &avRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

			Gdiplus::Pen arrowPen(gdipFg, 1.15f * sF);
			arrowPen.SetStartCap(Gdiplus::LineCapRound);
			arrowPen.SetEndCap(Gdiplus::LineCapRound);
			const float ay = static_cast<Gdiplus::REAL>(rc.bottom - DpiScale(6, m_dpi));
			if (i == BTN_CHAR_SPACE_INC)
			{
				graphics.DrawLine(&arrowPen, cx - 6.8f * sF, ay, cx + 6.8f * sF, ay);
				graphics.DrawLine(&arrowPen, cx - 4.4f * sF, ay - 2.0f * sF, cx - 6.8f * sF, ay);
				graphics.DrawLine(&arrowPen, cx - 4.4f * sF, ay + 2.0f * sF, cx - 6.8f * sF, ay);
				graphics.DrawLine(&arrowPen, cx + 4.4f * sF, ay - 2.0f * sF, cx + 6.8f * sF, ay);
				graphics.DrawLine(&arrowPen, cx + 4.4f * sF, ay + 2.0f * sF, cx + 6.8f * sF, ay);
			}
			else
			{
				graphics.DrawLine(&arrowPen, cx - 7.5f * sF, ay, cx - 1.5f * sF, ay);
				graphics.DrawLine(&arrowPen, cx - 3.6f * sF, ay - 1.9f * sF, cx - 1.5f * sF, ay);
				graphics.DrawLine(&arrowPen, cx - 3.6f * sF, ay + 1.9f * sF, cx - 1.5f * sF, ay);

				graphics.DrawLine(&arrowPen, cx + 7.5f * sF, ay, cx + 1.5f * sF, ay);
				graphics.DrawLine(&arrowPen, cx + 3.6f * sF, ay - 1.9f * sF, cx + 1.5f * sF, ay);
				graphics.DrawLine(&arrowPen, cx + 3.6f * sF, ay + 1.9f * sF, cx + 1.5f * sF, ay);
			}
		}
		else if (i == BTN_DELETE)
		{
			graphics.DrawLine(&iconPen, cx - 6.5f * sF, cy - 4.5f * sF, cx + 6.5f * sF, cy - 4.5f * sF);
			graphics.DrawLine(&iconPen, cx - 2.5f * sF, cy - 6.5f * sF, cx + 2.5f * sF, cy - 6.5f * sF);
			graphics.DrawLine(&iconPen, cx - 2.5f * sF, cy - 6.5f * sF, cx - 2.5f * sF, cy - 4.5f * sF);
			graphics.DrawLine(&iconPen, cx + 2.5f * sF, cy - 6.5f * sF, cx + 2.5f * sF, cy - 4.5f * sF);

			graphics.DrawLine(&iconPen, cx - 4.8f * sF, cy - 4.5f * sF, cx - 4.0f * sF, cy + 6.5f * sF);
			graphics.DrawLine(&iconPen, cx + 4.8f * sF, cy - 4.5f * sF, cx + 4.0f * sF, cy + 6.5f * sF);
			graphics.DrawLine(&iconPen, cx - 4.0f * sF, cy + 6.5f * sF, cx + 4.0f * sF, cy + 6.5f * sF);

			graphics.DrawLine(&iconPen, cx - 1.6f * sF, cy - 1.8f * sF, cx - 1.4f * sF, cy + 3.8f * sF);
			graphics.DrawLine(&iconPen, cx + 1.6f * sF, cy - 1.8f * sF, cx + 1.4f * sF, cy + 3.8f * sF);
		}
		else if (i == BTN_EXIT)
		{
			graphics.DrawLine(&iconPen, cx - 4.5f * sF, cy - 4.5f * sF, cx + 4.5f * sF, cy + 4.5f * sF);
			graphics.DrawLine(&iconPen, cx + 4.5f * sF, cy - 4.5f * sF, cx - 4.5f * sF, cy + 4.5f * sF);
		}
	}

	if (m_state.colorPopupOpen)
	{
		const int swSize = DpiScale(20, m_dpi);
		const int swGap = DpiScale(6, m_dpi);
		const int palPad = DpiScale(8, m_dpi);
		const int palW = palPad * 2 + SWATCH_COUNT * swSize + (SWATCH_COUNT - 1) * swGap;
		const int palH = DpiScale(36, m_dpi);
		int palX = max(clientRect.left + margin8, min(barRect.left, clientRect.right - palW - margin8));
		int palY = toolbarPlacedBelow ? (barRect.bottom + margin6) : (barRect.top - palH - margin6);
		if (palY < clientRect.top + margin6)
			palY = barRect.bottom + margin6;
		if (palY + palH > clientRect.bottom - margin6)
			palY = max(clientRect.top + margin6, barRect.top - palH - margin6);

		CRect palRect(palX, palY, palX + palW, palY + palH);
		m_state.colorPopupViewRect = palRect;

		fillRoundPath(
			Gdiplus::RectF(static_cast<Gdiplus::REAL>(palRect.left - 1),
				static_cast<Gdiplus::REAL>(palRect.top + 1),
				static_cast<Gdiplus::REAL>(palRect.Width() + 2),
				static_cast<Gdiplus::REAL>(palRect.Height() + 2)),
			7.0f * sF, Gdiplus::Color(24, 15, 23, 42), Gdiplus::Color(0, 0, 0, 0), 0.0f);
		fillRoundPath(
			Gdiplus::RectF(static_cast<Gdiplus::REAL>(palRect.left) + 0.5f,
				static_cast<Gdiplus::REAL>(palRect.top) + 0.5f,
				static_cast<Gdiplus::REAL>(palRect.Width() - 1),
				static_cast<Gdiplus::REAL>(palRect.Height() - 1)),
			6.0f * sF,
			darkUi ? Gdiplus::Color(252, 42, 46, 52) : Gdiplus::Color(254, 255, 255, 255),
			darkUi ? Gdiplus::Color(255, 72, 79, 88) : Gdiplus::Color(255, 220, 226, 235),
			1.0f);

		const int swTop = palY + (palH - swSize) / 2;
		for (int i = 0; i < SWATCH_COUNT; ++i)
		{
			const int swLeft = palX + palPad + i * (swSize + swGap);
			CRect swRect(swLeft, swTop, swLeft + swSize, swTop + swSize);
			m_state.colorSwatchRects[i] = swRect;

			const COLORREF c = kAnnotPalette[i];
			Gdiplus::SolidBrush swBrush(Gdiplus::Color(255, GetRValue(c), GetGValue(c), GetBValue(c)));
			Gdiplus::RectF swRf(
				static_cast<Gdiplus::REAL>(swRect.left) + 1.0f,
				static_cast<Gdiplus::REAL>(swRect.top) + 1.0f,
				static_cast<Gdiplus::REAL>(swSize - 2),
				static_cast<Gdiplus::REAL>(swSize - 2));
			graphics.FillEllipse(&swBrush, swRf);

			if (m_state.color == c)
			{
				Gdiplus::Pen selRingPen(edgeBlue, 1.8f * sF);
				const float ringExpand = 2.2f * sF;
				Gdiplus::RectF ringRf(swRf.X - ringExpand, swRf.Y - ringExpand,
					swRf.Width + ringExpand * 2.0f, swRf.Height + ringExpand * 2.0f);
				graphics.DrawEllipse(&selRingPen, ringRf);

				Gdiplus::Pen checkPen(Gdiplus::Color(255, 255, 255, 255), 1.6f * sF);
				checkPen.SetStartCap(Gdiplus::LineCapRound);
				checkPen.SetEndCap(Gdiplus::LineCapRound);
				const float scx = (swRect.left + swRect.right) * 0.5f;
				const float scy = (swRect.top + swRect.bottom) * 0.5f;
				graphics.DrawLine(&checkPen, scx - 3.5f * sF, scy, scx - 1.0f * sF, scy + 2.5f * sF);
				graphics.DrawLine(&checkPen, scx - 1.0f * sF, scy + 2.5f * sF, scx + 4.0f * sF, scy - 2.8f * sF);
			}
			else if (m_state.hoverColorSwatch == i)
			{
				Gdiplus::Pen hovPen(Gdiplus::Color(180, 0, 120, 212), 1.4f * sF);
				const float ringExpand = 1.6f * sF;
				Gdiplus::RectF ringRf(swRf.X - ringExpand, swRf.Y - ringExpand,
					swRf.Width + ringExpand * 2.0f, swRf.Height + ringExpand * 2.0f);
				graphics.DrawEllipse(&hovPen, ringRf);
			}
		}
	}
	else if (m_state.hoverToolbarBtn >= 0 && m_state.hoverToolbarBtn < BTN_COUNT)
	{
		CString tipText;
		switch (m_state.hoverToolbarBtn)
		{
		case BTN_COLOR:
			tipText = _T("字体颜色");
			break;
		case BTN_FONT_INC:
			tipText.Format(_T("增大字号 (%.0f pt)"), m_state.fontSizePt);
			break;
		case BTN_FONT_DEC:
			tipText.Format(_T("减小字号 (%.0f pt)"), m_state.fontSizePt);
			break;
		case BTN_CHAR_SPACE_INC:
			tipText.Format(_T("增大文字间距 (+%.1f pt)"), m_state.charSpacingPt);
			break;
		case BTN_CHAR_SPACE_DEC:
			tipText.Format(_T("减小文字间距 (+%.1f pt)"), m_state.charSpacingPt);
			break;
		case BTN_DELETE:
			tipText = _T("删除批注");
			break;
		case BTN_EXIT:
			tipText = _T("退出编辑 (Esc)");
			break;
		default:
			break;
		}
		if (!tipText.IsEmpty())
		{
			pDC->SelectObject(&m_tipFont);
			const CSize tipExt = pDC->GetTextExtent(tipText);
			const int tipW = tipExt.cx + DpiScale(16, m_dpi);
			const int tipH = DpiScale(22, m_dpi);
			const CRect& btnRc = m_state.toolbarBtnRects[m_state.hoverToolbarBtn];
			int tipX = max(clientRect.left + margin6,
				min((btnRc.left + btnRc.right - tipW) / 2, clientRect.right - tipW - margin6));
			int tipY = (barRect.top >= tipH + margin8) ?
				(barRect.top - tipH - DpiScale(5, m_dpi)) :
				(barRect.bottom + DpiScale(5, m_dpi));
			CRect tipRect(tipX, tipY, tipX + tipW, tipY + tipH);
			fillRoundPath(Gdiplus::RectF(
				static_cast<Gdiplus::REAL>(tipRect.left),
				static_cast<Gdiplus::REAL>(tipRect.top),
				static_cast<Gdiplus::REAL>(tipRect.Width()),
				static_cast<Gdiplus::REAL>(tipRect.Height())),
				4.5f * sF, Gdiplus::Color(225, 30, 35, 42), Gdiplus::Color(0, 0, 0, 0), 0.0f);
			pDC->SetTextColor(RGB(246, 248, 252));
			pDC->DrawText(tipText, &tipRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		}
	}

	pDC->SelectObject(pOldFont);
}
