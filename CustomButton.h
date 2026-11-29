#pragma once
#include <afxwin.h>
#include <afxcmn.h>
#include <gdiplus.h>
#include "DpiHelper.h"

// 工具栏圆角按钮
class CCustomButton : public CButton
{
	DECLARE_DYNAMIC(CCustomButton)

public:
	CCustomButton();
	virtual ~CCustomButton();

	// 设置按钮颜色
	void SetColors(COLORREF normalColor, COLORREF hoverColor, COLORREF pressedColor);
	void SetTextColor(COLORREF textColor);
	void SetCornerRadius(int radius);
	void SetIconGlyph(WCHAR glyph);
	void SetIconAndText(bool enabled);
	void SetIconImage(UINT resourceId, int iconSize = 18);
	void SetWindowControlStyle(bool closeButton = false);
	void SetToolTipText(LPCTSTR text);
	void OnDpiChanged(UINT dpi);
	virtual BOOL PreTranslateMessage(MSG* pMsg);

protected:
	virtual void DrawItem(LPDRAWITEMSTRUCT lpDrawItemStruct);
	virtual void PreSubclassWindow();

	afx_msg void OnMouseMove(UINT nFlags, CPoint point);
	afx_msg void OnMouseLeave();
	afx_msg void OnEnable(BOOL bEnable);
	afx_msg void OnShowWindow(BOOL bShow, UINT nStatus);
	afx_msg void OnCancelMode();
	afx_msg BOOL OnEraseBkgnd(CDC* pDC);

	DECLARE_MESSAGE_MAP()

private:
	UINT m_dpi;
	CFont m_iconFont;
	CFont m_windowIconFont;
	CToolTipCtrl m_toolTip;
	WCHAR m_iconGlyph;
	bool m_iconAndText;
	UINT m_iconResourceId;
	int m_baseIconSize;
	int m_iconSize;
	Gdiplus::Bitmap* m_pIconBitmap;
	IStream* m_pIconStream;
	bool m_windowControlStyle;
	bool m_closeWindowControl;
	COLORREF m_normalColor;      // 正常状态颜色
	COLORREF m_hoverColor;       // 鼠标悬停颜色
	COLORREF m_pressedColor;     // 按下状态颜色
	COLORREF m_textColor;        // 文字颜色
	int m_baseCornerRadius;      // 96 DPI 基准圆角半径
	int m_cornerRadius;          // 当前 DPI 圆角半径
	BOOL m_bHover;               // 鼠标悬停标志
	BOOL m_bTracking;            // 鼠标跟踪标志
	CFont m_buttonFont;          // 按钮字体

	void releaseFonts();
	void ensureFonts();
	void DrawRoundRect(CDC* pDC, CRect rect, int radius, COLORREF fillColor, COLORREF borderColor);
	void clearIconBitmap();
	Gdiplus::Bitmap* ensureIconBitmap();
	bool DrawIconImage(CDC* pDC, const CRect& rect, bool disabled, bool active);
};
