// InlineAnnotController.h: 页面内联文字批注交互、折行自绘与持久化控制器
//

#pragma once

#include <afxwin.h>
#include <afxmt.h>
#include <functional>
#include "DpiHelper.h"
#include "PDFAnnotationHelper.h"
#include "PDFDocument.h"
#include "PDFLayoutEngine.h"

class CInlineAnnotController
{
public:
	enum ToolbarButton
	{
		BTN_NONE = -1,
		BTN_COLOR = 0,
		BTN_FONT_INC = 1,
		BTN_FONT_DEC = 2,
		BTN_CHAR_SPACE_INC = 3,
		BTN_CHAR_SPACE_DEC = 4,
		BTN_DELETE = 5,
		BTN_EXIT = 6,
		BTN_COUNT = 7
	};
	static constexpr int SWATCH_COUNT = 8;

	struct HostCallbacks
	{
		std::function<CPDFDocument*()> getActiveDocument;
		std::function<void()> invalidateView;
		std::function<void()> renderVisiblePages;
		std::function<void(int /*pageNumber*/)> onDocumentAnnotationMutated;
		std::function<void(LPCTSTR /*msg*/)> setStatusMessage;
		std::function<void()> restoreDefaultStatus;
		std::function<void(bool /*enable*/)> setCaretTimer;
	};

	CInlineAnnotController() = default;
	~CInlineAnnotController();

	bool Initialize(CWnd* pParentDlg, CWnd* pPdfView, UINT editCtrlId,
		CCriticalSection* pRenderLock, HostCallbacks callbacks);
	void OnDpiChanged(UINT dpi);

	bool IsActive() const { return m_state.active; }
	bool IsVisible(const CPDFDocument* pDoc) const { return m_state.active && pDoc && pDoc->IsOpen(); }
	HWND GetEditHwnd() const { return m_edit.GetSafeHwnd(); }
	bool IsDraggingMove() const { return m_state.draggingMove; }
	bool IsDraggingResizeW() const { return m_state.draggingResizeW; }
	bool IsColorPopupOpen() const { return m_state.colorPopupOpen; }

	void CloseColorPopup();
	void ToggleCaretBlink();
	void OnEditChanged();

	void StartAt(int pageNumber, float fitzX, float fitzY,
		const CString& initialText, bool fromToolbarMenu, const CPDFLayoutEngine& layout);
	void StartFromExisting(int pageNumber, const PageAnnotHitInfo& hitInfo);
	void Finish(bool discard);
	void DeleteActive();

	// 鼠标、光标与右键菜单事件委托（返回 true 表示已消费）
	bool OnLButtonDown(UINT nFlags, CPoint viewPt, CPoint panOffset,
		const CPDFLayoutEngine& layout, bool& outNeedSetCapture);
	bool OnMouseMove(UINT nFlags, CPoint viewPt, CPoint panOffset,
		const CPDFLayoutEngine& layout, bool isHandDragging);
	bool OnLButtonUp(CPoint viewPt, bool& outNeedReleaseCapture, bool& outNeedRefreshCursor);
	void OnCaptureLost();
	void OnMouseLeave(bool& outNeedRedraw);

	bool QueryCursor(CPoint viewPt, HCURSOR hHandCursor, HCURSOR& outCursor) const;
	bool TryShowContextMenu(CWnd* pParentDlg, CPoint viewPt, CPoint screenPt);

	void DrawOverlay(CDC* pDC, const CRect& clientRect, bool darkUi,
		CPoint panOffset, const CPDFLayoutEngine& layout);

private:
	struct State
	{
		bool active = false;
		int pageNumber = -1;
		int existingAnnotIndex = -1;
		float localXPt = 72.0f;
		float localYPt = 72.0f;
		float widthPt = 135.0f;
		bool userResizedWidth = false;
		COLORREF color = RGB(0, 114, 206);
		float fontSizePt = 12.0f;
		float charSpacingPt = 0.0f;
		bool colorPopupOpen = false;
		bool draggingMove = false;
		bool draggingResizeW = false;
		bool selectingText = false;
		int selectAnchorChar = 0;
		CPoint dragStartView{ 0, 0 };
		float dragStartLocalXPt = 0.0f;
		float dragStartLocalYPt = 0.0f;
		float dragStartWidthPt = 0.0f;
		bool justCreatedFromMenu = false;
		bool caretVisible = true;
		CRect boxViewRect{ 0, 0, 0, 0 };
		CRect moveHandleViewRect{ 0, 0, 0, 0 };
		CRect resizeHandleViewRect{ 0, 0, 0, 0 };
		CRect toolbarViewRect{ 0, 0, 0, 0 };
		CRect toolbarBtnRects[BTN_COUNT];
		CRect colorPopupViewRect{ 0, 0, 0, 0 };
		CRect colorSwatchRects[SWATCH_COUNT];
		int hoverToolbarBtn = BTN_NONE;
		int pressedToolbarBtn = BTN_NONE;
		int hoverColorSwatch = -1;
		int pressedColorSwatch = -1;
		bool hoverMoveHandle = false;
		bool hoverResizeHandle = false;
		bool hoverBorderMove = false;
	};

	void ensureUiFonts();
	bool hitTestMoveBorder(CPoint viewPt) const;
	int hitTestToolbar(CPoint viewPt) const;
	int hitTestColorSwatch(CPoint viewPt) const;
	int hitTestCharIndex(CPoint viewPt, CPoint panOffset, const CPDFLayoutEngine& layout);
	bool handleKeyNav(UINT vk, bool shift, CPoint panOffset, const CPDFLayoutEngine& layout);
	int getViewWidth() const;

	CWnd* m_pParentDlg = nullptr;
	CWnd* m_pPdfView = nullptr;
	CCriticalSection* m_pRenderLock = nullptr;
	HostCallbacks m_cb;
	UINT m_dpi = XGP_BASE_DPI;

	COLORREF m_defaultTextColor = RGB(0, 114, 206);
	float m_defaultFontSizePt = 12.0f;
	float m_defaultCharSpacingPt = 0.0f;
	CPoint m_lastKnownPanOffset{ 0, 0 };
	const CPDFLayoutEngine* m_pLastLayout = nullptr;

	CInlineAnnotEdit m_edit;
	State m_state;
	CFont m_tipFont;
	CFont m_iconLetterFont;
	CFont m_avSmallFont;
};
