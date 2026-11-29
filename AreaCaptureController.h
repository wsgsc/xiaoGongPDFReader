// AreaCaptureController.h: 框选区域高清截图状态与渲染控制器
//

#pragma once

#include <afxwin.h>
#include <afxmt.h>
#include <functional>
#include "DpiHelper.h"
#include "PDFDocument.h"
#include "PDFImageExport.h"
#include "PDFLayoutEngine.h"

class CAreaCaptureController
{
public:
	enum CaptureBarAction
	{
		CAPTURE_ACT_NONE = -1,
		CAPTURE_ACT_COPY = 0,
		CAPTURE_ACT_SAVE = 1,
		CAPTURE_ACT_CANCEL = 2
	};

	CAreaCaptureController() = default;
	~CAreaCaptureController();

	void OnDpiChanged(UINT dpi);
	UINT GetDpi() const { return m_dpi; }

	bool IsActive() const { return m_isActive; }
	bool IsDraggingRect() const { return m_isDraggingRect; }
	bool HasCaptureRect() const { return m_hasCaptureRect; }
	bool IsOverlayVisible() const { return m_isActive && (m_isDraggingRect || m_hasCaptureRect); }

	void Start();
	bool Cancel();
	bool ClearActiveRect();

	CRect GetNormalizedViewRect(const CRect& viewClient) const;
	int HitTestActionBar(CPoint viewPt) const;

	// 返回 true 表示按下的是浮动操作按钮，否则为开始新框选
	bool BeginPointerDown(CPoint viewPt, bool& outHitActionButton);
	bool UpdatePointerMove(UINT nFlags, CPoint viewPt, const CRect& viewClient, bool& outNeedRedraw);

	enum class ReleaseOutcome
	{
		None = 0,
		ActionCopy,
		ActionSave,
		ActionCancel,
		RectSelected,
		RectTooSmall
	};
	ReleaseOutcome EndPointerUp(CPoint viewPt, const CRect& viewClient,
		CPDFDocument* pDoc, const CPDFLayoutEngine& layout, CPoint panOffset,
		CCriticalSection& renderLock, CSize& outPreviewPx, int& outPreviewDpi);

	void OnCaptureLost(bool& outNeedRedraw);
	void OnMouseLeave(bool& outNeedRedraw);

	bool ComputePixelSizePreview(const CRect& viewSelRect, int viewWidth,
		CPDFDocument* pDoc, const CPDFLayoutEngine& layout, CPoint panOffset,
		CCriticalSection& renderLock, CSize& outPixelSize, int& outDpi) const;

	void DrawOverlay(CDC* pDC, const CRect& clientRect, bool darkTheme,
		CPDFDocument* pDoc, const CPDFLayoutEngine& layout, CPoint panOffset,
		CCriticalSection& renderLock);

	bool RenderCapturedRegionBuffer(const CRect& viewClient, CPDFDocument* pDoc,
		const CPDFLayoutEngine& layout, CPoint panOffset, CCriticalSection& renderLock,
		ExportBitmapBuffer& outBuffer, int& outDpi) const;

	bool CopyToClipboard(HWND hOwnerWnd, const CRect& viewClient, CPDFDocument* pDoc,
		const CPDFLayoutEngine& layout, CPoint panOffset, CCriticalSection& renderLock,
		CString& outStatusMsg, CString& outErrorMsg, bool& outFatalClipboardErr);

	bool SaveAsPng(CWnd* pParentWnd, const CRect& viewClient, CPDFDocument* pDoc,
		const CPDFLayoutEngine& layout, CPoint panOffset, CCriticalSection& renderLock,
		const std::function<CString(const CString& /*defaultPath*/)>& promptSavePathFn,
		CString& outStatusMsg, CString& outErrorMsg, bool& outUserCancelled);

private:
	void ensureFont();

	UINT m_dpi = XGP_BASE_DPI;
	bool m_isActive = false;
	bool m_isDraggingRect = false;
	bool m_hasCaptureRect = false;
	CPoint m_startView{ 0, 0 };
	CPoint m_endView{ 0, 0 };
	CRect m_actionRects[3];
	int m_hoverAction = CAPTURE_ACT_NONE;
	int m_pressedAction = CAPTURE_ACT_NONE;
	CFont m_barFont;
};
