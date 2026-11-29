#include "pch.h"
#include <commctrl.h>
#include "ModernTabCtrl.h"
#include "PDFDocument.h"

IMPLEMENT_DYNAMIC(CModernTabCtrl, CTabCtrl)

BEGIN_MESSAGE_MAP(CModernTabCtrl, CTabCtrl)
	ON_WM_PAINT()
	ON_WM_MOUSEMOVE()
	ON_WM_MOUSEWHEEL()
	ON_WM_MOUSELEAVE()
	ON_WM_LBUTTONDOWN()
	ON_WM_LBUTTONUP()
	ON_WM_LBUTTONDBLCLK()
	ON_WM_MBUTTONDOWN()
	ON_WM_MBUTTONUP()
	ON_WM_RBUTTONDOWN()
	ON_WM_RBUTTONUP()
	ON_WM_CAPTURECHANGED()
	ON_WM_CANCELMODE()
	ON_WM_ERASEBKGND()
	ON_WM_DESTROY()
	ON_MESSAGE(TCM_SETCURSEL, &CModernTabCtrl::OnSetCurSelMsg)
END_MESSAGE_MAP()

CModernTabCtrl::CModernTabCtrl()
	: m_dpi(XGP_BASE_DPI)
	, m_hoverIndex(-1)
	, m_closeHoverIndex(-1)
	, m_bCloseButtonEnabled(TRUE)
	, m_bTracking(FALSE)
	, m_tabDragArmed(FALSE)
	, m_tabDragging(FALSE)
	, m_tabReordering(FALSE)
	, m_tabPressedIndex(-1)
	, m_middlePressedIndex(-1)
	, m_tabPressClientPt(0, 0)
	, m_dragGrabOffsetX(0)
	, m_dragCursorClientX(0)
	, m_tabDragStartScreen(0, 0)
	, m_tabDragStartWindow(0, 0, 0, 0)
	, m_scrollOffset(0)
	, m_lastEnsuredSel(-1)
	, m_wheelRemainder(0)
	, m_tabHeight(46)
	, m_normalColor(RGB(240, 240, 240))
	, m_hoverColor(RGB(230, 230, 230))
	, m_selectedColor(RGB(255, 255, 255))
{
	rebuildFonts();
}

CModernTabCtrl::~CModernTabCtrl()
{
	releaseFonts();
}

void CModernTabCtrl::releaseFonts()
{
	if (m_font.GetSafeHandle())
		m_font.DeleteObject();
	if (m_selectedFont.GetSafeHandle())
		m_selectedFont.DeleteObject();
	if (m_compactFont.GetSafeHandle())
		m_compactFont.DeleteObject();
	if (m_badgeFont.GetSafeHandle())
		m_badgeFont.DeleteObject();
}

void CModernTabCtrl::rebuildFonts()
{
	releaseFonts();
	VERIFY(m_font.CreateFont(
		-scalePx(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, 0,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑")));
	VERIFY(m_selectedFont.CreateFont(
		-scalePx(15), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, 0,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑")));
	VERIFY(m_compactFont.CreateFont(
		-scalePx(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, 0,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑")));
	VERIFY(m_badgeFont.CreateFont(
		-scalePx(13), 0, 0, 0, FW_BOLD, FALSE, FALSE, 0,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("Segoe UI")));
}

void CModernTabCtrl::OnDpiChanged(UINT dpi)
{
	const UINT nextDpi = dpi > 0 ? dpi : XGP_BASE_DPI;
	if (m_dpi == nextDpi)
		return;
	const UINT prevDpi = m_dpi;
	m_dpi = nextDpi;
	if (prevDpi > 0 && m_scrollOffset > 0)
		m_scrollOffset = ::MulDiv(m_scrollOffset, static_cast<int>(m_dpi), static_cast<int>(prevDpi));
	rebuildFonts();
	if (m_toolTip.GetSafeHwnd())
		m_toolTip.SetMaxTipWidth(scalePx(640));
	ClampScrollOffset();
	if (GetSafeHwnd())
		Invalidate(FALSE);
}

void CModernTabCtrl::OnDestroy()
{
	releaseFonts();
	CTabCtrl::OnDestroy();
}

void CModernTabCtrl::EnableCloseButton(BOOL bEnable)
{
	m_bCloseButtonEnabled = bEnable;
	if (GetSafeHwnd())
		Invalidate(FALSE);
}

void CModernTabCtrl::SetTabHeight(int height)
{
	m_tabHeight = height;
	if (GetSafeHwnd())
	{
		CWnd* pParent = GetParent();
		if (pParent)
		{
			CRect rect;
			GetWindowRect(&rect);
			pParent->ScreenToClient(&rect);
			rect.bottom = rect.top + m_tabHeight;
			MoveWindow(&rect);
		}
		Invalidate(FALSE);
	}
}

void CModernTabCtrl::SetColors(COLORREF normal, COLORREF hover, COLORREF selected)
{
	m_normalColor = normal;
	m_hoverColor = hover;
	m_selectedColor = selected;
	if (GetSafeHwnd())
		Invalidate(FALSE);
}

void CModernTabCtrl::HideOverflowButtons()
{
	if (!GetSafeHwnd())
		return;

	HWND hButtons = ::FindWindowEx(GetSafeHwnd(), nullptr, UPDOWN_CLASS, nullptr);
	if (hButtons && ::IsWindowVisible(hButtons))
		::ShowWindow(hButtons, SW_HIDE);
}

LRESULT CModernTabCtrl::OnSetCurSelMsg(WPARAM wParam, LPARAM lParam)
{
	const LRESULT prevSel = DefWindowProc(TCM_SETCURSEL, wParam, lParam);
	const int curSel = static_cast<int>(DefWindowProc(TCM_GETCURSEL, 0, 0));
	m_lastEnsuredSel = curSel;
	EnsureTabVisible(curSel);
	HideOverflowButtons();
	Invalidate(FALSE);
	return prevSel;
}

BOOL CModernTabCtrl::OnEraseBkgnd(CDC*)
{
	return TRUE;
}

void CModernTabCtrl::OnPaint()
{
	HideOverflowButtons();
	CPaintDC dcPaint(this);

	CRect clientRect;
	GetClientRect(&clientRect);
	if (clientRect.Width() <= 0 || clientRect.Height() <= 0)
		return;

	if (!m_font.GetSafeHandle())
		rebuildFonts();

	CDC memDC;
	if (!memDC.CreateCompatibleDC(&dcPaint))
		return;

	CBitmap memBitmap;
	if (!memBitmap.CreateCompatibleBitmap(&dcPaint, clientRect.Width(), clientRect.Height()))
	{
		memDC.DeleteDC();
		return;
	}

	CBitmap* pOldBitmap = memDC.SelectObject(&memBitmap);
	if (!pOldBitmap)
	{
		memBitmap.DeleteObject();
		memDC.DeleteDC();
		return;
	}

	memDC.FillSolidRect(clientRect, m_normalColor);

	int tabCount = GetItemCount();
	int curSel = GetCurSel();
	if (!m_tabReordering && curSel != m_lastEnsuredSel)
	{
		m_lastEnsuredSel = curSel;
		EnsureTabVisible(curSel);
	}
	else
	{
		ClampScrollOffset();
	}

	const int viewportWidth = GetTabsViewportWidth(clientRect.Width());
	const int savedDC = memDC.SaveDC();
	memDC.IntersectClipRect(0, 0, viewportWidth, clientRect.Height());

	for (int i = 0; i < tabCount; i++)
	{
		if (i != curSel)
		{
			CRect tabRect = GetTabRect(i);
			if (tabRect.right <= 0 || tabRect.left >= viewportWidth)
				continue;
			BOOL isHovered = (!m_tabReordering && i == m_hoverIndex);
			DrawTab(&memDC, i, tabRect, FALSE, isHovered);
		}
	}

	if (curSel >= 0 && curSel < tabCount)
	{
		CRect tabRect = GetTabRect(curSel);
		if (m_tabReordering && curSel == m_tabPressedIndex && tabCount > 1)
		{
			const int tabWidth = tabRect.Width();
			const int stripRight = min(viewportWidth, tabCount * tabWidth);
			const int maxLeft = max(0, stripRight - tabWidth);
			const int visualLeft = max(0, min(m_dragCursorClientX - m_dragGrabOffsetX, maxLeft));
			tabRect.left = visualLeft;
			tabRect.right = visualLeft + tabWidth;
		}
		if (tabRect.right > 0 && tabRect.left < viewportWidth)
			DrawTab(&memDC, curSel, tabRect, TRUE, FALSE);
	}

	if (savedDC != 0)
		memDC.RestoreDC(savedDC);

	dcPaint.BitBlt(0, 0, clientRect.Width(), clientRect.Height(), &memDC, 0, 0, SRCCOPY);

	memDC.SelectObject(pOldBitmap);
	memBitmap.DeleteObject();
	memDC.DeleteDC();
}

void CModernTabCtrl::DrawTab(CDC* pDC, int index, CRect rect, BOOL isSelected, BOOL isHovered)
{
	const CRect rawTabRect = rect;
	const bool dark = GetRValue(m_normalColor) < 100;
	COLORREF bgColor;
	if (isSelected)
		bgColor = m_selectedColor;
	else if (isHovered)
		bgColor = m_hoverColor;
	else
		bgColor = dark ? RGB(51, 55, 61) : RGB(244, 248, 254);

	CPen pen;
	pen.CreatePen(PS_SOLID, 1, isSelected ?
		(dark ? RGB(73, 79, 85) : RGB(216, 228, 250)) :
		(dark ? RGB(78, 83, 91) : RGB(200, 215, 236)));
	CPen* pOldPen = pDC->SelectObject(&pen);

	CBrush brush;
	brush.CreateSolidBrush(bgColor);
	CBrush* pOldBrush = pDC->SelectObject(&brush);

	const int gap = scalePx(3);
	rect.DeflateRect(gap, gap, gap, 0);

	const int roundCorner = scalePx(9);
	pDC->RoundRect(rect, CPoint(roundCorner, roundCorner));

	pDC->SelectObject(pOldBrush);
	pDC->SelectObject(pOldPen);

	if (isSelected)
	{
		const int underlineH = max(2, scalePx(3));
		pDC->FillSolidRect(rect.left + gap, rect.bottom - underlineH, rect.Width() - gap * 2, underlineH,
			dark ? RGB(94, 158, 249) : RGB(26, 119, 244));
	}

	TCHAR szText[256] = { 0 };
	TCITEM tci = {};
	tci.mask = TCIF_TEXT;
	tci.pszText = szText;
	tci.cchTextMax = _countof(szText);
	if (!GetItem(index, &tci))
		szText[0] = _T('\0');

	const bool compact = rawTabRect.Width() < scalePx(145);
	const BOOL showCloseBtn = IsCloseButtonVisible(index);
	const CRect closeRect = GetCloseButtonRectForTabRect(rawTabRect);

	const int iconSize = scalePx(compact ? 18 : 20);
	const int iconLeft = rect.left + scalePx(compact ? 7 : 10);
	CRect iconRect(iconLeft, rect.top + (rect.Height() - iconSize) / 2,
		iconLeft + iconSize, rect.top + (rect.Height() + iconSize) / 2);
	{
		Gdiplus::Graphics graphics(pDC->GetSafeHdc());
		graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
		const Gdiplus::REAL r = DpiScaleF(4.0f, m_dpi);
		const Gdiplus::REAL d = r * 2.0f;
		Gdiplus::RectF badgeRf(
			static_cast<Gdiplus::REAL>(iconRect.left),
			static_cast<Gdiplus::REAL>(iconRect.top),
			static_cast<Gdiplus::REAL>(iconRect.Width()),
			static_cast<Gdiplus::REAL>(iconRect.Height()));
		Gdiplus::GraphicsPath badgePath;
		badgePath.AddArc(badgeRf.X, badgeRf.Y, d, d, 180.0f, 90.0f);
		badgePath.AddArc(badgeRf.GetRight() - d, badgeRf.Y, d, d, 270.0f, 90.0f);
		badgePath.AddArc(badgeRf.GetRight() - d, badgeRf.GetBottom() - d, d, d, 0.0f, 90.0f);
		badgePath.AddArc(badgeRf.X, badgeRf.GetBottom() - d, d, d, 90.0f, 90.0f);
		badgePath.CloseFigure();
		Gdiplus::SolidBrush badgeBrush(Gdiplus::Color(255, 29, 124, 243));
		graphics.FillPath(&badgeBrush, &badgePath);
	}
	CFont* pOldFont = pDC->SelectObject(&m_badgeFont);
	pDC->SetBkMode(TRANSPARENT);
	pDC->SetTextColor(RGB(255, 255, 255));
	pDC->DrawText(_T("P"), iconRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

	CRect textRect = rect;
	textRect.left = iconRect.right + scalePx(compact ? 6 : 8);
	if (showCloseBtn)
		textRect.right = closeRect.left - scalePx(4);
	else
		textRect.right = rect.right - scalePx(8);

	pDC->SelectObject(compact ? &m_compactFont : (isSelected ? &m_selectedFont : &m_font));
	pDC->SetTextColor(dark ? RGB(226, 231, 235) :
		(isSelected ? RGB(24, 32, 44) : RGB(45, 55, 68)));
	pDC->SetBkMode(TRANSPARENT);

	CString displayText = szText;
	pDC->DrawText(displayText, textRect,
		DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
	pDC->SelectObject(pOldFont);

	if (showCloseBtn)
	{
		BOOL isCloseHovered = (!m_tabReordering && index == m_closeHoverIndex);
		DrawCloseButton(pDC, closeRect, isCloseHovered);
	}
}

void CModernTabCtrl::DrawCloseButton(CDC* pDC, CRect rect, BOOL isHovered)
{
	if (isHovered)
	{
		Gdiplus::Graphics graphics(pDC->GetSafeHdc());
		graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
		const Gdiplus::REAL r = DpiScaleF(4.0f, m_dpi);
		const Gdiplus::REAL d = r * 2.0f;
		Gdiplus::RectF rf(
			static_cast<Gdiplus::REAL>(rect.left),
			static_cast<Gdiplus::REAL>(rect.top),
			static_cast<Gdiplus::REAL>(rect.Width()),
			static_cast<Gdiplus::REAL>(rect.Height()));
		Gdiplus::GraphicsPath path;
		path.AddArc(rf.X, rf.Y, d, d, 180.0f, 90.0f);
		path.AddArc(rf.GetRight() - d, rf.Y, d, d, 270.0f, 90.0f);
		path.AddArc(rf.GetRight() - d, rf.GetBottom() - d, d, d, 0.0f, 90.0f);
		path.AddArc(rf.X, rf.GetBottom() - d, d, d, 90.0f, 90.0f);
		path.CloseFigure();
		Gdiplus::SolidBrush brush(Gdiplus::Color(255, 232, 17, 35));
		graphics.FillPath(&brush, &path);
	}

	Gdiplus::Graphics graphics(pDC->GetSafeHdc());
	graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
	const COLORREF lineColor = isHovered ? RGB(255, 255, 255) :
		(GetRValue(m_normalColor) < 100 ? RGB(190, 198, 205) : RGB(96, 106, 118));
	Gdiplus::Pen pen(Gdiplus::Color(255,
		GetRValue(lineColor), GetGValue(lineColor), GetBValue(lineColor)), DpiScaleF(1.6f, m_dpi));
	const Gdiplus::REAL margin = DpiScaleF(rect.Width() <= scalePx(16) ? 4.5f : 5.0f, m_dpi);
	graphics.DrawLine(&pen,
		static_cast<Gdiplus::REAL>(rect.left) + margin,
		static_cast<Gdiplus::REAL>(rect.top) + margin,
		static_cast<Gdiplus::REAL>(rect.right) - margin,
		static_cast<Gdiplus::REAL>(rect.bottom) - margin);
	graphics.DrawLine(&pen,
		static_cast<Gdiplus::REAL>(rect.right) - margin,
		static_cast<Gdiplus::REAL>(rect.top) + margin,
		static_cast<Gdiplus::REAL>(rect.left) + margin,
		static_cast<Gdiplus::REAL>(rect.bottom) - margin);
}

CRect CModernTabCtrl::GetCloseButtonRectForTabRect(const CRect& tabRect) const
{
	const bool compact = tabRect.Width() < scalePx(145);
	const int btnSize = scalePx(compact ? 16 : 18);
	const int topGap = scalePx(3);
	const int contentTop = tabRect.top + topGap;
	const int contentHeight = max(btnSize, tabRect.Height() - topGap);
	const int top = contentTop + (contentHeight - btnSize) / 2;
	const int rightMargin = scalePx(compact ? 7 : 9);
	return CRect(tabRect.right - rightMargin - btnSize, top,
		tabRect.right - rightMargin, top + btnSize);
}

CRect CModernTabCtrl::GetCloseButtonRect(int index)
{
	return GetCloseButtonRectForTabRect(GetTabRect(index));
}

BOOL CModernTabCtrl::IsCloseButtonVisible(int index)
{
	return m_bCloseButtonEnabled && (index == GetCurSel() || index == m_hoverIndex);
}

int CModernTabCtrl::GetTabsViewportWidth(int clientWidth) const
{
	const int reserve = scalePx(BLANK_DRAG_RESERVE);
	const int minTabW = scalePx(MIN_TAB_WIDTH);
	if (clientWidth <= reserve + minTabW)
		return max(1, clientWidth);
	return clientWidth - reserve;
}

int CModernTabCtrl::CalculateTabWidth(int availableWidth, int tabCount) const
{
	const int minTabW = scalePx(MIN_TAB_WIDTH);
	const int maxTabW = scalePx(MAX_TAB_WIDTH);
	if (tabCount <= 0)
		return maxTabW;
	const int usableWidth = GetTabsViewportWidth(availableWidth);
	int tabWidth = usableWidth / tabCount;
	if (tabWidth > maxTabW)
		tabWidth = maxTabW;
	if (tabWidth < minTabW)
		tabWidth = minTabW;
	return tabWidth;
}

int CModernTabCtrl::GetMaxScrollOffset() const
{
	int tabCount = GetItemCount();
	if (tabCount <= 0 || !GetSafeHwnd())
		return 0;

	CRect clientRect;
	GetClientRect(&clientRect);
	int availableWidth = clientRect.Width();
	if (availableWidth <= 0)
		return 0;

	const int viewportWidth = GetTabsViewportWidth(availableWidth);
	const int tabWidth = CalculateTabWidth(availableWidth, tabCount);
	const int totalWidth = tabCount * tabWidth;
	return max(0, totalWidth - viewportWidth);
}

void CModernTabCtrl::ClampScrollOffset()
{
	const int maxOffset = GetMaxScrollOffset();
	if (m_scrollOffset < 0)
		m_scrollOffset = 0;
	else if (m_scrollOffset > maxOffset)
		m_scrollOffset = maxOffset;
}

void CModernTabCtrl::EnsureTabVisible(int index)
{
	int tabCount = GetItemCount();
	if (tabCount <= 0 || index < 0 || index >= tabCount || !GetSafeHwnd())
	{
		ClampScrollOffset();
		return;
	}

	CRect clientRect;
	GetClientRect(&clientRect);
	int availableWidth = clientRect.Width();
	if (availableWidth <= 0)
		return;

	const int viewportWidth = GetTabsViewportWidth(availableWidth);
	const int tabWidth = CalculateTabWidth(availableWidth, tabCount);
	const int tabLeft = index * tabWidth;
	const int tabRight = tabLeft + tabWidth;
	if (tabLeft < m_scrollOffset)
		m_scrollOffset = tabLeft;
	else if (tabRight > m_scrollOffset + viewportWidth)
		m_scrollOffset = tabRight - viewportWidth;

	ClampScrollOffset();
}

void CModernTabCtrl::ResetDragState()
{
	m_tabDragArmed = FALSE;
	m_tabDragging = FALSE;
	m_tabReordering = FALSE;
	m_tabPressedIndex = -1;
	m_middlePressedIndex = -1;
	m_dragGrabOffsetX = 0;
	m_dragCursorClientX = 0;
}

BOOL CModernTabCtrl::PreTranslateMessage(MSG* pMsg)
{
	if (m_toolTip.GetSafeHwnd())
		m_toolTip.RelayEvent(pMsg);
	return CTabCtrl::PreTranslateMessage(pMsg);
}

CString CModernTabCtrl::GetTabToolTipText(int index) const
{
	if (index < 0 || index >= GetItemCount())
		return CString();

	TCHAR szText[256] = { 0 };
	TCITEM tci = {};
	tci.mask = TCIF_PARAM | TCIF_TEXT;
	tci.pszText = szText;
	tci.cchTextMax = _countof(szText);
	if (!GetItem(index, &tci))
		return CString();

	if (tci.lParam != 0)
	{
		const CPDFDocument* pDoc = reinterpret_cast<const CPDFDocument*>(tci.lParam);
		if (pDoc && !pDoc->GetFilePath().IsEmpty())
			return pDoc->GetFilePath();
	}
	return CString(szText);
}

void CModernTabCtrl::UpdateHoverToolTip()
{
	if (!GetSafeHwnd())
		return;

	if (m_hoverIndex < 0)
	{
		if (m_toolTip.GetSafeHwnd())
		{
			m_toolTip.Pop();
			m_toolTip.Activate(FALSE);
		}
		m_lastToolTipText.Empty();
		return;
	}

	CString tipText = (m_closeHoverIndex >= 0) ?
		CString(_T("关闭标签页 (Ctrl+W / 鼠标中键)")) :
		GetTabToolTipText(m_hoverIndex);
	if (tipText.IsEmpty())
		return;

	if (!m_toolTip.GetSafeHwnd())
	{
		if (!m_toolTip.Create(this, TTS_ALWAYSTIP | TTS_NOPREFIX))
			return;
		m_toolTip.SetMaxTipWidth(scalePx(640));
		m_toolTip.AddTool(this, tipText);
	}

	if (tipText != m_lastToolTipText)
	{
		m_lastToolTipText = tipText;
		m_toolTip.UpdateTipText(tipText, this);
	}
	m_toolTip.Activate(TRUE);
}

CRect CModernTabCtrl::GetTabRect(int index)
{
	int tabCount = GetItemCount();
	if (tabCount <= 0)
	{
		CRect rect(0, 0, 0, 0);
		GetItemRect(index, &rect);
		return rect;
	}

	CRect clientRect;
	GetClientRect(&clientRect);
	const int tabWidth = CalculateTabWidth(clientRect.Width(), tabCount);

	CRect rect;
	rect.left = index * tabWidth - m_scrollOffset;
	rect.right = rect.left + tabWidth;
	rect.top = 0;
	rect.bottom = m_tabHeight;

	return rect;
}

int CModernTabCtrl::HitTestTab(CPoint point)
{
	CRect clientRect;
	GetClientRect(&clientRect);
	if (!clientRect.PtInRect(point))
		return -1;
	if (point.x >= GetTabsViewportWidth(clientRect.Width()))
		return -1;

	int tabCount = GetItemCount();
	for (int i = 0; i < tabCount; i++)
	{
		CRect tabRect = GetTabRect(i);
		if (tabRect.PtInRect(point))
			return i;
	}
	return -1;
}

int CModernTabCtrl::HitTestTabScreen(CPoint screenPoint)
{
	if (!GetSafeHwnd())
		return -1;
	CPoint clientPt = screenPoint;
	ScreenToClient(&clientPt);
	return HitTestTab(clientPt);
}

void CModernTabCtrl::OnMouseMove(UINT nFlags, CPoint point)
{
	if (m_tabDragArmed)
	{
		CWnd* pParent = GetParent();
		if (!(nFlags & MK_LBUTTON) || !pParent)
		{
			const BOOL needRepaint = m_tabReordering;
			ResetDragState();
			if (::GetCapture() == GetSafeHwnd())
				::ReleaseCapture();
			if (needRepaint)
				Invalidate(FALSE);
		}
		else if (m_tabPressedIndex >= 0)
		{
			const int tabCount = GetItemCount();
			if (tabCount > 1)
			{
				const int dxClient = point.x - m_tabPressClientPt.x;
				if (m_tabReordering || abs(dxClient) >= scalePx(6))
				{
					if (!m_tabReordering)
					{
						m_tabReordering = TRUE;
						m_hoverIndex = -1;
						m_closeHoverIndex = -1;
						if (m_toolTip.GetSafeHwnd())
						{
							m_toolTip.Pop();
							m_toolTip.Activate(FALSE);
						}
						if (GetCurSel() != m_tabPressedIndex)
						{
							SetCurSel(m_tabPressedIndex);
							m_lastEnsuredSel = m_tabPressedIndex;
							EnsureTabVisible(m_tabPressedIndex);
							NMHDR notification = {};
							notification.hwndFrom = GetSafeHwnd();
							notification.idFrom = GetDlgCtrlID();
							notification.code = TCN_SELCHANGE;
							pParent->SendMessage(WM_NOTIFY, notification.idFrom,
								reinterpret_cast<LPARAM>(&notification));
						}
					}

					m_dragCursorClientX = point.x;

					CRect clientRect;
					GetClientRect(&clientRect);
					const int viewportWidth = GetTabsViewportWidth(clientRect.Width());
					const int tabWidth = max(1, CalculateTabWidth(clientRect.Width(), tabCount));

					const int edgeZone = scalePx(28);
					const int scrollStep = scalePx(16);
					if (point.x < edgeZone && m_scrollOffset > 0)
					{
						m_scrollOffset = max(0, m_scrollOffset - scrollStep);
					}
					else if (point.x > viewportWidth - edgeZone)
					{
						const int maxScroll = GetMaxScrollOffset();
						if (m_scrollOffset < maxScroll)
							m_scrollOffset = min(maxScroll, m_scrollOffset + scrollStep);
					}

					const int stripRight = min(viewportWidth, tabCount * tabWidth);
					const int maxLeft = max(0, stripRight - tabWidth);
					const int visualLeft = max(0, min(m_dragCursorClientX - m_dragGrabOffsetX, maxLeft));
					const int draggedCenter = visualLeft + tabWidth / 2;
					const int hysteresis = max(scalePx(8), tabWidth / 8);

					while (m_tabPressedIndex + 1 < tabCount)
					{
						const CRect nextRect = GetTabRect(m_tabPressedIndex + 1);
						if (draggedCenter < nextRect.left + hysteresis)
							break;
						const int fromIndex = m_tabPressedIndex;
						const int toIndex = fromIndex + 1;
						m_tabPressedIndex = toIndex;
						m_lastEnsuredSel = toIndex;
						pParent->SendMessage(WM_TAB_REORDER_REQUEST, fromIndex, toIndex);
					}
					while (m_tabPressedIndex > 0)
					{
						const CRect prevRect = GetTabRect(m_tabPressedIndex - 1);
						if (draggedCenter > prevRect.right - hysteresis)
							break;
						const int fromIndex = m_tabPressedIndex;
						const int toIndex = fromIndex - 1;
						m_tabPressedIndex = toIndex;
						m_lastEnsuredSel = toIndex;
						pParent->SendMessage(WM_TAB_REORDER_REQUEST, fromIndex, toIndex);
					}

					Invalidate(FALSE);
				}
			}
			return;
		}
		else
		{
			CPoint cursor;
			::GetCursorPos(&cursor);
			const int dx = cursor.x - m_tabDragStartScreen.x;
			const int dy = cursor.y - m_tabDragStartScreen.y;
			const int wndDragThresh = scalePx(5);
			if (m_tabDragging || dx * dx + dy * dy >= wndDragThresh * wndDragThresh)
			{
				if (!m_tabDragging)
				{
					m_tabDragging = TRUE;
					if (m_toolTip.GetSafeHwnd())
					{
						m_toolTip.Pop();
						m_toolTip.Activate(FALSE);
					}
				}
				if (pParent->IsZoomed())
				{
					const int startWidth = m_tabDragStartWindow.Width();
					const double xRatio = startWidth > 0 ?
						static_cast<double>(m_tabDragStartScreen.x - m_tabDragStartWindow.left) / startWidth :
						0.5;
					pParent->ShowWindow(SW_RESTORE);
					pParent->GetWindowRect(&m_tabDragStartWindow);
					m_tabDragStartWindow.OffsetRect(
						cursor.x - m_tabDragStartWindow.left -
						static_cast<int>(xRatio * m_tabDragStartWindow.Width()),
						cursor.y - m_tabDragStartWindow.top - m_tabHeight / 2);
					m_tabDragStartScreen = cursor;
				}
				pParent->SetWindowPos(nullptr,
					m_tabDragStartWindow.left + cursor.x - m_tabDragStartScreen.x,
					m_tabDragStartWindow.top + cursor.y - m_tabDragStartScreen.y,
					0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
				return;
			}
		}
	}

	if (!m_bTracking)
	{
		TRACKMOUSEEVENT tme;
		tme.cbSize = sizeof(tme);
		tme.dwFlags = TME_LEAVE;
		tme.hwndTrack = GetSafeHwnd();
		TrackMouseEvent(&tme);
		m_bTracking = TRUE;
	}

	int oldHoverIndex = m_hoverIndex;
	int oldCloseHoverIndex = m_closeHoverIndex;
	m_hoverIndex = -1;
	m_closeHoverIndex = -1;

	int tabCount = GetItemCount();
	for (int i = 0; i < tabCount; i++)
	{
		CRect tabRect = GetTabRect(i);
		if (tabRect.PtInRect(point))
		{
			m_hoverIndex = i;
			if (IsCloseButtonVisible(i))
			{
				CRect closeRect = GetCloseButtonRect(i);
				if (closeRect.PtInRect(point))
				{
					m_closeHoverIndex = i;
				}
			}
			break;
		}
	}

	if (oldHoverIndex != m_hoverIndex || oldCloseHoverIndex != m_closeHoverIndex)
	{
		UpdateHoverToolTip();
		Invalidate(FALSE);
	}

	CTabCtrl::OnMouseMove(nFlags, point);
}

BOOL CModernTabCtrl::OnMouseWheel(UINT nFlags, short zDelta, CPoint point)
{
	CPoint clientPoint = point;
	ScreenToClient(&clientPoint);
	CRect clientRect;
	GetClientRect(&clientRect);
	if (!clientRect.PtInRect(clientPoint))
		return CTabCtrl::OnMouseWheel(nFlags, zDelta, point);

	if (zDelta == 0)
		return TRUE;

	m_wheelRemainder += zDelta;
	const int steps = m_wheelRemainder / WHEEL_DELTA;
	if (steps == 0)
		return TRUE;
	m_wheelRemainder -= steps * WHEEL_DELTA;

	const int tabCount = GetItemCount();
	const int current = GetCurSel();
	if (current < 0 || tabCount <= 0)
		return TRUE;

	const int next = max(0, min(tabCount - 1, current - steps));
	if (next == current)
		return TRUE;

	SetCurSel(next);
	m_lastEnsuredSel = next;
	EnsureTabVisible(next);
	HideOverflowButtons();
	Invalidate(FALSE);

	CWnd* pParent = GetParent();
	if (pParent)
	{
		NMHDR notification = {};
		notification.hwndFrom = GetSafeHwnd();
		notification.idFrom = GetDlgCtrlID();
		notification.code = TCN_SELCHANGE;
		pParent->SendMessage(WM_NOTIFY, notification.idFrom,
			reinterpret_cast<LPARAM>(&notification));
	}
	return TRUE;
}

void CModernTabCtrl::OnMouseLeave()
{
	m_bTracking = FALSE;

	if (m_hoverIndex != -1 || m_closeHoverIndex != -1)
	{
		m_hoverIndex = -1;
		m_closeHoverIndex = -1;
		UpdateHoverToolTip();
		Invalidate(FALSE);
	}

	CTabCtrl::OnMouseLeave();
}

void CModernTabCtrl::OnLButtonDown(UINT /*nFlags*/, CPoint point)
{
	ResetDragState();
	int closeIndex = -1;
	if (m_bCloseButtonEnabled)
	{
		for (int i = 0; i < GetItemCount(); ++i)
		{
			if (IsCloseButtonVisible(i) && GetCloseButtonRect(i).PtInRect(point))
			{
				closeIndex = i;
				break;
			}
		}
	}
	if (closeIndex != -1)
	{
		m_hoverIndex = -1;
		m_closeHoverIndex = -1;
		UpdateHoverToolTip();
		if (CWnd* pParent = GetParent())
			pParent->SendMessage(WM_TAB_CLOSE_REQUEST, closeIndex, 0);
		return;
	}
	m_tabPressedIndex = HitTestTab(point);
	m_tabPressClientPt = point;
	if (m_tabPressedIndex >= 0)
	{
		const CRect pressedRect = GetTabRect(m_tabPressedIndex);
		m_dragGrabOffsetX = point.x - pressedRect.left;
		m_dragCursorClientX = point.x;
	}
	::GetCursorPos(&m_tabDragStartScreen);
	if (CWnd* pParent = GetParent())
		pParent->GetWindowRect(&m_tabDragStartWindow);
	else
		m_tabDragStartWindow.SetRectEmpty();
	m_tabDragArmed = TRUE;
	SetCapture();
}

void CModernTabCtrl::OnLButtonUp(UINT /*nFlags*/, CPoint point)
{
	const BOOL wasDragging = m_tabDragging || m_tabReordering;
	const BOOL wasReordering = m_tabReordering;
	const int pressedIndex = m_tabPressedIndex;
	ResetDragState();
	if (::GetCapture() == GetSafeHwnd())
		::ReleaseCapture();
	if (wasReordering)
	{
		EnsureTabVisible(GetCurSel());
		Invalidate(FALSE);
		return;
	}
	if (!wasDragging && pressedIndex >= 0)
	{
		if (HitTestTab(point) == pressedIndex)
		{
			SetCurSel(pressedIndex);
			m_lastEnsuredSel = pressedIndex;
			EnsureTabVisible(pressedIndex);
			Invalidate(FALSE);
			if (CWnd* pParent = GetParent())
			{
				NMHDR notification = {};
				notification.hwndFrom = GetSafeHwnd();
				notification.idFrom = GetDlgCtrlID();
				notification.code = TCN_SELCHANGE;
				pParent->SendMessage(WM_NOTIFY, notification.idFrom,
					reinterpret_cast<LPARAM>(&notification));
			}
		}
	}
}

void CModernTabCtrl::OnMButtonDown(UINT /*nFlags*/, CPoint point)
{
	const int tabIndex = HitTestTab(point);
	if (tabIndex >= 0)
	{
		m_middlePressedIndex = tabIndex;
		SetCapture();
	}
}

void CModernTabCtrl::OnMButtonUp(UINT /*nFlags*/, CPoint point)
{
	const int pressedIndex = m_middlePressedIndex;
	m_middlePressedIndex = -1;
	if (::GetCapture() == GetSafeHwnd())
		::ReleaseCapture();
	if (pressedIndex >= 0 && HitTestTab(point) == pressedIndex)
	{
		m_hoverIndex = -1;
		m_closeHoverIndex = -1;
		UpdateHoverToolTip();
		if (CWnd* pParent = GetParent())
			pParent->SendMessage(WM_TAB_CLOSE_REQUEST, pressedIndex, 0);
	}
}

void CModernTabCtrl::OnRButtonDown(UINT /*nFlags*/, CPoint /*point*/)
{
}

void CModernTabCtrl::OnRButtonUp(UINT /*nFlags*/, CPoint point)
{
	const int tabIndex = HitTestTab(point);
	if (tabIndex >= 0)
	{
		CPoint screenPt = point;
		ClientToScreen(&screenPt);
		if (CWnd* pParent = GetParent())
		{
			pParent->SendMessage(WM_TAB_CONTEXT_MENU, tabIndex,
				MAKELPARAM(screenPt.x, screenPt.y));
		}
	}
}

void CModernTabCtrl::OnLButtonDblClk(UINT nFlags, CPoint point)
{
	if (HitTestTab(point) < 0)
	{
		if (CWnd* pParent = GetParent())
		{
			pParent->SendMessage(WM_SYSCOMMAND,
				pParent->IsZoomed() ? SC_RESTORE : SC_MAXIMIZE);
		}
		return;
	}
	CTabCtrl::OnLButtonDblClk(nFlags, point);
}

void CModernTabCtrl::OnCaptureChanged(CWnd* pWnd)
{
	if (pWnd != this)
	{
		const BOOL needRepaint = m_tabReordering;
		ResetDragState();
		if (needRepaint && GetSafeHwnd())
			Invalidate(FALSE);
	}
	CTabCtrl::OnCaptureChanged(pWnd);
}

void CModernTabCtrl::OnCancelMode()
{
	const BOOL needRepaint = m_tabReordering;
	ResetDragState();
	if (needRepaint && GetSafeHwnd())
		Invalidate(FALSE);
	CTabCtrl::OnCancelMode();
}
