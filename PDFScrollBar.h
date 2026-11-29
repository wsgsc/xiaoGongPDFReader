#pragma once

#include <afxwin.h>
#include "DpiHelper.h"

class CXiaoGongPDFDlg;

class CPDFScrollBar : public CWnd
{
public:
	explicit CPDFScrollBar(bool vertical = true);
	void SetParentDlg(CXiaoGongPDFDlg* pDlg) { m_pParentDlg = pDlg; }
	void SetRange(int contentLength, int pageLength, int position);
	void OnDpiChanged(UINT dpi)
	{
		const UINT nextDpi = dpi > 0 ? dpi : XGP_BASE_DPI;
		if (m_dpi == nextDpi)
			return;
		m_dpi = nextDpi;
		if (GetSafeHwnd())
			Invalidate(FALSE);
	}
	void SetDark(bool dark)
	{
		m_dark = dark;
		if (GetSafeHwnd())
			Invalidate(FALSE);
	}

protected:
	afx_msg void OnPaint();
	afx_msg BOOL OnEraseBkgnd(CDC* pDC);
	afx_msg void OnLButtonDown(UINT nFlags, CPoint point);
	afx_msg void OnLButtonUp(UINT nFlags, CPoint point);
	afx_msg void OnMouseMove(UINT nFlags, CPoint point);
	afx_msg BOOL OnMouseWheel(UINT nFlags, short zDelta, CPoint pt);
	afx_msg void OnCaptureChanged(CWnd* pWnd);
	DECLARE_MESSAGE_MAP()

private:
	int scalePx(int px) const { return DpiScale(px, m_dpi); }
	int buttonCapLength(int totalLength) const { return min(scalePx(16), totalLength / 2); }
	CRect ThumbRect() const;
	void ScrollTo(int position);

	CXiaoGongPDFDlg* m_pParentDlg;
	UINT m_dpi = XGP_BASE_DPI;
	bool m_vertical;
	int m_contentLength;
	int m_pageLength;
	int m_position;
	int m_dragOffset;
	bool m_dragging;
	bool m_dark = false;
};
