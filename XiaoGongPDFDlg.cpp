#include "pch.h"
#include "framework.h"
#include <commctrl.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <WinUser.h>
#include <mupdf/fitz.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <string>
#include <vector>
#include "afxdialogex.h"
#include "XiaoGongPDF.h"
#include "XiaoGongPDFDlg.h"
#include "CustomPrintDlg.h"
#include "PDFEditDialog.h"
#include "ProgressDlg.h"

#pragma comment(lib, "dwmapi.lib")

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{
	HICON loadTitleIcon(int iconSize)
	{
		iconSize = max(16, iconSize);
		HINSTANCE hInstance = AfxGetInstanceHandle();
		HRSRC hResource = ::FindResource(hInstance, MAKEINTRESOURCE(IDR_WELCOME_PNG), RT_RCDATA);
		if (!hResource)
			return nullptr;

		HGLOBAL hData = ::LoadResource(hInstance, hResource);
		const DWORD dataSize = ::SizeofResource(hInstance, hResource);
		const BYTE* pData = hData ? static_cast<const BYTE*>(::LockResource(hData)) : nullptr;
		if (!pData || dataSize == 0)
			return nullptr;

		IStream* pStream = ::SHCreateMemStream(pData, dataSize);
		if (!pStream)
			return nullptr;

		HICON hIcon = nullptr;
		{
			Gdiplus::Bitmap bitmap(pStream, FALSE);
			if (bitmap.GetLastStatus() == Gdiplus::Ok && bitmap.GetWidth() > 0 && bitmap.GetHeight() > 0)
			{
				// 裁掉欢迎插画四周的大面积空白及底部提示文字，仅提取中央人物+PDF主体作为标题栏图标
				int srcX = 0;
				int srcY = 0;
				int srcW = static_cast<int>(bitmap.GetWidth());
				int srcH = static_cast<int>(bitmap.GetHeight());
				if (srcW >= 1200 && srcH >= 800)
				{
					srcX = 505;
					srcY = 66;
					srcW = 536;
					srcH = 588;
				}

				const double scale = min(static_cast<double>(iconSize) / srcW,
					static_cast<double>(iconSize) / srcH);
				const int width = max(1, static_cast<int>(srcW * scale + 0.5));
				const int height = max(1, static_cast<int>(srcH * scale + 0.5));
				Gdiplus::Bitmap iconBitmap(iconSize, iconSize, PixelFormat32bppARGB);
				if (iconBitmap.GetLastStatus() == Gdiplus::Ok)
				{
					Gdiplus::Status drawStatus;
					{
						Gdiplus::Graphics graphics(&iconBitmap);
						graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
						graphics.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
						graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
						graphics.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
						Gdiplus::Rect destRect(
							(iconSize - width) / 2,
							(iconSize - height) / 2,
							width, height);
						drawStatus = graphics.DrawImage(&bitmap, destRect,
							srcX, srcY, srcW, srcH, Gdiplus::UnitPixel);
					}
					if (drawStatus == Gdiplus::Ok)
						iconBitmap.GetHICON(&hIcon);
				}
			}
		}
		pStream->Release();
		return hIcon;
	}

	class CPasswordDialog : public CDialogEx
	{
	public:
		CPasswordDialog(const CString& fileName, bool invalidPassword, CWnd* pParent)
			: CDialogEx(IDD_PASSWORD_DIALOG, pParent)
			, m_fileName(fileName)
			, m_invalidPassword(invalidPassword)
		{
		}

		~CPasswordDialog()
		{
			const int length = m_password.GetLength();
			if (length > 0)
			{
				SecureZeroMemory(m_password.GetBuffer(), static_cast<size_t>(length) * sizeof(TCHAR));
				m_password.ReleaseBuffer(0);
			}
		}

		const CString& GetPassword() const { return m_password; }

	protected:
		BOOL OnInitDialog() override
		{
			CDialogEx::OnInitDialog();
			SetDlgItemText(IDC_PASSWORD_FILE, m_fileName);
			if (m_invalidPassword)
				SetDlgItemText(IDC_PASSWORD_PROMPT, _T("密码错误，请重新输入"));
			if (CWnd* pPwdEdit = GetDlgItem(IDC_EDIT_PASSWORD))
				pPwdEdit->SetFocus();
			return FALSE;
		}

		void OnOK() override
		{
			GetDlgItemText(IDC_EDIT_PASSWORD, m_password);
			CDialogEx::OnOK();
		}

	private:
		CString m_fileName;
		CString m_password;
		bool m_invalidPassword;
	};

	CString FullPathForComparison(const CString& path)
	{
		return NormalizeFullFilePath(path);
	}

	void ApplyThemeFilterToBitmapBits(PageRenderTheme theme, BYTE* pBits, int width, int height, int stride)
	{
		if (!pBits || width <= 0 || height <= 0 || stride < width * 4)
			return;
		if (theme == PageRenderTheme::SmartNight)
			ApplySmartNightFilterToBgra(pBits, width, height, stride);
		else if (theme == PageRenderTheme::DarkSoft)
			ApplyDarkSoftFilterToBgra(pBits, width, height, stride);
	}
}

// ============================================================================
// CXiaoGongPDFDlg 实现
// ============================================================================

CXiaoGongPDFDlg::CXiaoGongPDFDlg(CWnd* pParent /*=nullptr*/)
	: CDialogEx(IDD_MOUTAIPDF_DIALOG, pParent)
	, m_dpi(GetSystemDpiCompat())
	, m_activeDocIndex(-1)
	, m_closePending(false)
	, m_scrollBarWidth(0)
	, m_renderLock()
	, m_isFullscreen(false)
	, m_wasMaximized(false)
	, m_savedZoomMode(ZOOM_CUSTOM)
	, m_savedCustomZoom(1.0f)
	, m_savedPanOffset(0, 0)
	, m_savedScrollPosition(0)
	, m_savedUniformScale(0.0f)
	, m_pendingResizeCx(0)
	, m_pendingResizeCy(0)
	, m_lastResizeRenderTick(0)
	, m_outlineVisible(false)
	, m_searchResultsVisible(false)
	, m_updatingSearchResultsList(false)
	, m_isUpdatingOutline(false)
	, m_isDragging(false)
	, m_isWindowDragging(false)
	, m_windowDragStartScreen(0, 0)
	, m_linkPressPoint(0, 0)
	, m_pendingLinkDocument(nullptr)
	, m_panOffset(0, 0)
	, m_hHandCursor(nullptr)
	, m_hHandCursorGrab(nullptr)
	, m_isSelecting(false)
	, m_hasSelection(false)
	, m_selPageNumber(-1)
	, m_selectionTextPage(nullptr)
	, m_selectionTextCtx(nullptr)
	, m_hContinuousViewBitmap(nullptr)
	, m_searchCaseSensitive(false)
	, m_pSearchParams(nullptr)
	, m_isSearching(false)
	, m_searchTaskId(0)
	, m_isRenderingWheelZoom(false)
{
	m_hIcon = AfxGetApp()->LoadIcon(IDR_MAINFRAME);
	m_hTitleIcon = loadTitleIcon(TitleIconSize());
	m_highlightBrush.CreateSolidBrush(RGB(173, 216, 230));
	m_whiteBrush.CreateSolidBrush(RGB(240, 244, 248));
	m_toolbarBrush.CreateSolidBrush(RGB(255, 255, 255));
	m_searchPopupBrush.CreateSolidBrush(RGB(255, 255, 255));
	LoadRecentFiles();

	m_hHandCursor = LoadCursor(NULL, IDC_HAND);
	m_hHandCursorGrab = LoadCursor(NULL, IDC_HAND);
}

CXiaoGongPDFDlg::~CXiaoGongPDFDlg()
{
	if (m_hTitleIcon)
		::DestroyIcon(m_hTitleIcon);

#ifdef _DEBUG
	TRACE(_T("~CXiaoGongPDFDlg() 析构函数开始\n"));
#endif

	CleanupPendingLoad();
	CleanupSearches();

	// 释放可能残留的文本选择页面（必须在所属 CPDFDocument 的 fz_context 销毁之前）
	if (m_selectionTextPage && m_selectionTextCtx)
	{
		fz_drop_stext_page(m_selectionTextCtx, m_selectionTextPage);
	}
	m_selectionTextPage = nullptr;
	m_selectionTextCtx = nullptr;

	// 在删除文档对象之前，持久化当前活动文档的阅读位置
	if (CPDFDocument* activeDoc = GetActiveDocument())
	{
		activeDoc->SaveCurrentPageZoomState();
		SaveReadingPosition(activeDoc);
	}

	for (auto* doc : m_documents)
	{
		delete doc;
	}
	m_documents.clear();
	m_activeDocIndex = -1;

	SafeDeleteBitmap(m_hContinuousViewBitmap);
	ResourceRelease();

	if (m_buttonFont.GetSafeHandle())
		m_buttonFont.DeleteObject();
	if (m_selectionBarFont.GetSafeHandle())
		m_selectionBarFont.DeleteObject();
	if (m_highlightBrush.GetSafeHandle())
		m_highlightBrush.DeleteObject();
	if (m_whiteBrush.GetSafeHandle())
		m_whiteBrush.DeleteObject();
	if (m_toolbarBrush.GetSafeHandle())
		m_toolbarBrush.DeleteObject();
	if (m_searchPopupBrush.GetSafeHandle())
		m_searchPopupBrush.DeleteObject();
}

CPDFDocument* CXiaoGongPDFDlg::GetActiveDocument()
{
	if (m_activeDocIndex >= 0 && m_activeDocIndex < static_cast<int>(m_documents.size()))
		return m_documents[m_activeDocIndex];
	return nullptr;
}

const CPDFDocument* CXiaoGongPDFDlg::GetActiveDocument() const
{
	if (m_activeDocIndex >= 0 && m_activeDocIndex < static_cast<int>(m_documents.size()))
		return m_documents[m_activeDocIndex];
	return nullptr;
}

bool CXiaoGongPDFDlg::HasActiveOpenDocument() const
{
	const CPDFDocument* pDoc = GetActiveDocument();
	return pDoc != nullptr && pDoc->IsOpen();
}

PageRenderTheme CXiaoGongPDFDlg::CurrentPageRenderTheme() const
{
	if (m_readingMode == READING_NIGHT)
		return PageRenderTheme::SmartNight;
	if (m_readingMode == READING_DARK_SOFT)
		return PageRenderTheme::DarkSoft;
	return PageRenderTheme::Normal;
}

void CXiaoGongPDFDlg::BindActiveDocumentToUI()
{
	ClearSelection();
	CancelAreaCaptureMode(false);
	InvalidateLinkCache();
	if (m_pdfView.GetSafeHwnd())
		m_pdfView.SetDisplayBitmap(NULL);
	m_pendingLinkHit = PdfLinkHit{};
	m_pendingLinkDocument = nullptr;
	m_panOffset = CPoint(0, 0);

	if (CPDFDocument* pDoc = GetActiveDocument())
	{
		pDoc->TouchActive();
		const ZoomMode zMode = pDoc->GetZoomMode();
		if (zMode == ZOOM_FIT_PAGE || zMode == ZOOM_FIT_WIDTH)
		{
			m_nextFitMode = (zMode == ZOOM_FIT_PAGE) ? ZOOM_FIT_WIDTH : ZOOM_FIT_PAGE;
			UpdateFitButton();
		}
	}
	UpdatePageLayoutButton();
	UpdateAnnotateButtonColors();
}

void CXiaoGongPDFDlg::TrimIdleInactiveDocuments()
{
	const ULONGLONG now = ::GetTickCount64();
	for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
	{
		if (i == m_activeDocIndex)
			continue;
		CPDFDocument* pDoc = m_documents[i];
		if (!pDoc || !pDoc->IsOpen())
			continue;
		if (now - pDoc->GetLastActiveTick() >= INACTIVE_DOC_IDLE_MS &&
			pDoc->HasInactiveEvictableResources())
		{
			CSingleLock lock(&m_renderLock, TRUE);
			pDoc->TrimInactiveCaches(true);
		}
	}
}

void CXiaoGongPDFDlg::SaveReadingPosition(const CPDFDocument* pDoc)
{
	CReadingSessionStore::SaveReadingPosition(pDoc);
}

void CXiaoGongPDFDlg::RestoreReadingPosition(CPDFDocument* pDoc)
{
	CReadingSessionStore::RestoreReadingPosition(pDoc);
}

void CXiaoGongPDFDlg::SaveOpenTabs()
{
	CReadingSessionStore::SaveOpenTabs(m_documents, m_activeDocIndex);
}

void CXiaoGongPDFDlg::SaveWindowPlacementState()
{
	CReadingSessionStore::SaveWindowPlacement(
		GetSafeHwnd(), m_isFullscreen, m_wasMaximized,
		m_lastNormalWindowRect, MinWindowWidth(), MinWindowHeight());
}

void CXiaoGongPDFDlg::RestoreWindowPlacementState()
{
	if (!GetSafeHwnd())
		return;
	m_windowPlacementRestored = CReadingSessionStore::RestoreWindowPlacement(
		GetSafeHwnd(), m_lastNormalWindowRect,
		MinWindowWidth(), MinWindowHeight(), TitleBarHeight());
}

void CXiaoGongPDFDlg::RestoreOpenTabs()
{
	CReadingSessionStore::LoadOpenTabs(m_sessionRestorePaths, m_sessionActivePath);

	// 命令行/关联打开的文件：全部排入恢复队列，首个作为活动标签。
	if (m_initialFilePaths.empty() && !m_initialFilePath.IsEmpty())
		m_initialFilePaths.push_back(m_initialFilePath);
	if (!m_initialFilePaths.empty())
	{
		m_sessionActivePath = m_initialFilePaths.front();
		for (const CString& initialPath : m_initialFilePaths)
		{
			bool alreadyQueued = false;
			for (const CString& path : m_sessionRestorePaths)
			{
				if (FullPathForComparison(path).CompareNoCase(
					FullPathForComparison(initialPath)) == 0)
				{
					alreadyQueued = true;
					break;
				}
			}
			if (!alreadyQueued)
				m_sessionRestorePaths.push_back(initialPath);
		}
	}
}

void CXiaoGongPDFDlg::OpenNextRestoredTab()
{
	if (m_sessionRestorePaths.empty())
		return;
	while (m_sessionRestoreIndex < m_sessionRestorePaths.size() && m_pendingLoads.size() < 4)
	{
		const CString path = m_sessionRestorePaths[m_sessionRestoreIndex++];
		if (!PdfPathFileExists(path) && path.CompareNoCase(m_initialFilePath) != 0)
			continue;
		bool alreadyOpen = false;
		for (const CPDFDocument* pDoc : m_documents)
		{
			if (pDoc && FullPathForComparison(pDoc->GetFilePath()).CompareNoCase(
				FullPathForComparison(path)) == 0)
			{
				alreadyOpen = true;
				break;
			}
		}
		if (!alreadyOpen)
			OpenPDFInNewTab(path, true);
	}
	if (m_sessionRestoreIndex < m_sessionRestorePaths.size() || !m_pendingLoads.empty())
		return;
	for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
	{
		if (m_documents[i] &&
			FullPathForComparison(m_documents[i]->GetFilePath()).CompareNoCase(
				FullPathForComparison(m_sessionActivePath)) == 0)
		{
			m_tabCtrl.SetCurSel(i);
			SwitchToDocument(i);
			break;
		}
	}
	m_sessionRestorePaths.clear();
	m_sessionRestoreIndex = 0;
	m_sessionActivePath.Empty();
}

void CXiaoGongPDFDlg::CloseProgressDialog(PDFLoadParams* pParams)
{
	if (!pParams || !pParams->pProgressDlg)
		return;

	if (pParams->pProgressDlg->GetSafeHwnd() && ::IsWindow(pParams->pProgressDlg->GetSafeHwnd()))
		pParams->pProgressDlg->DestroyWindow();

	delete pParams->pProgressDlg;
	pParams->pProgressDlg = nullptr;
}

void CXiaoGongPDFDlg::ReleaseLoadThread(PDFLoadParams* pParams)
{
	if (!pParams || !pParams->pThread)
		return;

	if (pParams->pThread->m_hThread)
		WaitForSingleObject(pParams->pThread->m_hThread, INFINITE);

	delete pParams->pThread;
	pParams->pThread = nullptr;
}

void CXiaoGongPDFDlg::CleanupPendingLoad()
{
	for (PDFLoadParams* pParams : m_pendingLoads)
		pParams->cancelled.store(true);
	while (!m_pendingLoads.empty())
		CleanupPendingLoad(m_pendingLoads.back());
}

void CXiaoGongPDFDlg::CleanupPendingLoad(PDFLoadParams* pParams)
{
	if (!pParams)
		return;
	pParams->cancelled.store(true);
	ReleaseLoadThread(pParams);
	CloseProgressDialog(pParams);
	auto it = std::find(m_pendingLoads.begin(), m_pendingLoads.end(), pParams);
	if (it != m_pendingLoads.end())
		m_pendingLoads.erase(it);
	delete pParams->pDoc;
	delete pParams;
}

void CXiaoGongPDFDlg::CleanupBitmap()
{
	if (m_pdfView.GetSafeHwnd())
		m_pdfView.SetDisplayBitmap(NULL);

	SafeDeleteBitmap(m_hContinuousViewBitmap);
}

void CXiaoGongPDFDlg::SafeDeleteBitmap(HBITMAP& hBmp)
{
	if (hBmp)
	{
		DeleteObject(hBmp);
		hBmp = NULL;
	}
}

void CXiaoGongPDFDlg::SetControlsVisible(bool visible)
{
	const bool hasDoc = HasActiveOpenDocument();
	int nShow = visible ? SW_SHOW : SW_HIDE;
	CWnd* controls[] = {
		&m_toolbar, &m_tabCtrl, &m_btnOpen, &m_btnZoomOut, &m_btnFitWidth, &m_btnFitPage,
		&m_btnZoomIn, &m_btnMore, &m_btnMinimize, &m_btnMaximize,
		&m_btnCloseWindow, &m_btnFirst, &m_btnPrevPage, &m_btnNextPage,
		&m_btnLast, &m_btnPrint, &m_btnSnapshot, &m_btnPageLayout, &m_btnAnnotate,
		&m_btnFullscreen, &m_btnRotateLeft, &m_btnRotateRight,
		&m_btnEdit, &m_btnCompress, &m_editCurrent, &m_pageTotal,
		&m_statusBar, &m_zoomStatus, &m_btnOutline,
		&m_searchPopup, &m_editSearch, &m_searchMatchCount,
		&m_btnFind, &m_btnPrevMatch, &m_btnNextMatch, &m_btnCloseSearchPopup,
		&m_sidebarHeader, &m_outlineTree, &m_thumbnailListWnd, &m_annotListWnd,
		&m_searchResultsList, &m_searchResultsHeader,
		&m_btnCloseSearchResults
	};
	for (auto* pCtrl : controls)
	{
		if (pCtrl->GetSafeHwnd())
			pCtrl->ShowWindow(nShow);
	}
	for (auto& divider : m_toolbarDividers)
	{
		if (divider.GetSafeHwnd())
			divider.ShowWindow(nShow);
	}
	if (visible)
	{
		if (m_documents.empty() && m_tabCtrl.GetSafeHwnd())
			m_tabCtrl.ShowWindow(SW_HIDE);
		CRect clientRect;
		GetClientRect(&clientRect);
		layoutToolbar(clientRect.Width());
		m_editSearch.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_searchPopup.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_searchMatchCount.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_btnPrevMatch.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_btnNextMatch.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_btnCloseSearchPopup.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
	}
	UpdateSidebarWindowsVisibility(visible);
	if (m_searchResultsList.GetSafeHwnd())
		m_searchResultsList.ShowWindow(visible && m_searchResultsVisible && hasDoc ? SW_SHOW : SW_HIDE);
	if (m_searchResultsHeader.GetSafeHwnd())
		m_searchResultsHeader.ShowWindow(visible && m_searchResultsVisible && hasDoc ? SW_SHOW : SW_HIDE);
	if (m_btnCloseSearchResults.GetSafeHwnd())
		m_btnCloseSearchResults.ShowWindow(visible && m_searchResultsVisible && hasDoc ? SW_SHOW : SW_HIDE);
}

void CXiaoGongPDFDlg::RefreshCurrentView()
{
	m_pdfView.Invalidate(FALSE);
	m_pdfView.UpdateWindow();
}

void CXiaoGongPDFDlg::ScrollToMatchVisible(int pageNum, fz_quad quad)
{
	CPDFDocument* pDoc = GetActiveDocument();
	const auto& pageYPositions = m_layoutEngine.GetPageYPositions();
	const auto& pageHeights = m_layoutEngine.GetPageHeights();
	if (!pDoc || !pDoc->IsOpen() || pageNum < 0 ||
		pageNum >= static_cast<int>(pageYPositions.size()) ||
		pageNum >= static_cast<int>(pageHeights.size()))
	{
		return;
	}

	fz_rect bounds = {};
	if (!TryGetPageBaseBounds(pageNum, bounds))
		return;

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	const int rotation = pDoc->GetPageRotation(pageNum);
	const float uniformScale = pDoc->GetUniformScale();
	CRect matchRect = TransformQuadToBitmapRect(quad, bounds, rotation, uniformScale);
	const int pageYPos = pageYPositions[pageNum];
	const int matchTop = pageYPos + matchRect.top;
	const int matchBottom = pageYPos + matchRect.bottom;
	int scrollV = pDoc->GetScrollPosition();
	int scrollH = pDoc->GetHorizontalScrollPosition();
	const int visibleTop = scrollV;
	const int visibleBottom = scrollV + viewRect.Height();
	const int margin = DpiScalePx(50);
	bool needScroll = false;
	if (matchTop < visibleTop + margin)
	{
		scrollV = matchTop - margin;
		needScroll = true;
	}
	else if (matchBottom > visibleBottom - margin)
	{
		scrollV = matchBottom - viewRect.Height() + margin;
		needScroll = true;
	}

	const int maxScrollV = max(0, m_layoutEngine.GetTotalScrollHeight() - viewRect.Height());
	if (needScroll)
	{
		scrollV = max(0, min(scrollV, maxScrollV));
		pDoc->SetScrollPosition(scrollV);
	}

	int curOffsetX = 0;
	int curOffsetY = 0;
	int pagePixelWidth = 0;
	if (GetPageViewPlacement(pageNum, viewRect.Width(), curOffsetX, curOffsetY, &pagePixelWidth, nullptr))
	{
		const int matchLeft = matchRect.left + curOffsetX;
		const int matchRight = matchRect.right + curOffsetX;
		const int horizContentWidth = max(GetLayoutRowPixelWidth(pageNum),
			GetVisibleHorizontalContentWidth(viewRect.Height()));
		if (horizContentWidth > viewRect.Width() &&
			(matchLeft < margin || matchRight > viewRect.Width() - margin))
		{
			const int targetDeltaX = matchLeft - viewRect.Width() / 3;
			scrollH = max(0, min(horizContentWidth - viewRect.Width(), scrollH + targetDeltaX));
			pDoc->SetHorizontalScrollPosition(scrollH);
			needScroll = true;
		}
	}

	if (needScroll)
	{
		pDoc->SetScrollPosition(max(0, min(pDoc->GetScrollPosition(), maxScrollV)));
		UpdateScrollBar();
		RenderVisiblePages();
	}
}

void CXiaoGongPDFDlg::DoDataExchange(CDataExchange* pDX)
{
	CDialogEx::DoDataExchange(pDX);
	DDX_Control(pDX, IDC_TAB_CONTROL, m_tabCtrl);
	DDX_Control(pDX, IDC_PDF_VIEW, m_pdfView);
	DDX_Control(pDX, IDC_TOOLBAR, m_toolbar);
	DDX_Control(pDX, IDC_BTN_FIRST, m_btnFirst);
	DDX_Control(pDX, IDC_BTN_LAST, m_btnLast);
	DDX_Control(pDX, IDC_BTN_FULLSCREEN, m_btnFullscreen);
	DDX_Control(pDX, IDC_BTN_ROTATE_LEFT, m_btnRotateLeft);
	DDX_Control(pDX, IDC_BTN_ROTATE_RIGHT, m_btnRotateRight);
	DDX_Control(pDX, IDC_BTN_EDIT, m_btnEdit);
	DDX_Control(pDX, IDC_CHECK_THUMBNAIL, m_btnOutline);
	DDX_Control(pDX, IDC_EDIT_CURRENT, m_editCurrent);
	DDX_Control(pDX, IDC_PAGE_TOTAL, m_pageTotal);
	DDX_Control(pDX, IDC_STATUS_BAR, m_statusBar);

	DDX_Control(pDX, IDC_EDIT_SEARCH, m_editSearch);
	DDX_Control(pDX, IDC_BTN_FIND, m_btnFind);
	DDX_Control(pDX, IDC_BTN_PREV_MATCH, m_btnPrevMatch);
	DDX_Control(pDX, IDC_BTN_NEXT_MATCH, m_btnNextMatch);
}

BEGIN_MESSAGE_MAP(CXiaoGongPDFDlg, CDialogEx)
	ON_WM_SYSCOMMAND()
	ON_WM_CLOSE()
	ON_WM_PAINT()
	ON_WM_QUERYDRAGICON()
	ON_WM_CTLCOLOR()
	ON_WM_ERASEBKGND()
	ON_WM_ACTIVATE()
	ON_WM_SETFOCUS()
	ON_MESSAGE(WM_DPICHANGED, &CXiaoGongPDFDlg::OnDpiChanged)
	ON_COMMAND(ID_MENU_OPEN, &CXiaoGongPDFDlg::onMenuOpen)
	ON_COMMAND(ID_MENU_EXIT, &CXiaoGongPDFDlg::onMenuExit)
	ON_COMMAND(ID_MENU_ABOUT, &CXiaoGongPDFDlg::onMenuAbout)
	ON_COMMAND(ID_MENU_PRINT, &CXiaoGongPDFDlg::onMenuPrint)
	ON_COMMAND(ID_MENU_SET_DEFAULT, &CXiaoGongPDFDlg::onMenuSetDefault)
	ON_COMMAND(ID_MENU_SHORTCUTS, &CXiaoGongPDFDlg::onMenuShortcuts)
	ON_COMMAND(ID_MENU_REGION_CAPTURE, &CXiaoGongPDFDlg::OnMenuRegionCapture)
	ON_COMMAND(ID_MENU_EXPORT_IMAGES, &CXiaoGongPDFDlg::OnMenuExportImages)
	ON_COMMAND(ID_MENU_DOC_PROPERTIES, &CXiaoGongPDFDlg::OnMenuDocProperties)
	ON_COMMAND(ID_MENU_SAVE_PDF, &CXiaoGongPDFDlg::OnMenuSavePdf)
	ON_COMMAND(ID_MENU_SAVE_PDF_AS, &CXiaoGongPDFDlg::OnMenuSavePdfAs)
	ON_COMMAND(ID_MENU_SAVE_SELECTED_PDF, &CXiaoGongPDFDlg::OnMenuSaveSelectedPdf)
	ON_COMMAND_RANGE(ID_MENU_LAYOUT_SINGLE, ID_MENU_LAYOUT_TWO_PAGE, &CXiaoGongPDFDlg::OnMenuPageLayout)
	ON_COMMAND(ID_MENU_ANNOT_HIGHLIGHT, &CXiaoGongPDFDlg::OnMenuAnnotHighlight)
	ON_COMMAND(ID_MENU_ANNOT_UNDERLINE, &CXiaoGongPDFDlg::OnMenuAnnotUnderline)
	ON_COMMAND(ID_MENU_ANNOT_STRIKEOUT, &CXiaoGongPDFDlg::OnMenuAnnotStrikeout)
	ON_COMMAND(ID_MENU_ANNOT_TEXT_NOTE, &CXiaoGongPDFDlg::OnMenuAnnotTextNote)
	ON_COMMAND_RANGE(ID_MENU_READING_NORMAL, ID_MENU_READING_DARK_SOFT, &CXiaoGongPDFDlg::OnReadingMode)
	ON_COMMAND_RANGE(ID_MENU_RECENT_FILE_1, ID_MENU_RECENT_FILE_10, &CXiaoGongPDFDlg::onMenuRecentFile)
	ON_NOTIFY(TVN_SELCHANGED, IDC_OUTLINE_TREE, &CXiaoGongPDFDlg::OnOutlineSelectionChanged)
	ON_NOTIFY(LVN_ITEMCHANGED, IDC_SEARCH_RESULTS_LIST, &CXiaoGongPDFDlg::OnSearchResultSelected)
	ON_NOTIFY(TCN_SELCHANGE, IDC_TAB_CONTROL, &CXiaoGongPDFDlg::OnTabSelChange)
	ON_MESSAGE(WM_TAB_CLOSE_REQUEST, &CXiaoGongPDFDlg::OnTabCloseButton)
	ON_MESSAGE(WM_TAB_REORDER_REQUEST, &CXiaoGongPDFDlg::OnTabReorder)
	ON_MESSAGE(WM_TAB_CONTEXT_MENU, &CXiaoGongPDFDlg::OnTabContextMenu)
	ON_WM_SIZE()
	ON_WM_WINDOWPOSCHANGED()
	ON_MESSAGE(WM_USER + 101, &CXiaoGongPDFDlg::OnOpenInitialFile)
	ON_MESSAGE(WM_PDF_LOAD_COMPLETE, &CXiaoGongPDFDlg::OnPDFLoadComplete)
	ON_MESSAGE(WM_PDF_LOAD_CANCELLED, &CXiaoGongPDFDlg::OnPDFLoadCancelled)
	ON_MESSAGE(WM_SEARCH_COMPLETE, &CXiaoGongPDFDlg::OnSearchComplete)
	ON_MESSAGE(WM_SEARCH_PROGRESS, &CXiaoGongPDFDlg::OnSearchProgress)
	ON_MESSAGE(WM_FILE_CHANGED, &CXiaoGongPDFDlg::OnFileChanged)
	ON_MESSAGE(WM_APPCOMMAND, &CXiaoGongPDFDlg::OnAppCommandMsg)
	ON_WM_TIMER()
	ON_WM_MOUSEWHEEL()
	ON_WM_CAPTURECHANGED()
	ON_BN_CLICKED(IDC_BTN_FIRST, &CXiaoGongPDFDlg::OnBtnFirst)
	ON_BN_CLICKED(IDC_BTN_PREV, &CXiaoGongPDFDlg::OnBtnPrevPage)
	ON_BN_CLICKED(IDC_BTN_NEXT, &CXiaoGongPDFDlg::OnBtnNextPage)
	ON_BN_CLICKED(IDC_BTN_PRINT, &CXiaoGongPDFDlg::onMenuPrint)
	ON_BN_CLICKED(IDC_BTN_SNAPSHOT, &CXiaoGongPDFDlg::OnMenuRegionCapture)
	ON_BN_CLICKED(IDC_BTN_PAGE_LAYOUT, &CXiaoGongPDFDlg::OnBtnPageLayout)
	ON_BN_CLICKED(IDC_BTN_ANNOTATE, &CXiaoGongPDFDlg::OnBtnAnnotate)
	ON_BN_CLICKED(IDC_BTN_OPEN, &CXiaoGongPDFDlg::onMenuOpen)
	ON_BN_CLICKED(IDC_BTN_ZOOM_OUT, &CXiaoGongPDFDlg::OnBtnZoomOut)
	ON_BN_CLICKED(IDC_BTN_FIT_WIDTH, &CXiaoGongPDFDlg::OnBtnFitWidth)
	ON_BN_CLICKED(IDC_BTN_FIT_PAGE, &CXiaoGongPDFDlg::OnBtnToggleFit)
	ON_BN_CLICKED(IDC_BTN_ZOOM_IN, &CXiaoGongPDFDlg::OnBtnZoomIn)
	ON_BN_CLICKED(IDC_BTN_MORE, &CXiaoGongPDFDlg::OnBtnMore)
	ON_BN_CLICKED(IDC_BTN_CLOSE_SEARCH_RESULTS, &CXiaoGongPDFDlg::OnCloseSearchResults)
	ON_BN_CLICKED(IDC_BTN_CLOSE_SEARCH_POPUP, &CXiaoGongPDFDlg::OnCloseSearchPopup)
	ON_BN_CLICKED(IDC_BTN_MINIMIZE, &CXiaoGongPDFDlg::OnBtnMinimize)
	ON_BN_CLICKED(IDC_BTN_MAXIMIZE, &CXiaoGongPDFDlg::OnBtnMaximize)
	ON_BN_CLICKED(IDC_BTN_CLOSE_WINDOW, &CXiaoGongPDFDlg::OnBtnCloseWindow)
	ON_BN_CLICKED(IDC_BTN_LAST, &CXiaoGongPDFDlg::OnBtnLast)
	ON_BN_CLICKED(IDC_BTN_FULLSCREEN, &CXiaoGongPDFDlg::OnBtnFullscreen)
	ON_BN_CLICKED(IDC_BTN_ROTATE_LEFT, &CXiaoGongPDFDlg::OnBtnRotateLeft)
	ON_BN_CLICKED(IDC_BTN_ROTATE_RIGHT, &CXiaoGongPDFDlg::OnBtnRotateRight)
	ON_BN_CLICKED(IDC_BTN_EDIT, &CXiaoGongPDFDlg::OnBtnEdit)
	ON_BN_CLICKED(IDC_BTN_COMPRESS, &CXiaoGongPDFDlg::OnBtnCompress)
	ON_BN_CLICKED(IDC_CHECK_THUMBNAIL, &CXiaoGongPDFDlg::OnCheckThumbnail)
	ON_EN_CHANGE(IDC_EDIT_CURRENT, &CXiaoGongPDFDlg::OnEnChangeEditCurrent)
	ON_EN_KILLFOCUS(IDC_EDIT_CURRENT, &CXiaoGongPDFDlg::OnEditCurrentKillFocus)
	ON_EN_CHANGE(IDC_INLINE_ANNOT_EDIT, &CXiaoGongPDFDlg::OnEnChangeInlineAnnotEdit)
	ON_EN_CHANGE(IDC_EDIT_SEARCH, &CXiaoGongPDFDlg::OnEnChangeEditSearch)
	ON_BN_CLICKED(IDC_BTN_FIND, &CXiaoGongPDFDlg::OnBtnFind)
	ON_BN_CLICKED(IDC_BTN_PREV_MATCH, &CXiaoGongPDFDlg::OnBtnPrevMatch)
	ON_BN_CLICKED(IDC_BTN_NEXT_MATCH, &CXiaoGongPDFDlg::OnBtnNextMatch)
	ON_WM_KEYDOWN()
	ON_WM_GETMINMAXINFO()
	ON_WM_DROPFILES()
	ON_WM_LBUTTONDOWN()
	ON_WM_LBUTTONUP()
	ON_WM_MBUTTONDOWN()
	ON_WM_MBUTTONUP()
	ON_WM_MOUSEMOVE()
	ON_WM_CONTEXTMENU()
	ON_WM_SETCURSOR()
	ON_WM_COPYDATA()
	ON_WM_DESTROY()
	ON_WM_VSCROLL()
	ON_WM_HSCROLL()
END_MESSAGE_MAP()

void CXiaoGongPDFDlg::onMenuOpen()
{
	CFileDialog fileDlg(TRUE, _T("pdf"), NULL,
		OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_ALLOWMULTISELECT | OFN_EXPLORER,
		_T("PDF Files (*.pdf)|*.pdf|All Files (*.*)|*.*||"), this);

	constexpr size_t FILE_DIALOG_BUFFER_CHARS = 128u * 1024u;
	std::vector<TCHAR> fileBuffer(FILE_DIALOG_BUFFER_CHARS, _T('\0'));
	fileDlg.m_ofn.lpstrFile = fileBuffer.data();
	fileDlg.m_ofn.nMaxFile = static_cast<DWORD>(fileBuffer.size());

	if (fileDlg.DoModal() == IDOK)
	{
		std::vector<CString> selectedPaths;
		const TCHAR* pCursor = fileBuffer.data();
		const TCHAR* const pEnd = fileBuffer.data() + fileBuffer.size();

		auto readNextToken = [&](CString& outToken) -> bool
		{
			outToken.Empty();
			if (pCursor >= pEnd || *pCursor == _T('\0'))
				return false;
			const TCHAR* pStart = pCursor;
			while (pCursor < pEnd && *pCursor != _T('\0'))
				++pCursor;
			if (pCursor >= pEnd)
				return false;
			outToken.SetString(pStart, static_cast<int>(pCursor - pStart));
			++pCursor;
			return true;
		};

		CString firstEntry;
		if (readNextToken(firstEntry))
		{
			if (pCursor >= pEnd || *pCursor == _T('\0'))
			{
				selectedPaths.push_back(firstEntry);
			}
			else
			{
				CString dirPrefix = firstEntry;
				if (!dirPrefix.IsEmpty() &&
					dirPrefix[dirPrefix.GetLength() - 1] != _T('\\') &&
					dirPrefix[dirPrefix.GetLength() - 1] != _T('/'))
				{
					dirPrefix += _T('\\');
				}

				CString fileEntry;
				while (readNextToken(fileEntry))
				{
					const bool isAbsolute =
						(fileEntry.GetLength() >= 2 && fileEntry[1] == _T(':')) ||
						(fileEntry.GetLength() >= 2 &&
						 (fileEntry[0] == _T('\\') || fileEntry[0] == _T('/')) &&
						 (fileEntry[1] == _T('\\') || fileEntry[1] == _T('/')));
					selectedPaths.push_back(isAbsolute ? fileEntry : (dirPrefix + fileEntry));
				}
			}
		}

		if (!selectedPaths.empty())
			OpenMultiplePdfFiles(selectedPaths);
	}
}

void CXiaoGongPDFDlg::onMenuExit()
{
	PostMessage(WM_CLOSE);
}

void CXiaoGongPDFDlg::onMenuAbout()
{
	CDialogEx aboutDlg(IDD_ABOUTBOX);
	aboutDlg.DoModal();
}

void CXiaoGongPDFDlg::onMenuSetDefault()
{
	std::vector<TCHAR> pathBuffer(MAX_PATH, _T('\0'));
	DWORD pathLength = 0;
	for (;;)
	{
		pathLength = ::GetModuleFileName(NULL, pathBuffer.data(), static_cast<DWORD>(pathBuffer.size()));
		if (pathLength == 0)
		{
			MessageBox(_T("无法获取程序路径。"), _T("错误"), MB_OK | MB_ICONERROR);
			return;
		}
		if (pathLength < pathBuffer.size())
			break;
		if (pathBuffer.size() >= 32768)
		{
			MessageBox(_T("程序路径过长，无法注册默认应用。"), _T("错误"), MB_OK | MB_ICONERROR);
			return;
		}
		pathBuffer.resize(pathBuffer.size() * 2, _T('\0'));
	}

	CString exePath(pathBuffer.data(), static_cast<int>(pathLength));
	CString commandLine;
	commandLine.Format(_T("\"%s\" \"%%1\""), exePath.GetString());

	HKEY hKey = nullptr;
	LONG result = 0;
	DWORD dwDisposition = 0;
	bool registered = true;

	result = RegCreateKeyEx(HKEY_CURRENT_USER, _T("Software\\Classes\\XiaoGongPDF.Document"), 0, NULL,
		REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hKey, &dwDisposition);
	if (result == ERROR_SUCCESS)
	{
		registered &= RegSetValueEx(hKey, NULL, 0, REG_SZ, (const BYTE*)_T("PDF Document"),
			static_cast<DWORD>((_tcslen(_T("PDF Document")) + 1) * sizeof(TCHAR))) == ERROR_SUCCESS;
		RegCloseKey(hKey);
	}
	else
	{
		registered = false;
	}

	CString iconPath;
	iconPath.Format(_T("\"%s\",0"), exePath.GetString());
	result = RegCreateKeyEx(HKEY_CURRENT_USER, _T("Software\\Classes\\XiaoGongPDF.Document\\DefaultIcon"),
		0, NULL, REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hKey, &dwDisposition);
	if (result == ERROR_SUCCESS)
	{
		registered &= RegSetValueEx(hKey, NULL, 0, REG_SZ, (const BYTE*)(LPCTSTR)iconPath,
			static_cast<DWORD>((iconPath.GetLength() + 1) * sizeof(TCHAR))) == ERROR_SUCCESS;
		RegCloseKey(hKey);
	}
	else
	{
		registered = false;
	}

	result = RegCreateKeyEx(HKEY_CURRENT_USER, _T("Software\\Classes\\XiaoGongPDF.Document\\shell\\open\\command"),
		0, NULL, REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hKey, &dwDisposition);
	if (result == ERROR_SUCCESS)
	{
		registered &= RegSetValueEx(hKey, NULL, 0, REG_SZ, (const BYTE*)(LPCTSTR)commandLine,
			static_cast<DWORD>((commandLine.GetLength() + 1) * sizeof(TCHAR))) == ERROR_SUCCESS;
		RegCloseKey(hKey);
	}
	else
	{
		registered = false;
	}

	CString appName = _T("XiaoGongPDF.exe");
	CString capabilitiesPath;
	capabilitiesPath.Format(_T("Software\\%s\\Capabilities"), appName.GetString());

	result = RegCreateKeyEx(HKEY_CURRENT_USER, capabilitiesPath, 0, NULL,
		REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hKey, &dwDisposition);
	if (result == ERROR_SUCCESS)
	{
		CString appDesc = _T("小龚PDF阅读器");
		registered &= RegSetValueEx(hKey, _T("ApplicationDescription"), 0, REG_SZ,
			(const BYTE*)(LPCTSTR)appDesc,
			static_cast<DWORD>((appDesc.GetLength() + 1) * sizeof(TCHAR))) == ERROR_SUCCESS;
		registered &= RegSetValueEx(hKey, _T("ApplicationName"), 0, REG_SZ,
			(const BYTE*)(LPCTSTR)appDesc,
			static_cast<DWORD>((appDesc.GetLength() + 1) * sizeof(TCHAR))) == ERROR_SUCCESS;
		RegCloseKey(hKey);
	}
	else
	{
		registered = false;
	}

	CString fileAssocPath;
	fileAssocPath.Format(_T("%s\\FileAssociations"), capabilitiesPath.GetString());
	result = RegCreateKeyEx(HKEY_CURRENT_USER, fileAssocPath, 0, NULL,
		REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hKey, &dwDisposition);
	if (result == ERROR_SUCCESS)
	{
		registered &= RegSetValueEx(hKey, _T(".pdf"), 0, REG_SZ, (const BYTE*)_T("XiaoGongPDF.Document"),
			static_cast<DWORD>((_tcslen(_T("XiaoGongPDF.Document")) + 1) * sizeof(TCHAR))) == ERROR_SUCCESS;
		RegCloseKey(hKey);
	}
	else
	{
		registered = false;
	}

	CString regAppsPath = _T("Software\\RegisteredApplications");
	result = RegCreateKeyEx(HKEY_CURRENT_USER, regAppsPath, 0, NULL,
		REG_OPTION_NON_VOLATILE, KEY_WRITE, NULL, &hKey, &dwDisposition);
	if (result == ERROR_SUCCESS)
	{
		CString capabilitiesRegPath;
		capabilitiesRegPath.Format(_T("Software\\%s\\Capabilities"), appName.GetString());
		registered &= RegSetValueEx(hKey, appName, 0, REG_SZ, (const BYTE*)(LPCTSTR)capabilitiesRegPath,
			static_cast<DWORD>((capabilitiesRegPath.GetLength() + 1) * sizeof(TCHAR))) == ERROR_SUCCESS;
		RegCloseKey(hKey);
	}
	else
	{
		registered = false;
	}
	if (!registered)
	{
		MessageBox(_T("注册 PDF 阅读器失败，请检查当前用户的注册表权限。"),
			_T("错误"), MB_OK | MB_ICONERROR);
		return;
	}

	SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, NULL, NULL);

	typedef LONG(WINAPI* RtlGetVersionPtr)(PRTL_OSVERSIONINFOW);
	HMODULE hNtdll = GetModuleHandle(_T("ntdll.dll"));
	if (hNtdll)
	{
		RtlGetVersionPtr RtlGetVersion = reinterpret_cast<RtlGetVersionPtr>(
			GetProcAddress(hNtdll, "RtlGetVersion"));
		if (RtlGetVersion)
		{
			RTL_OSVERSIONINFOW rovi = { 0 };
			rovi.dwOSVersionInfoSize = sizeof(rovi);
			if (RtlGetVersion(&rovi) == 0 && rovi.dwMajorVersion >= 10)
			{
				HINSTANCE hShellRes = ShellExecute(NULL, _T("open"),
					_T("ms-settings:defaultapps"), NULL, NULL, SW_SHOW);
				if (reinterpret_cast<INT_PTR>(hShellRes) <= 32)
				{
					MessageBox(_T("已注册阅读器，但无法打开默认应用设置。请手动在系统设置中选择。"),
						_T("提示"), MB_OK | MB_ICONINFORMATION);
				}
				return;
			}
		}
	}

	MessageBox(_T("阅读器已注册。请在系统的“打开方式”中选择小龚PDF阅读器作为默认应用。"),
		_T("提示"), MB_OK | MB_ICONINFORMATION);
}

void CXiaoGongPDFDlg::onMenuShortcuts()
{
	if (m_shortcutsDialog.GetSafeHwnd() == NULL)
		m_shortcutsDialog.Create(IDD_SHORTCUTS_DIALOG, this);
	m_shortcutsDialog.ShowWindow(SW_SHOW);
	m_shortcutsDialog.SetForegroundWindow();
}

void CXiaoGongPDFDlg::RebuildDpiResources()
{
	if (m_hTitleIcon)
	{
		::DestroyIcon(m_hTitleIcon);
		m_hTitleIcon = nullptr;
	}
	m_hTitleIcon = loadTitleIcon(TitleIconSize());

	m_scrollBarWidth = GetSystemMetricsForDpiCompat(SM_CXVSCROLL, m_dpi);

	LOGFONT lf = {};
	lf.lfHeight = -DpiScalePx(16);
	lf.lfWeight = FW_MEDIUM;
	lf.lfCharSet = DEFAULT_CHARSET;
	lf.lfOutPrecision = OUT_DEFAULT_PRECIS;
	lf.lfClipPrecision = CLIP_DEFAULT_PRECIS;
	lf.lfQuality = CLEARTYPE_QUALITY;
	lf.lfPitchAndFamily = DEFAULT_PITCH | FF_SWISS;
	_tcscpy_s(lf.lfFaceName, _T("微软雅黑"));

	if (m_buttonFont.GetSafeHandle())
		m_buttonFont.DeleteObject();
	m_buttonFont.CreateFontIndirect(&lf);

	if (m_selectionBarFont.GetSafeHandle())
		m_selectionBarFont.DeleteObject();
	m_selectionBarFont.CreateFont(-DpiScalePx(13), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, 0,
		DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑"));

	CWnd* fontControls[] = {
		&m_btnFirst, &m_btnPrevPage, &m_btnNextPage, &m_btnPrint, &m_btnSnapshot,
		&m_btnPageLayout, &m_btnAnnotate, &m_btnOpen, &m_btnZoomOut, &m_btnFitWidth,
		&m_btnFitPage, &m_btnZoomIn, &m_btnMore, &m_btnMinimize, &m_btnMaximize,
		&m_btnCloseWindow, &m_btnLast, &m_btnFullscreen, &m_btnRotateLeft,
		&m_btnRotateRight, &m_btnEdit, &m_btnCompress, &m_btnFind, &m_btnPrevMatch, &m_btnNextMatch,
		&m_editCurrent, &m_pageTotal, &m_editSearch, &m_statusBar, &m_zoomStatus,
		&m_outlineTree, &m_searchResultsHeader, &m_searchResultsList, &m_searchMatchCount
	};
	for (CWnd* pWnd : fontControls)
	{
		if (pWnd && pWnd->GetSafeHwnd())
			pWnd->SetFont(&m_buttonFont, FALSE);
	}

	CCustomButton* allButtons[] = {
		&m_btnOpen, &m_btnZoomOut, &m_btnFitWidth, &m_btnFitPage, &m_btnZoomIn,
		&m_btnMore, &m_btnMinimize, &m_btnMaximize, &m_btnCloseWindow,
		&m_btnFirst, &m_btnPrevPage, &m_btnNextPage, &m_btnLast,
		&m_btnPrint, &m_btnSnapshot, &m_btnPageLayout, &m_btnAnnotate,
		&m_btnFullscreen, &m_btnRotateLeft, &m_btnRotateRight,
		&m_btnEdit, &m_btnCompress, &m_btnOutline, &m_btnFind, &m_btnPrevMatch,
		&m_btnNextMatch, &m_btnCloseSearchPopup, &m_btnCloseSearchResults
	};
	for (CCustomButton* pBtn : allButtons)
	{
		if (pBtn)
			pBtn->OnDpiChanged(m_dpi);
	}

	m_tabCtrl.OnDpiChanged(m_dpi);
	if (m_tabCtrl.GetSafeHwnd())
		m_tabCtrl.SetTabHeight(TitleBarHeight());
	m_pdfView.OnDpiChanged(m_dpi);
	m_pdfVerticalScrollBar.OnDpiChanged(m_dpi);
	m_pdfHorizontalScrollBar.OnDpiChanged(m_dpi);
	m_sidebarHeader.OnDpiChanged(m_dpi);
	m_thumbnailListWnd.OnDpiChanged(m_dpi);
	m_annotListWnd.OnDpiChanged(m_dpi);
	m_areaCapture.OnDpiChanged(m_dpi);
	m_inlineAnnotCtrl.OnDpiChanged(m_dpi);

	if (m_searchResultsList.GetSafeHwnd())
		m_searchResultsList.SetColumnWidth(0, DpiScalePx(58));
}

LRESULT CXiaoGongPDFDlg::OnDpiChanged(WPARAM wParam, LPARAM lParam)
{
	const UINT newDpi = HIWORD(wParam) > 0 ? HIWORD(wParam) : GetDpiForHwnd(GetSafeHwnd());
	const RECT* pSuggestedRect = reinterpret_cast<const RECT*>(lParam);
	const UINT oldDpi = m_dpi > 0 ? m_dpi : XGP_BASE_DPI;

	if (newDpi != oldDpi)
	{
		m_dpi = newDpi;
		if (CPDFDocument* pDoc = GetActiveDocument())
		{
			if (pDoc->IsOpen() && pDoc->GetZoomMode() == ZOOM_CUSTOM && pDoc->GetUniformScale() > 0.0f)
			{
				const float dpiRatio = static_cast<float>(newDpi) / static_cast<float>(oldDpi);
				pDoc->SetUniformScale(pDoc->GetUniformScale() * dpiRatio);
				pDoc->SetScrollPosition(static_cast<int>(std::round(pDoc->GetScrollPosition() * dpiRatio)));
				pDoc->SetHorizontalScrollPosition(
					static_cast<int>(std::round(pDoc->GetHorizontalScrollPosition() * dpiRatio)));
			}
		}
		RebuildDpiResources();
	}

	m_suppressResizeRender = true;
	if (pSuggestedRect && !m_isFullscreen && GetSafeHwnd())
	{
		SetWindowPos(nullptr,
			pSuggestedRect->left,
			pSuggestedRect->top,
			pSuggestedRect->right - pSuggestedRect->left,
			pSuggestedRect->bottom - pSuggestedRect->top,
			SWP_NOZORDER | SWP_NOACTIVATE);
	}
	m_suppressResizeRender = false;
	KillTimer(TIMER_ID_RESIZE_DEBOUNCE);

	if (GetSafeHwnd() && !m_isFullscreen && !IsIconic())
	{
		CRect clientRect;
		GetClientRect(&clientRect);
		SendMessage(WM_SIZE, IsZoomed() ? SIZE_MAXIMIZED : SIZE_RESTORED,
			MAKELPARAM(clientRect.Width(), clientRect.Height()));
	}
	else if (HasActiveOpenDocument())
	{
		PerformResizeRender();
	}
	return 0;
}

BOOL CXiaoGongPDFDlg::OnInitDialog()
{
	CDialogEx::OnInitDialog();
	::SetProp(GetSafeHwnd(), XIAOGONG_MAINWND_PROP, reinterpret_cast<HANDLE>(1));
	m_dpi = GetDpiForHwnd(GetSafeHwnd());

	m_toolbar.ModifyStyle(SS_TYPEMASK, SS_LEFT | WS_CLIPSIBLINGS, SWP_FRAMECHANGED);
	ModifyStyle(0, WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_CLIPCHILDREN);
	ModifyStyle(WS_CAPTION, 0, SWP_FRAMECHANGED);

	BOOL fDisableTransitions = TRUE;
	DwmSetWindowAttribute(GetSafeHwnd(), DWMWA_TRANSITIONS_FORCEDISABLED,
		&fDisableTransitions, sizeof(fDisableTransitions));

	SetIcon(m_hIcon, TRUE);
	SetIcon(m_hIcon, FALSE);

	DWORD style = m_pdfView.GetStyle();
	style = (style & ~SS_TYPEMASK & ~WS_VSCROLL & ~WS_HSCROLL) |
		SS_BITMAP | SS_CENTERIMAGE | SS_NOTIFY;
	::SetWindowLong(m_pdfView.GetSafeHwnd(), GWL_STYLE, style);
	m_pdfView.ModifyStyle(WS_VSCROLL | WS_HSCROLL,
		SS_NOTIFY | SS_CENTERIMAGE | WS_CLIPSIBLINGS);
	m_pdfView.ModifyStyleEx(0, WS_EX_COMPOSITED);
	m_pdfView.Invalidate(FALSE);
	m_pdfView.UpdateWindow();

	const int sbSize = ScrollBarThickness();
	m_pdfView.SetParentDlg(this);
	m_pdfVerticalScrollBar.SetParentDlg(this);
	m_pdfVerticalScrollBar.CreateEx(0, AfxRegisterWndClass(CS_DBLCLKS,
		::LoadCursor(nullptr, IDC_ARROW)), _T("PDF vertical scrollbar"),
		WS_CHILD, CRect(0, 0, sbSize, 100), this, 0);
	m_pdfHorizontalScrollBar.SetParentDlg(this);
	m_pdfHorizontalScrollBar.CreateEx(0, AfxRegisterWndClass(CS_DBLCLKS,
		::LoadCursor(nullptr, IDC_ARROW)), _T("PDF horizontal scrollbar"),
		WS_CHILD, CRect(0, 0, 100, sbSize), this, 0);
	m_pdfScrollCorner.Create(_T(""), WS_CHILD | SS_LEFT,
		CRect(0, 0, sbSize, sbSize), this, 0);

	m_pdfView.ShowScrollBar(SB_VERT, FALSE);
	m_pdfView.ShowScrollBar(SB_HORZ, FALSE);
	m_scrollBarWidth = GetSystemMetricsForDpiCompat(SM_CXVSCROLL, m_dpi);

	if (CWnd* pLegacyThumbList = GetDlgItem(IDC_THUMBNAIL_LIST))
		pLegacyThumbList->ShowWindow(SW_HIDE);
	if (CWnd* pPathStrip = GetDlgItem(IDC_EDIT_FILE_PATH))
		pPathStrip->ShowWindow(SW_HIDE);

	m_sidebarHeader.CreatePanel(this, IDC_SIDEBAR_HEADER);
	m_sidebarHeader.m_onTabSelected = [this](SidebarTabMode tab)
	{
		SwitchSidebarTab(tab, true);
	};
	m_outlineTree.Create(WS_CHILD | WS_TABSTOP | TVS_HASBUTTONS | TVS_HASLINES |
		TVS_LINESATROOT | TVS_SHOWSELALWAYS,
		CRect(0, 0, SidebarBaseWidth(), DpiScalePx(300)), this, IDC_OUTLINE_TREE);
	m_thumbnailListWnd.CreatePanel(this, IDC_SIDEBAR_THUMB_LIST);
	m_thumbnailListWnd.m_queryThumbnailFn = [this](int pageIndex, int maxW, int maxH,
		HBITMAP& outBmp, CSize& outSize, bool renderIfMissing) -> bool
	{
		return QueryOrRenderPageThumbnail(pageIndex, maxW, maxH, outBmp, outSize, renderIfMissing);
	};
	m_thumbnailListWnd.m_onPageSelected = [this](int pageIndex)
	{
		FinishInlineTextAnnot(false);
		GoToPage(pageIndex);
	};
	m_thumbnailListWnd.m_onPageContextMenu = [this](int pageIndex, CPoint screenPt)
	{
		ShowThumbnailContextMenu(pageIndex, screenPt);
	};
	m_annotListWnd.CreatePanel(this, IDC_SIDEBAR_ANNOT_LIST);
	m_annotListWnd.m_onItemClicked = [this](const DocumentAnnotationItem& item)
	{
		NavigateToSidebarAnnotation(item);
	};
	m_annotListWnd.m_onItemDoubleClicked = [this](const DocumentAnnotationItem& item)
	{
		EditSidebarAnnotation(item);
	};
	m_annotListWnd.m_onItemDelete = [this](const DocumentAnnotationItem& item)
	{
		DeleteSidebarAnnotation(item);
	};
	m_annotListWnd.m_onItemContextMenu = [this](const DocumentAnnotationItem& item, CPoint screenPt)
	{
		ShowSidebarAnnotationContextMenu(item, screenPt);
	};

	const int btnH = ToolbarBtnHeight();
	const int titleH = TitleBarHeight();
	const int winBtnW = WinCtrlBtnWidth();

	m_searchResultsHeader.Create(_T("搜索结果"), WS_CHILD | SS_LEFT | SS_CENTERIMAGE,
		CRect(0, 0, DpiScalePx(280), btnH), this, IDC_SEARCH_RESULTS_HEADER);
	m_btnCloseSearchResults.Create(_T("关闭"), WS_CHILD | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_CLOSE_SEARCH_RESULTS);
	m_searchResultsList.Create(WS_CHILD | WS_TABSTOP | WS_BORDER | LVS_REPORT |
		LVS_SINGLESEL | LVS_SHOWSELALWAYS,
		CRect(0, 0, DpiScalePx(300), DpiScalePx(300)), this, IDC_SEARCH_RESULTS_LIST);
	m_searchResultsList.SetExtendedStyle(LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
	m_searchResultsList.InsertColumn(0, _T("页码"), LVCFMT_LEFT, DpiScalePx(58));
	m_searchResultsList.InsertColumn(1, _T("上下文"), LVCFMT_LEFT, DpiScalePx(230));
	m_searchPopup.Create(_T(""), WS_CHILD | WS_CLIPSIBLINGS | WS_BORDER,
		CRect(0, 0, DpiScalePx(430), DpiScalePx(54)), this, IDC_SEARCH_POPUP);
	m_searchMatchCount.Create(_T("0/0"), WS_CHILD | SS_CENTER | SS_CENTERIMAGE,
		CRect(0, 0, DpiScalePx(58), btnH), this, IDC_SEARCH_MATCH_COUNT);
	m_btnCloseSearchPopup.Create(_T("关闭"), WS_CHILD | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_CLOSE_SEARCH_POPUP);

	// 初始化内联文字批注控制器
	{
		CInlineAnnotController::HostCallbacks annotCb;
		annotCb.getActiveDocument = [this]() { return GetActiveDocument(); };
		annotCb.invalidateView = [this]() { InvalidateSelection(); };
		annotCb.renderVisiblePages = [this]() { RenderVisiblePages(); };
		annotCb.onDocumentAnnotationMutated = [this](int pageNumber)
		{
			UpdateDocumentDirtyTitle();
			m_thumbnailListWnd.NotifyPageInvalidated(pageNumber);
			RenderVisiblePages();
			RefreshAnnotationsSidebar();
		};
		annotCb.setStatusMessage = [this](LPCTSTR msg) { SetStatusBarMessage(msg); };
		annotCb.restoreDefaultStatus = [this]() { UpdateStatusBar(); };
		annotCb.setCaretTimer = [this](bool enable)
		{
			if (enable)
				SetTimer(TIMER_ID_ANNOT_CARET, 530, nullptr);
			else
				KillTimer(TIMER_ID_ANNOT_CARET);
		};
		m_inlineAnnotCtrl.Initialize(this, &m_pdfView, IDC_INLINE_ANNOT_EDIT, &m_renderLock, std::move(annotCb));
	}

	m_statusBar.SetWindowText(_T("  就绪"));
	m_statusBar.ModifyStyle(SS_TYPEMASK | WS_BORDER, SS_LEFT | SS_CENTERIMAGE, SWP_FRAMECHANGED);
	m_statusBar.ShowWindow(SW_SHOW);
	m_zoomStatus.Create(_T(""), WS_CHILD | WS_VISIBLE | SS_CENTER | SS_CENTERIMAGE | WS_BORDER,
		CRect(0, 0, ZoomStatusWidth(), StatusBarHeight()), this, IDC_STATUS_ZOOM);

	m_btnOpen.Create(_T("打开"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW,
		CRect(0, 0, DpiScalePx(72), btnH), this, IDC_BTN_OPEN);
	m_btnZoomOut.Create(_T("-"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_ZOOM_OUT);
	m_btnFitWidth.Create(_T("适合宽度"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, DpiScalePx(76), btnH), this, IDC_BTN_FIT_WIDTH);
	m_btnFitPage.Create(_T("适合页面"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, DpiScalePx(76), btnH), this, IDC_BTN_FIT_PAGE);
	m_btnZoomIn.Create(_T("+"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_ZOOM_IN);
	m_btnPrevPage.Create(_T("上一页"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_PREV);
	m_btnNextPage.Create(_T("下一页"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_NEXT);
	m_btnPrint.Create(_T("打印"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_PRINT);
	m_btnSnapshot.Create(_T("截图"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_SNAPSHOT);
	m_btnPageLayout.Create(_T("双页"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_PAGE_LAYOUT);
	m_btnAnnotate.Create(_T("批注"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_ANNOTATE);
	m_btnCompress.Create(_T("压缩"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_COMPRESS);
	for (auto& divider : m_toolbarDividers)
	{
		divider.Create(_T(""), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | SS_ETCHEDVERT,
			CRect(0, 0, 2, DpiScalePx(24)), this);
	}
	m_btnMore.Create(_T("更多"), WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW,
		CRect(0, 0, btnH, btnH), this, IDC_BTN_MORE);
	m_btnMinimize.Create(_T("最小化"), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
		CRect(0, 0, winBtnW, titleH), this, IDC_BTN_MINIMIZE);
	m_btnMaximize.Create(_T("最大化"), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
		CRect(0, 0, winBtnW, titleH), this, IDC_BTN_MAXIMIZE);
	m_btnCloseWindow.Create(_T("关闭"), WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
		CRect(0, 0, winBtnW, titleH), this, IDC_BTN_CLOSE_WINDOW);
	m_btnMinimize.SetWindowControlStyle();
	m_btnMaximize.SetWindowControlStyle();
	m_btnCloseWindow.SetWindowControlStyle(true);
	InitializeToolbar();

	m_editSearch.ShowWindow(SW_HIDE);
	m_searchPopup.ShowWindow(SW_HIDE);
	m_searchMatchCount.ShowWindow(SW_HIDE);
	m_btnPrevMatch.ShowWindow(SW_HIDE);
	m_btnNextMatch.ShowWindow(SW_HIDE);
	m_btnCloseSearchPopup.ShowWindow(SW_HIDE);
	m_btnFitWidth.ShowWindow(SW_HIDE);
	m_btnRotateLeft.ShowWindow(SW_HIDE);

	m_btnCloseSearchPopup.SetIconGlyph(0xE8BB);
	m_btnCloseSearchPopup.SetToolTipText(_T("关闭查询"));
	m_btnCloseSearchPopup.SetColors(RGB(255, 255, 255), RGB(232, 241, 252), RGB(211, 229, 250));
	m_btnCloseSearchResults.SetIconGlyph(0xE8BB);
	m_btnCloseSearchResults.SetToolTipText(_T("关闭搜索结果"));
	m_btnCloseSearchResults.SetColors(RGB(255, 255, 255), RGB(232, 241, 252), RGB(211, 229, 250));

	m_btnOutline.SetWindowText(_T("侧栏"));

	InitializeTabControl();
	RebuildDpiResources();

	DragAcceptFiles(TRUE);
	SetTimer(TIMER_ID_INACTIVE_CACHE_TRIM, INACTIVE_CHECK_INTERVAL_MS, nullptr);

	PostMessage(WM_USER + 101, 0, 0);

	const COLORREF normal = RGB(255, 255, 255);
	const COLORREF hover = RGB(232, 241, 252);
	const COLORREF pressed = RGB(211, 229, 250);
	m_btnOpen.SetColors(normal, hover, pressed);
	m_btnZoomOut.SetColors(normal, hover, pressed);
	m_btnFitWidth.SetColors(normal, hover, pressed);
	m_btnFitPage.SetColors(normal, hover, pressed);
	m_btnZoomIn.SetColors(normal, hover, pressed);
	m_btnMore.SetColors(RGB(240, 244, 248), RGB(224, 231, 238), RGB(207, 218, 228));
	m_btnOutline.SetColors(normal, hover, pressed);
	m_btnMinimize.SetColors(RGB(240, 244, 248), RGB(224, 231, 238), RGB(207, 218, 228));
	m_btnMaximize.SetColors(RGB(240, 244, 248), RGB(224, 231, 238), RGB(207, 218, 228));
	m_btnCloseWindow.SetColors(RGB(240, 244, 248), RGB(232, 38, 51), RGB(192, 25, 38));
	m_btnMinimize.SetTextColor(RGB(38, 45, 53));
	m_btnMaximize.SetTextColor(RGB(38, 45, 53));
	m_btnCloseWindow.SetTextColor(RGB(38, 45, 53));
	m_btnFirst.SetColors(normal, hover, pressed);
	m_btnLast.SetColors(normal, hover, pressed);
	m_btnFullscreen.SetColors(normal, hover, pressed);
	m_btnRotateLeft.SetColors(normal, hover, pressed);
	m_btnRotateRight.SetColors(normal, hover, pressed);
	m_btnEdit.SetColors(normal, hover, pressed);
	m_btnCompress.SetColors(normal, hover, pressed);
	m_btnSnapshot.SetColors(normal, hover, pressed);
	m_btnPageLayout.SetColors(normal, hover, pressed);
	m_btnAnnotate.SetColors(normal, hover, pressed);
	m_btnFind.SetColors(normal, hover, pressed);
	m_btnPrevMatch.SetColors(normal, hover, pressed);
	m_btnNextMatch.SetColors(normal, hover, pressed);

	m_btnFirst.SetTextColor(RGB(32, 33, 36));
	m_btnOpen.SetTextColor(RGB(26, 45, 65));
	m_btnLast.SetTextColor(RGB(32, 33, 36));
	m_btnFullscreen.SetTextColor(RGB(32, 33, 36));
	m_btnRotateLeft.SetTextColor(RGB(32, 33, 36));
	m_btnRotateRight.SetTextColor(RGB(32, 33, 36));
	m_btnEdit.SetTextColor(RGB(32, 33, 36));
	m_btnCompress.SetTextColor(RGB(32, 33, 36));
	m_btnSnapshot.SetTextColor(RGB(32, 33, 36));
	m_btnPageLayout.SetTextColor(RGB(32, 33, 36));
	m_btnAnnotate.SetTextColor(RGB(32, 33, 36));
	m_btnFind.SetTextColor(RGB(32, 33, 36));
	m_btnPrevMatch.SetTextColor(RGB(32, 33, 36));
	m_btnNextMatch.SetTextColor(RGB(32, 33, 36));

	const int savedMode = static_cast<int>(AfxGetApp()->GetProfileInt(_T("Appearance"), _T("ReadingMode"), 0));
	ApplyReadingMode(savedMode >= READING_NORMAL && savedMode <= READING_DARK_SOFT ?
		static_cast<ReadingMode>(savedMode) : READING_NORMAL);
	RestoreWindowPlacementState();

	const UINT postPlacementDpi = GetDpiForHwnd(GetSafeHwnd());
	if (postPlacementDpi != m_dpi)
	{
		m_dpi = postPlacementDpi;
		RebuildDpiResources();
	}

	CRect clientRect;
	GetClientRect(&clientRect);
	PostMessage(WM_SIZE, IsZoomed() ? SIZE_MAXIMIZED : SIZE_RESTORED,
		MAKELPARAM(clientRect.Width(), clientRect.Height()));
	FocusPdfView();
	return FALSE;
}

void CXiaoGongPDFDlg::OnSysCommand(UINT nID, LPARAM lParam)
{
	CDialogEx::OnSysCommand(nID, lParam);
}

void CXiaoGongPDFDlg::OnPaint()
{
	if (IsIconic())
	{
		CPaintDC dc(this);
		SendMessage(WM_ICONERASEBKGND, reinterpret_cast<WPARAM>(dc.GetSafeHdc()), 0);
		int cxIcon = GetSystemMetricsForDpiCompat(SM_CXICON, m_dpi);
		int cyIcon = GetSystemMetricsForDpiCompat(SM_CYICON, m_dpi);
		CRect rect;
		GetClientRect(&rect);
		int x = (rect.Width() - cxIcon + 1) / 2;
		int y = (rect.Height() - cyIcon + 1) / 2;
		dc.DrawIcon(x, y, m_hIcon);
	}
	else
	{
		CDialogEx::OnPaint();
		const bool dark = IsDarkReadingMode(m_readingMode);
		const int titleH = TitleBarHeight();
		const int iconAreaW = TitleIconAreaWidth();
		const int iconSz = TitleIconSize();

		if (!m_isFullscreen)
		{
			CDC* pTitleDC = GetDC();
			if (pTitleDC)
			{
				pTitleDC->FillSolidRect(0, 0, iconAreaW, titleH,
					dark ? RGB(36, 39, 43) : RGB(230, 238, 253));
				::DrawIconEx(pTitleDC->GetSafeHdc(),
					(iconAreaW - iconSz) / 2,
					(titleH - iconSz) / 2,
					m_hTitleIcon ? m_hTitleIcon : m_hIcon,
					iconSz, iconSz, 0, nullptr, DI_NORMAL);
				ReleaseDC(pTitleDC);
			}

			if (m_toolbar.GetSafeHwnd())
			{
				CRect toolbarRect;
				m_toolbar.GetWindowRect(&toolbarRect);
				ScreenToClient(&toolbarRect);

				CDC* pDC = GetDC();
				if (pDC)
				{
					CPen pen(PS_SOLID, 1, dark ? RGB(65, 68, 72) : RGB(212, 224, 246));
					CPen* pOldPen = pDC->SelectObject(&pen);
					pDC->MoveTo(toolbarRect.left, toolbarRect.bottom);
					pDC->LineTo(toolbarRect.right, toolbarRect.bottom);
					pDC->SelectObject(pOldPen);
					ReleaseDC(pDC);
				}
			}
		}
	}
}

BOOL CXiaoGongPDFDlg::OnEraseBkgnd(CDC* pDC)
{
	CRect rect;
	GetClientRect(&rect);
	const bool dark = IsDarkReadingMode(m_readingMode);
	const int titleH = TitleBarHeight();
	const int toolbarH = ToolbarHeight();

	CBrush brush(ViewBgColor());
	pDC->FillRect(&rect, &brush);
	if (!m_isFullscreen)
	{
		pDC->FillSolidRect(0, 0, rect.Width(), titleH,
			dark ? RGB(36, 39, 43) : RGB(230, 238, 253));
		pDC->FillSolidRect(0, titleH, rect.Width(), toolbarH,
			dark ? RGB(39, 43, 47) : RGB(255, 255, 255));
	}

	return TRUE;
}

void CXiaoGongPDFDlg::OnActivate(UINT nState, CWnd* pWndOther, BOOL bMinimized)
{
	if (nState == WA_INACTIVE)
	{
		const HWND hFocus = ::GetFocus();
		m_lastActiveFocusHwnd = (hFocus && GetSafeHwnd() && ::IsChild(GetSafeHwnd(), hFocus)) ?
			hFocus : nullptr;
	}

	CDialogEx::OnActivate(nState, pWndOther, bMinimized);

	if (nState != WA_INACTIVE && !bMinimized)
	{
		RestorePreferredFocus();
		m_lastActiveFocusHwnd = nullptr;
	}
}

void CXiaoGongPDFDlg::OnSetFocus(CWnd* /*pOldWnd*/)
{
	RestorePreferredFocus();
}

HBRUSH CXiaoGongPDFDlg::OnCtlColor(CDC* pDC, CWnd* pWnd, UINT nCtlColor)
{
	HBRUSH hbr = CDialogEx::OnCtlColor(pDC, pWnd, nCtlColor);
	const bool dark = IsDarkReadingMode(m_readingMode);
	const COLORREF toolbar = dark ? RGB(39, 43, 47) : RGB(255, 255, 255);
	const COLORREF text = dark ? RGB(226, 231, 235) : RGB(32, 33, 36);

	if (pWnd->GetSafeHwnd() == m_tabCtrl.GetSafeHwnd())
	{
		pDC->SetBkColor(dark ? RGB(36, 39, 43) : RGB(230, 238, 253));
		return m_whiteBrush;
	}
	if (pWnd->GetSafeHwnd() == m_pdfScrollCorner.GetSafeHwnd())
	{
		pDC->SetBkColor(toolbar);
		return m_toolbarBrush;
	}
	if (pWnd->GetSafeHwnd() == m_statusBar.GetSafeHwnd() ||
		pWnd->GetSafeHwnd() == m_zoomStatus.GetSafeHwnd())
	{
		pDC->SetBkColor(toolbar);
		pDC->SetTextColor(dark ? text : RGB(75, 88, 102));
		return m_toolbarBrush;
	}
	if (pWnd->GetSafeHwnd() == m_searchPopup.GetSafeHwnd())
	{
		return m_searchPopupBrush;
	}
	if (pWnd->GetSafeHwnd() == m_searchMatchCount.GetSafeHwnd())
	{
		const COLORREF popupBg = dark ? RGB(50, 54, 58) : RGB(255, 255, 255);
		pDC->SetBkColor(popupBg);
		pDC->SetTextColor(dark ? RGB(180, 185, 190) : RGB(75, 88, 102));
		return m_searchPopupBrush;
	}
	if (pWnd->GetSafeHwnd() == m_searchResultsHeader.GetSafeHwnd())
	{
		pDC->SetBkColor(toolbar);
		pDC->SetTextColor(text);
		return m_toolbarBrush;
	}
	if (pWnd->GetSafeHwnd() == m_toolbar.GetSafeHwnd())
	{
		pDC->SetBkColor(toolbar);
		return m_toolbarBrush;
	}
	if (pWnd->GetSafeHwnd() == m_pageTotal.GetSafeHwnd())
	{
		pDC->SetBkColor(toolbar);
		pDC->SetTextColor(text);
		return m_toolbarBrush;
	}

	if (nCtlColor == CTLCOLOR_EDIT &&
		(pWnd->GetSafeHwnd() == m_editCurrent.GetSafeHwnd() ||
		 pWnd->GetSafeHwnd() == m_editSearch.GetSafeHwnd()))
	{
		const bool searchEdit = pWnd->GetSafeHwnd() == m_editSearch.GetSafeHwnd();
		const COLORREF editBg = searchEdit ? (dark ? RGB(50, 54, 58) : RGB(255, 255, 255)) : toolbar;
		pDC->SetBkColor(editBg);
		pDC->SetTextColor(text);
		if (searchEdit)
			return m_searchPopupBrush;
		return m_toolbarBrush;
	}

	return hbr;
}

HCURSOR CXiaoGongPDFDlg::OnQueryDragIcon()
{
	return static_cast<HCURSOR>(m_hIcon);
}

// ============================================================================
// 统一的页面跳转与阅读位置历史栈（后退 / 前进）
// ============================================================================
bool CXiaoGongPDFDlg::CaptureCurrentReadingHistoryEntry(ReadingHistoryEntry& outEntry) const
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen())
		return false;

	const int totalPages = pDoc->GetTotalPages();
	const int curPage = pDoc->GetCurrentPage();
	if (totalPages <= 0 || curPage < 0 || curPage >= totalPages)
		return false;

	const int scrollY = pDoc->GetScrollPosition();
	const int scrollX = pDoc->GetHorizontalScrollPosition();
	outEntry = ReadingHistoryEntry{};
	outEntry.pageNumber = curPage;
	outEntry.rawScrollY = max(0, scrollY);
	outEntry.rawScrollX = max(0, scrollX);
	outEntry.capturedScale = pDoc->GetUniformScale();

	const auto& rowTops = m_layoutEngine.GetPageRowTops();
	const auto& rowHeights = m_layoutEngine.GetPageRowHeights();
	if (curPage < static_cast<int>(rowTops.size()) &&
		curPage < static_cast<int>(rowHeights.size()) &&
		rowHeights[curPage] > 0)
	{
		const int rowTop = rowTops[curPage];
		const int rowHeight = rowHeights[curPage];
		outEntry.pageOffsetRatioY = static_cast<float>(scrollY - rowTop) /
			static_cast<float>(rowHeight);
	}

	const int totalScrollW = m_layoutEngine.GetTotalScrollWidth();
	if (totalScrollW > 0)
	{
		outEntry.pageOffsetRatioX = static_cast<float>(scrollX) /
			static_cast<float>(totalScrollW);
	}
	return true;
}

void CXiaoGongPDFDlg::CommitNavigationHistoryIfMoved(
	const ReadingHistoryEntry& beforeEntry, int minPixelDelta)
{
	if (m_isRestoringNavHistory)
		return;
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || beforeEntry.pageNumber < 0)
		return;

	if (pDoc->GetCurrentPage() != beforeEntry.pageNumber ||
		abs(pDoc->GetScrollPosition() - beforeEntry.rawScrollY) >= DpiScalePx(minPixelDelta))
	{
		pDoc->PushNavigationPoint(beforeEntry);
	}
}

bool CXiaoGongPDFDlg::ApplyReadingHistoryEntry(const ReadingHistoryEntry& entry)
{
	CPDFDocument* pDoc = GetActiveDocument();
	const auto& pageYPositions = m_layoutEngine.GetPageYPositions();
	const auto& pageHeights = m_layoutEngine.GetPageHeights();
	const auto& rowTops = m_layoutEngine.GetPageRowTops();
	const auto& rowHeights = m_layoutEngine.GetPageRowHeights();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0 || pageYPositions.empty())
		return false;

	FinishInlineTextAnnot(false);
	ClearActiveCaptureRect();

	const int totalPages = pDoc->GetTotalPages();
	const int targetPage = max(0, min(entry.pageNumber, totalPages - 1));
	m_isRestoringNavHistory = true;
	pDoc->SetCurrentPage(targetPage);

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	const int viewH = max(1, viewRect.Height());
	const int viewW = max(1, viewRect.Width());
	const int maxScrollV = max(0, m_layoutEngine.GetTotalScrollHeight() - viewH);
	const float uniformScale = pDoc->GetUniformScale();

	int targetScrollY = entry.rawScrollY;
	if (entry.capturedScale <= 0.0f || fabs(uniformScale - entry.capturedScale) >= 0.0005f)
	{
		if (targetPage < static_cast<int>(rowTops.size()) &&
			targetPage < static_cast<int>(rowHeights.size()))
		{
			targetScrollY = rowTops[targetPage] +
				static_cast<int>(std::round(entry.pageOffsetRatioY * rowHeights[targetPage]));
		}
		else if (targetPage < static_cast<int>(pageYPositions.size()))
		{
			targetScrollY = pageYPositions[targetPage];
		}
	}
	pDoc->SetScrollPosition(max(0, min(targetScrollY, maxScrollV)));

	const int horizContentWidth = GetVisibleHorizontalContentWidth(viewH);
	const int maxScrollH = max(0, horizContentWidth - viewW);
	if (maxScrollH > 0)
	{
		int targetScrollX = entry.rawScrollX;
		if (entry.capturedScale <= 0.0f || fabs(uniformScale - entry.capturedScale) >= 0.0005f)
		{
			targetScrollX = static_cast<int>(std::round(
				entry.pageOffsetRatioX * m_layoutEngine.GetTotalScrollWidth()));
		}
		pDoc->SetHorizontalScrollPosition(max(0, min(targetScrollX, maxScrollH)));
	}
	else
	{
		pDoc->SetHorizontalScrollPosition(0);
	}
	m_panOffset = CPoint(0, 0);

	UpdateScrollBar();
	RenderVisiblePages();
	if (targetPage < static_cast<int>(pageYPositions.size()) &&
		targetPage < static_cast<int>(pageHeights.size()))
	{
		const int pTop = pageYPositions[targetPage];
		const int pBottom = pTop + pageHeights[targetPage];
		const int curScrollY = pDoc->GetScrollPosition();
		if (pBottom >= curScrollY && pTop <= curScrollY + viewH)
			pDoc->SetCurrentPage(targetPage);
	}
	UpdatePageControls();
	m_thumbnailListWnd.SetCurrentPage(pDoc->GetCurrentPage(), true);
	m_isRestoringNavHistory = false;
	return true;
}

bool CXiaoGongPDFDlg::NavigateReadingHistoryBack()
{
	CPDFDocument* pDoc = GetActiveDocument();
	ReadingHistoryEntry currentEntry;
	if (!pDoc || !pDoc->IsOpen() || !CaptureCurrentReadingHistoryEntry(currentEntry))
		return false;

	ReadingHistoryEntry targetEntry;
	if (!pDoc->PopBackNavigation(currentEntry, targetEntry))
	{
		SetStatusBarMessage(_T("没有可返回的上一阅读位置"));
		return false;
	}

	if (!ApplyReadingHistoryEntry(targetEntry))
		return false;

	CString tip;
	tip.Format(_T("已返回上一阅读位置（第 %d 页）"), pDoc->GetCurrentPage() + 1);
	SetStatusBarMessage(tip);
	return true;
}

bool CXiaoGongPDFDlg::NavigateReadingHistoryForward()
{
	CPDFDocument* pDoc = GetActiveDocument();
	ReadingHistoryEntry currentEntry;
	if (!pDoc || !pDoc->IsOpen() || !CaptureCurrentReadingHistoryEntry(currentEntry))
		return false;

	ReadingHistoryEntry targetEntry;
	if (!pDoc->PopForwardNavigation(currentEntry, targetEntry))
	{
		SetStatusBarMessage(_T("没有可前进的下一阅读位置"));
		return false;
	}

	if (!ApplyReadingHistoryEntry(targetEntry))
		return false;

	CString tip;
	tip.Format(_T("已前进到下一阅读位置（第 %d 页）"), pDoc->GetCurrentPage() + 1);
	SetStatusBarMessage(tip);
	return true;
}

LRESULT CXiaoGongPDFDlg::OnAppCommandMsg(WPARAM wParam, LPARAM lParam)
{
	if (HasActiveOpenDocument() && !IsEditControlFocused() && !m_inlineAnnotCtrl.IsActive())
	{
		const short cmd = GET_APPCOMMAND_LPARAM(lParam);
		if (cmd == APPCOMMAND_BROWSER_BACKWARD)
		{
			NavigateReadingHistoryBack();
			return TRUE;
		}
		if (cmd == APPCOMMAND_BROWSER_FORWARD)
		{
			NavigateReadingHistoryForward();
			return TRUE;
		}
	}
	return DefWindowProc(WM_APPCOMMAND, wParam, lParam);
}

void CXiaoGongPDFDlg::GoToPage(int pageNumber, bool recordHistory)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pageNumber < 0 || pageNumber >= pDoc->GetTotalPages())
		return;

	ReadingHistoryEntry beforeEntry;
	const bool hadBefore = recordHistory && CaptureCurrentReadingHistoryEntry(beforeEntry);

	ClearActiveCaptureRect();
	pDoc->SetCurrentPage(pageNumber);

	const auto& pageYPositions = m_layoutEngine.GetPageYPositions();
	const auto& rowTops = m_layoutEngine.GetPageRowTops();
	if (!pageYPositions.empty() && pageNumber < static_cast<int>(pageYPositions.size()))
	{
		const int rowTop = (pageNumber < static_cast<int>(rowTops.size())) ?
			rowTops[pageNumber] : pageYPositions[pageNumber];
		CRect viewRect;
		m_pdfView.GetClientRect(&viewRect);
		const int maxScroll = max(0, m_layoutEngine.GetTotalScrollHeight() - viewRect.Height());
		pDoc->SetScrollPosition(max(0, min(rowTop, maxScroll)));

		UpdateScrollBar();
		RenderVisiblePages();
		UpdatePageControls();
	}
	m_thumbnailListWnd.SetCurrentPage(pDoc->GetCurrentPage(), true);

	if (hadBefore)
		CommitNavigationHistoryIfMoved(beforeEntry);
}

LRESULT CXiaoGongPDFDlg::OnOpenInitialFile(WPARAM, LPARAM)
{
	if (!m_sessionRestoreStarted)
	{
		m_sessionRestoreStarted = true;
		RestoreOpenTabs();
	}
	OpenNextRestoredTab();
	return 0;
}

void CXiaoGongPDFDlg::OnTimer(UINT_PTR nIDEvent)
{
	if (nIDEvent == TIMER_ID_RESIZE_DEBOUNCE)
	{
		KillTimer(TIMER_ID_RESIZE_DEBOUNCE);
		if (HasActiveOpenDocument())
			PerformResizeRender();
		return;
	}
	if (nIDEvent == TIMER_ID_PAGE_PREFETCH)
	{
		KillTimer(TIMER_ID_PAGE_PREFETCH);
		PrefetchNearbyPages();
		return;
	}
	if (nIDEvent == TIMER_ID_ANNOT_CARET)
	{
		if (!m_inlineAnnotCtrl.IsVisible(GetActiveDocument()))
		{
			KillTimer(TIMER_ID_ANNOT_CARET);
			return;
		}
		m_inlineAnnotCtrl.ToggleCaretBlink();
		return;
	}
	if (nIDEvent == TIMER_ID_INACTIVE_CACHE_TRIM)
	{
		TrimIdleInactiveDocuments();
		return;
	}

	CDialogEx::OnTimer(nIDEvent);
}

void CXiaoGongPDFDlg::PerformResizeRender()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetCurrentPage() < 0)
		return;

	ClearActiveCaptureRect();

	const ZoomMode zMode = pDoc->GetZoomMode();
	const bool recalcScale = (zMode == ZOOM_FIT_WIDTH || zMode == ZOOM_FIT_PAGE);
	const int prevTotalH = m_layoutEngine.GetTotalScrollHeight();
	const float scrollRatio = (recalcScale && prevTotalH > 0) ?
		static_cast<float>(pDoc->GetScrollPosition()) / prevTotalH : -1.0f;
	CalculatePagePositions(recalcScale);
	const int nextTotalH = m_layoutEngine.GetTotalScrollHeight();
	if (scrollRatio >= 0.0f && nextTotalH > 0)
		pDoc->SetScrollPosition(static_cast<int>(scrollRatio * nextTotalH));
	UpdateScrollBar();
	RenderVisiblePages();

	m_lastResizeRenderTick = GetTickCount64();
	UpdateZoomStatus();
}

void CXiaoGongPDFDlg::layoutToolbar(int cx)
{
	if (!m_toolbar.GetSafeHwnd() || !m_btnOpen.GetSafeHwnd() || cx <= 0)
		return;

	auto S = [this](int px) { return DpiScalePx(px); };

	const int TOOLBAR_HEIGHT = ToolbarHeight();
	const int TAB_HEIGHT = TitleBarHeight();
	const int BTN_HEIGHT = ToolbarBtnHeight();
	const int btnY = TAB_HEIGHT + (TOOLBAR_HEIGHT - BTN_HEIGHT) / 2;

	m_toolbar.MoveWindow(0, TAB_HEIGHT, cx, TOOLBAR_HEIGHT);

	int textHeight = S(20);
	int digitSampleWidth = S(18);
	int totalTextWidth = S(28);
	{
		CClientDC dc(this);
		CFont* pOldFont = m_buttonFont.GetSafeHandle() ? dc.SelectObject(&m_buttonFont) : nullptr;

		TEXTMETRIC tm = {};
		if (dc.GetTextMetrics(&tm) && tm.tmHeight > 0)
			textHeight = tm.tmHeight;

		const CPDFDocument* pDoc = GetActiveDocument();
		int maxPages = max(1, pDoc ? pDoc->GetTotalPages() : 1);
		int digits = 0;
		while (maxPages > 0)
		{
			++digits;
			maxPages /= 10;
		}
		CString sampleDigits(_T('8'), max(2, digits));
		digitSampleWidth = dc.GetTextExtent(sampleDigits).cx;

		CString totalText;
		m_pageTotal.GetWindowText(totalText);
		if (totalText.IsEmpty())
			totalText = _T("/ 0");
		totalTextWidth = dc.GetTextExtent(totalText).cx;

		if (pOldFont)
			dc.SelectObject(pOldFont);
	}

	const DWORD editExStyle = m_editCurrent.GetSafeHwnd() ? m_editCurrent.GetExStyle() : 0;
	const int borderX = (editExStyle & WS_EX_CLIENTEDGE) ?
		2 * GetSystemMetricsForDpiCompat(SM_CXEDGE, m_dpi) :
		2 * GetSystemMetricsForDpiCompat(SM_CXBORDER, m_dpi);
	const int borderY = (editExStyle & WS_EX_CLIENTEDGE) ?
		2 * GetSystemMetricsForDpiCompat(SM_CYEDGE, m_dpi) :
		2 * GetSystemMetricsForDpiCompat(SM_CYBORDER, m_dpi);
	const int editHeight = min(BTN_HEIGHT, max(S(24), textHeight + borderY + S(2)));
	const int editY = btnY + (BTN_HEIGHT - editHeight) / 2;

	const int normPageWidth = max(S(42), digitSampleWidth + borderX + S(12));
	const int normTotalWidth = max(S(40), totalTextWidth + S(8));
	const int normInnerGap = S(6);
	const int normIconW = S(34);
	const int normBtnGap = S(5);
	const int normGroupGap = S(14);
	const int normSideMargin = S(16);
	const int normCenterWidth = 2 * normIconW + 2 * normBtnGap + normPageWidth + normInnerGap + normTotalWidth;
	const int normCenterLeft = (cx - normCenterWidth) / 2;
	const int normCenterRight = normCenterLeft + normCenterWidth;
	const int normLeftBudget = normCenterLeft - normSideMargin - normSideMargin;
	const int normRightBudget = (cx - normSideMargin) - (normCenterRight + normSideMargin);
	const int normFullLeftWidth = 3 * S(82) + 2 * normGroupGap;
	const int normFullRightWidth = (normIconW + normBtnGap + normIconW + normBtnGap + S(68)) +
		normGroupGap + normIconW + normGroupGap + normIconW + normGroupGap + normIconW +
		normGroupGap + normIconW + normGroupGap + normIconW + normGroupGap + normIconW +
		normGroupGap + normIconW +
		normGroupGap + (normIconW + normBtnGap + normIconW) + normGroupGap + normIconW +
		normGroupGap + S(76);
	const bool compact = (normLeftBudget < normFullLeftWidth || normRightBudget < normFullRightWidth);

	const int sideMargin = S(compact ? 12 : 16);
	const int minCenterGap = S(compact ? 12 : 16);
	const int iconWidth = S(compact ? 30 : 34);
	const int gap = S(compact ? 4 : 5);
	const int actionTextWidth = S(compact ? 72 : 82);
	const int fitWidth = S(compact ? 58 : 68);
	const int moreTextWidth = S(compact ? 68 : 76);
	const int pageWidth = compact ? max(S(38), digitSampleWidth + borderX + S(10)) : normPageWidth;
	const int totalWidth = compact ? max(S(36), totalTextWidth + S(6)) : normTotalWidth;
	const int innerPageGap = compact ? S(4) : normInnerGap;

	int groupGap = S(compact ? 8 : 14);
	if (!compact && normRightBudget > normFullRightWidth)
	{
		groupGap = min(S(24), S(14) + (normRightBudget - normFullRightWidth) / 12);
	}

	const int centerWidth = 2 * iconWidth + 2 * gap + pageWidth + innerPageGap + totalWidth;
	const int centerLeft = max(S(4), (cx - centerWidth) / 2);
	const int centerRight = centerLeft + centerWidth;

	const bool showCenter = (cx >= centerWidth + S(8));
	m_btnPrevPage.ShowWindow(showCenter ? SW_SHOW : SW_HIDE);
	m_editCurrent.ShowWindow(showCenter ? SW_SHOW : SW_HIDE);
	m_pageTotal.ShowWindow(showCenter ? SW_SHOW : SW_HIDE);
	m_btnNextPage.ShowWindow(showCenter ? SW_SHOW : SW_HIDE);
	if (showCenter)
	{
		int cxPos = centerLeft;
		m_btnPrevPage.MoveWindow(cxPos, btnY, iconWidth, BTN_HEIGHT);
		cxPos += iconWidth + gap;
		m_editCurrent.MoveWindow(cxPos, editY, pageWidth, editHeight);
		cxPos += pageWidth + innerPageGap;
		m_pageTotal.MoveWindow(cxPos, btnY, totalWidth, BTN_HEIGHT);
		cxPos += totalWidth + gap;
		m_btnNextPage.MoveWindow(cxPos, btnY, iconWidth, BTN_HEIGHT);
	}

	const int leftBudget = max(0, centerLeft - sideMargin - minCenterGap);
	const int rightBudget = max(0, (cx - sideMargin) - (centerRight + minCenterGap));

	const int divTopOffset = S(5);
	const int divHeight = max(S(16), BTN_HEIGHT - divTopOffset * 2);
	int dividerIndex = 0;
	auto placeDivider = [&](int divX)
	{
		if (dividerIndex < static_cast<int>(_countof(m_toolbarDividers)))
		{
			m_toolbarDividers[dividerIndex].MoveWindow(
				divX + (groupGap - 2) / 2, btnY + divTopOffset, 2, divHeight);
			m_toolbarDividers[dividerIndex].ShowWindow(SW_SHOW);
			++dividerIndex;
		}
	};

	bool showOpen = true;
	bool showOutline = true;
	bool showFind = true;
	bool leftIconAndText = true;
	auto calcLeftWidth = [&]() -> int
	{
		const int count = (showOpen ? 1 : 0) + (showOutline ? 1 : 0) + (showFind ? 1 : 0);
		if (count == 0)
			return 0;
		const int btnW = leftIconAndText ? actionTextWidth : iconWidth;
		return count * btnW + (count - 1) * groupGap;
	};
	if (calcLeftWidth() > leftBudget)
		leftIconAndText = false;
	if (calcLeftWidth() > leftBudget)
		showFind = false;
	if (calcLeftWidth() > leftBudget)
		showOutline = false;
	if (calcLeftWidth() > leftBudget)
		showOpen = false;

	m_btnOpen.SetIconAndText(leftIconAndText);
	m_btnOutline.SetIconAndText(leftIconAndText);
	m_btnFind.SetIconAndText(leftIconAndText);
	m_btnOpen.ShowWindow(showOpen ? SW_SHOW : SW_HIDE);
	m_btnOutline.ShowWindow(showOutline ? SW_SHOW : SW_HIDE);
	m_btnFind.ShowWindow(showFind ? SW_SHOW : SW_HIDE);

	const int leftBtnWidth = leftIconAndText ? actionTextWidth : iconWidth;
	int leftX = sideMargin;
	bool placedLeftGroup = false;
	auto placeLeftBtn = [&](CCustomButton& btn, bool visible)
	{
		if (!visible)
			return;
		if (placedLeftGroup)
		{
			placeDivider(leftX);
			leftX += groupGap;
		}
		btn.MoveWindow(leftX, btnY, leftBtnWidth, BTN_HEIGHT);
		leftX += leftBtnWidth;
		placedLeftGroup = true;
	};
	placeLeftBtn(m_btnOpen, showOpen);
	placeLeftBtn(m_btnOutline, showOutline);
	placeLeftBtn(m_btnFind, showFind);

	bool showZoomStep = true;
	bool showFitPage = true;
	bool showPageLayout = true;
	bool showPrint = true;
	bool showRotate = true;
	bool showAnnotate = true;
	bool showEdit = true;
	bool showCompress = true;
	bool showSnapshot = true;
	bool showFirstLast = true;
	bool showFullscreen = true;
	bool showMore = true;
	bool moreIconAndText = true;

	auto calcRightWidth = [&]() -> int
	{
		int total = 0;
		int groups = 0;
		auto addGroup = [&](int w)
		{
			if (w <= 0)
				return;
			if (groups > 0)
				total += groupGap;
			total += w;
			++groups;
		};

		int zoomW = 0;
		if (showZoomStep)
			zoomW += 2 * iconWidth + gap;
		if (showFitPage)
			zoomW += (zoomW > 0 ? gap : 0) + fitWidth;
		addGroup(zoomW);

		if (showPageLayout)
			addGroup(iconWidth);
		if (showPrint)
			addGroup(iconWidth);
		if (showRotate)
			addGroup(iconWidth);
		if (showAnnotate)
			addGroup(iconWidth);
		if (showEdit)
			addGroup(iconWidth);
		if (showCompress)
			addGroup(iconWidth);
		if (showSnapshot)
			addGroup(iconWidth);
		if (showFirstLast)
			addGroup(2 * iconWidth + gap);
		if (showFullscreen)
			addGroup(iconWidth);
		if (showMore)
			addGroup(moreIconAndText ? moreTextWidth : iconWidth);

		return total;
	};

	if (calcRightWidth() > rightBudget)
		showFirstLast = false;
	if (calcRightWidth() > rightBudget)
		showSnapshot = false;
	if (calcRightWidth() > rightBudget)
		showPrint = false;
	if (calcRightWidth() > rightBudget)
		showCompress = false;
	if (calcRightWidth() > rightBudget)
		showEdit = false;
	if (calcRightWidth() > rightBudget)
		showFullscreen = false;
	if (calcRightWidth() > rightBudget)
		showRotate = false;
	if (calcRightWidth() > rightBudget)
		showPageLayout = false;
	if (calcRightWidth() > rightBudget)
		showAnnotate = false;
	if (calcRightWidth() > rightBudget)
		moreIconAndText = false;
	if (calcRightWidth() > rightBudget)
		showFitPage = false;
	if (calcRightWidth() > rightBudget)
		showZoomStep = false;
	if (calcRightWidth() > rightBudget)
		showMore = false;

	m_btnMore.SetIconAndText(moreIconAndText);
	m_btnZoomOut.ShowWindow(showZoomStep ? SW_SHOW : SW_HIDE);
	m_btnZoomIn.ShowWindow(showZoomStep ? SW_SHOW : SW_HIDE);
	m_btnFitPage.ShowWindow(showFitPage ? SW_SHOW : SW_HIDE);
	m_btnPageLayout.ShowWindow(showPageLayout ? SW_SHOW : SW_HIDE);
	m_btnPrint.ShowWindow(showPrint ? SW_SHOW : SW_HIDE);
	m_btnRotateRight.ShowWindow(showRotate ? SW_SHOW : SW_HIDE);
	m_btnAnnotate.ShowWindow(showAnnotate ? SW_SHOW : SW_HIDE);
	m_btnEdit.ShowWindow(showEdit ? SW_SHOW : SW_HIDE);
	m_btnCompress.ShowWindow(showCompress ? SW_SHOW : SW_HIDE);
	m_btnSnapshot.ShowWindow(showSnapshot ? SW_SHOW : SW_HIDE);
	m_btnFirst.ShowWindow(showFirstLast ? SW_SHOW : SW_HIDE);
	m_btnLast.ShowWindow(showFirstLast ? SW_SHOW : SW_HIDE);
	m_btnFullscreen.ShowWindow(showFullscreen ? SW_SHOW : SW_HIDE);
	m_btnMore.ShowWindow(showMore ? SW_SHOW : SW_HIDE);
	m_btnFitWidth.ShowWindow(SW_HIDE);
	m_btnRotateLeft.ShowWindow(SW_HIDE);

	const int rightWidth = calcRightWidth();
	int rightX = max(centerRight + minCenterGap, cx - sideMargin - rightWidth);
	bool placedRightGroup = false;
	auto beginRightGroup = [&]()
	{
		if (placedRightGroup)
		{
			placeDivider(rightX);
			rightX += groupGap;
		}
		placedRightGroup = true;
	};

	if (showZoomStep || showFitPage)
	{
		beginRightGroup();
		if (showZoomStep)
		{
			m_btnZoomOut.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
			rightX += iconWidth + gap;
			m_btnZoomIn.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
			rightX += iconWidth;
			if (showFitPage)
				rightX += gap;
		}
		if (showFitPage)
		{
			m_btnFitPage.MoveWindow(rightX, btnY, fitWidth, BTN_HEIGHT);
			rightX += fitWidth;
		}
	}
	if (showPageLayout)
	{
		beginRightGroup();
		m_btnPageLayout.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth;
	}
	if (showPrint)
	{
		beginRightGroup();
		m_btnPrint.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth;
	}
	if (showRotate)
	{
		beginRightGroup();
		m_btnRotateRight.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth;
	}
	if (showAnnotate)
	{
		beginRightGroup();
		m_btnAnnotate.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth;
	}
	if (showEdit)
	{
		beginRightGroup();
		m_btnEdit.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth;
	}
	if (showCompress)
	{
		beginRightGroup();
		m_btnCompress.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth;
	}
	if (showSnapshot)
	{
		beginRightGroup();
		m_btnSnapshot.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth;
	}
	if (showFirstLast)
	{
		beginRightGroup();
		m_btnFirst.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth + gap;
		m_btnLast.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth;
	}
	if (showFullscreen)
	{
		beginRightGroup();
		m_btnFullscreen.MoveWindow(rightX, btnY, iconWidth, BTN_HEIGHT);
		rightX += iconWidth;
	}
	if (showMore)
	{
		beginRightGroup();
		const int moreW = moreIconAndText ? moreTextWidth : iconWidth;
		m_btnMore.MoveWindow(rightX, btnY, moreW, BTN_HEIGHT);
		rightX += moreW;
	}

	for (; dividerIndex < static_cast<int>(_countof(m_toolbarDividers)); ++dividerIndex)
		m_toolbarDividers[dividerIndex].ShowWindow(SW_HIDE);
}

void CXiaoGongPDFDlg::OnSize(UINT nType, int cx, int cy)
{
	CDialogEx::OnSize(nType, cx, cy);

	bool doImmediateResizeRender = false;
	if (m_isFullscreen && m_pdfView.GetSafeHwnd())
		return;

	if (m_pdfView.GetSafeHwnd() && m_toolbar.GetSafeHwnd() &&
		m_btnOpen.GetSafeHwnd() && nType != SIZE_MINIMIZED)
	{
		SetRedraw(FALSE);

		auto S = [this](int px) { return DpiScalePx(px); };
		const int TOOLBAR_HEIGHT = ToolbarHeight();
		const int TAB_HEIGHT = TitleBarHeight();
		const int BTN_HEIGHT = ToolbarBtnHeight();
		const int iconAreaW = TitleIconAreaWidth();
		const int winBtnW = WinCtrlBtnWidth();
		const int winCtrlTotalW = 3 * winBtnW;

		if (m_tabCtrl.GetSafeHwnd())
		{
			m_tabCtrl.MoveWindow(iconAreaW, 0,
				max(1, cx - iconAreaW - winCtrlTotalW), TAB_HEIGHT);
			UpdateTabWidth();
		}
		m_btnMinimize.MoveWindow(cx - winCtrlTotalW, 0, winBtnW, TAB_HEIGHT);
		m_btnMaximize.MoveWindow(cx - 2 * winBtnW, 0, winBtnW, TAB_HEIGHT);
		m_btnCloseWindow.MoveWindow(cx - winBtnW, 0, winBtnW, TAB_HEIGHT);
		m_btnMaximize.SetIconGlyph(IsZoomed() ? 0xE923 : 0xE922);
		m_btnMaximize.SetToolTipText(IsZoomed() ? _T("还原") : _T("最大化"));
		layoutToolbar(cx);

		CPDFDocument* pDoc = GetActiveDocument();
		const bool hasDoc = (pDoc != nullptr && pDoc->IsOpen());

		int pdfX = 0;
		int pdfWidth = cx;
		const int STATUS_BAR_HEIGHT = StatusBarHeight();
		const int zoomStatusW = ZoomStatusWidth();

		const int contentY = TAB_HEIGHT + TOOLBAR_HEIGHT + 1;
		const int contentHeight = max(1, cy - contentY - STATUS_BAR_HEIGHT);
		const bool showSearchResults = m_searchResultsVisible && hasDoc;
		const bool showNavSidebar = m_outlineVisible && hasDoc && !showSearchResults;
		m_searchResultsHeader.ShowWindow(showSearchResults ? SW_SHOW : SW_HIDE);
		m_btnCloseSearchResults.ShowWindow(showSearchResults ? SW_SHOW : SW_HIDE);
		m_searchResultsList.ShowWindow(showSearchResults ? SW_SHOW : SW_HIDE);
		if (showSearchResults)
		{
			UpdateSidebarWindowsVisibility(false);
			const int panelWidth = min(S(320), max(S(220), cx / 3));
			const int resHeaderH = S(36);
			m_searchResultsHeader.MoveWindow(S(12), contentY, panelWidth - S(50), resHeaderH);
			m_btnCloseSearchResults.MoveWindow(panelWidth - S(38), contentY + S(2), S(34), S(32));
			m_searchResultsList.MoveWindow(0, contentY + resHeaderH, panelWidth,
				max(1, contentHeight - resHeaderH));
			m_searchResultsList.SetColumnWidth(0, S(58));
			m_searchResultsList.SetColumnWidth(1, max(S(80), panelWidth - S(82)));
			pdfX = panelWidth + 1;
			pdfWidth = cx - pdfX;
		}
		else if (showNavSidebar)
		{
			const int sidebarWidth = max(S(264), SidebarBaseWidth() + m_scrollBarWidth);
			const int headerH = m_sidebarHeader.GetHeaderHeight();
			const int bodyY = contentY + headerH;
			const int bodyH = max(1, contentHeight - headerH);
			if (m_sidebarHeader.GetSafeHwnd())
				m_sidebarHeader.MoveWindow(0, contentY, sidebarWidth, headerH);
			if (m_outlineTree.GetSafeHwnd())
				m_outlineTree.MoveWindow(0, bodyY, sidebarWidth, bodyH);
			if (m_thumbnailListWnd.GetSafeHwnd())
				m_thumbnailListWnd.MoveWindow(0, bodyY, sidebarWidth, bodyH);
			if (m_annotListWnd.GetSafeHwnd())
				m_annotListWnd.MoveWindow(0, bodyY, sidebarWidth, bodyH);
			UpdateSidebarWindowsVisibility(true);
			pdfX = sidebarWidth + 1;
			pdfWidth = cx - pdfX;
		}
		else
		{
			UpdateSidebarWindowsVisibility(false);
			pdfX = 0;
			pdfWidth = cx;
		}

		const int popupWidth = min(S(430), max(S(220), cx - S(16)));
		const int popupH = S(54);
		const int popupX = (cx - popupWidth) / 2;
		const int popupY = contentY + S(8);
		const int popupBtnY = popupY + (popupH - BTN_HEIGHT) / 2;
		const int searchBtnW = S(34);
		const int matchCountW = S(54);
		const int rightControlsW = matchCountW + 3 * searchBtnW + S(4);
		const int searchEditWidth = max(S(60), popupWidth - S(16) - rightControlsW);
		m_searchPopup.MoveWindow(popupX, popupY, popupWidth, popupH);
		m_editSearch.MoveWindow(popupX + S(12), popupBtnY, searchEditWidth, BTN_HEIGHT);
		m_searchMatchCount.MoveWindow(popupX + popupWidth - rightControlsW, popupBtnY, matchCountW, BTN_HEIGHT);
		m_btnPrevMatch.MoveWindow(popupX + popupWidth - 3 * searchBtnW - S(2), popupBtnY, searchBtnW, BTN_HEIGHT);
		m_btnNextMatch.MoveWindow(popupX + popupWidth - 2 * searchBtnW - S(2), popupBtnY, searchBtnW, BTN_HEIGHT);
		m_btnCloseSearchPopup.MoveWindow(popupX + popupWidth - searchBtnW - S(2), popupBtnY, searchBtnW, BTN_HEIGHT);
		m_searchPopup.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_editSearch.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_searchMatchCount.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_btnPrevMatch.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_btnNextMatch.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);
		m_btnCloseSearchPopup.ShowWindow(m_searchToolsVisible ? SW_SHOW : SW_HIDE);

		const int scrollBarSize = ScrollBarThickness();
		const bool showHorizontalBar = hasDoc && m_pdfHorizontalScrollBar.GetSafeHwnd() &&
			m_pdfHorizontalScrollBar.IsWindowVisible();
		const int horizontalBarHeight = showHorizontalBar ? scrollBarSize : 0;
		m_pdfView.MoveWindow(pdfX, contentY, max(1, pdfWidth - scrollBarSize),
			max(1, contentHeight - horizontalBarHeight));
		if (m_searchToolsVisible)
		{
			m_searchPopup.BringWindowToTop();
			m_editSearch.BringWindowToTop();
			m_searchMatchCount.BringWindowToTop();
			m_btnPrevMatch.BringWindowToTop();
			m_btnNextMatch.BringWindowToTop();
			m_btnCloseSearchPopup.BringWindowToTop();
		}
		if (m_pdfVerticalScrollBar.GetSafeHwnd())
		{
			m_pdfVerticalScrollBar.MoveWindow(pdfX + pdfWidth - scrollBarSize,
				contentY, scrollBarSize, max(1, contentHeight - horizontalBarHeight));
			if (!hasDoc)
				m_pdfVerticalScrollBar.ShowWindow(SW_HIDE);
		}
		if (m_pdfHorizontalScrollBar.GetSafeHwnd())
		{
			m_pdfHorizontalScrollBar.MoveWindow(pdfX, contentY + contentHeight - scrollBarSize,
				max(1, pdfWidth - scrollBarSize), scrollBarSize);
			if (!hasDoc)
				m_pdfHorizontalScrollBar.ShowWindow(SW_HIDE);
		}
		if (m_pdfScrollCorner.GetSafeHwnd())
		{
			m_pdfScrollCorner.MoveWindow(pdfX + pdfWidth - scrollBarSize,
				contentY + contentHeight - scrollBarSize, scrollBarSize, scrollBarSize);
			if (!hasDoc)
				m_pdfScrollCorner.ShowWindow(SW_HIDE);
		}

		m_pdfView.ShowScrollBar(SB_VERT, FALSE);
		m_pdfView.ShowScrollBar(SB_HORZ, FALSE);

		m_statusBar.MoveWindow(0, cy - STATUS_BAR_HEIGHT, max(1, cx - zoomStatusW), STATUS_BAR_HEIGHT);
		m_zoomStatus.MoveWindow(max(0, cx - zoomStatusW), cy - STATUS_BAR_HEIGHT, zoomStatusW, STATUS_BAR_HEIGHT);

		if (hasDoc)
		{
			if (::GetFocus() != m_editCurrent.GetSafeHwnd())
				SyncCurrentPageEditText();
			UpdateStatusBar();
		}

		m_statusBar.Invalidate(FALSE);
		m_statusBar.UpdateWindow();
		m_zoomStatus.Invalidate(FALSE);

		if (!m_suppressResizeRender && hasDoc && pDoc->GetCurrentPage() >= 0)
		{
			m_pendingResizeCx = cx;
			m_pendingResizeCy = cy;

			const ULONGLONG currentTick = GetTickCount64();
			if (nType == SIZE_MAXIMIZED ||
				m_lastResizeRenderTick == 0 ||
				currentTick - m_lastResizeRenderTick >= RESIZE_THROTTLE_MS)
			{
				KillTimer(TIMER_ID_RESIZE_DEBOUNCE);
				doImmediateResizeRender = true;
			}
			else
			{
				KillTimer(TIMER_ID_RESIZE_DEBOUNCE);
				SetTimer(TIMER_ID_RESIZE_DEBOUNCE, RESIZE_DEBOUNCE_MS, NULL);
			}
		}

		SetRedraw(TRUE);

		if (doImmediateResizeRender)
			PerformResizeRender();

		RedrawWindow(NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_UPDATENOW);
		RedrawWindow(NULL, NULL, RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);

		if (hasDoc && pDoc->GetCurrentPage() >= 0 && !doImmediateResizeRender)
			m_pdfView.RedrawWindow(NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
	}
}

void CXiaoGongPDFDlg::OnWindowPosChanged(WINDOWPOS* lpwndpos)
{
	CDialogEx::OnWindowPosChanged(lpwndpos);

	if (m_windowPlacementRestored && !m_isFullscreen &&
		GetSafeHwnd() && !IsIconic() && !IsZoomed())
	{
		CRect rc;
		GetWindowRect(&rc);
		if (rc.Width() >= MinWindowWidth() && rc.Height() >= MinWindowHeight())
			m_lastNormalWindowRect = rc;
	}
}

BOOL CXiaoGongPDFDlg::OnMouseWheel(UINT nFlags, short zDelta, CPoint pt)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return CDialogEx::OnMouseWheel(nFlags, zDelta, pt);

	if (m_isRenderingWheelZoom)
		return TRUE;

	CPoint clientPt = pt;
	m_pdfView.ScreenToClient(&clientPt);

	CRect rcPreview;
	m_pdfView.GetClientRect(&rcPreview);
	if (rcPreview.PtInRect(clientPt))
	{
		if (nFlags & MK_CONTROL)
		{
			try
			{
				m_isRenderingWheelZoom = true;
				const float baseZoom = GetCurrentZoomBaseForStep();
				float newZoom = (zDelta > 0) ? (baseZoom * 1.1f) : (baseZoom / 1.1f);
				if (newZoom < 0.25f) newZoom = 0.25f;
				if (newZoom > 4.0f) newZoom = 4.0f;

				if (pDoc->GetZoomMode() != ZOOM_CUSTOM || fabs(newZoom - pDoc->GetCustomZoom()) > 0.001f)
					SetZoom(newZoom, ZOOM_CUSTOM);

				m_isRenderingWheelZoom = false;
				return TRUE;
			}
			catch (...)
			{
				m_isRenderingWheelZoom = false;
				MessageBox(_T("缩放页面时发生错误"), _T("错误"), MB_OK | MB_ICONERROR);
				return FALSE;
			}
		}
		else
		{
			const int step = DpiScalePx(120);
			const int scrollAmount = -(zDelta * step) / WHEEL_DELTA;
			if (nFlags & MK_SHIFT)
				ScrollToHorizontalPosition(pDoc->GetHorizontalScrollPosition() + scrollAmount);
			else
				ScrollToVerticalPosition(pDoc->GetScrollPosition() + scrollAmount);
			return TRUE;
		}
	}

	m_isRenderingWheelZoom = false;
	if (m_outlineVisible && !m_searchResultsVisible)
	{
		CWnd* pSidebarList = nullptr;
		if (m_sidebarTab == SIDEBAR_TAB_THUMBNAILS &&
			m_thumbnailListWnd.GetSafeHwnd() && m_thumbnailListWnd.IsWindowVisible())
		{
			pSidebarList = &m_thumbnailListWnd;
		}
		else if (m_sidebarTab == SIDEBAR_TAB_ANNOTATIONS &&
			m_annotListWnd.GetSafeHwnd() && m_annotListWnd.IsWindowVisible())
		{
			pSidebarList = &m_annotListWnd;
		}
		if (pSidebarList)
		{
			CRect rcSidebar;
			pSidebarList->GetWindowRect(&rcSidebar);
			if (rcSidebar.PtInRect(pt))
			{
				pSidebarList->SendMessage(WM_MOUSEWHEEL,
					MAKEWPARAM(nFlags, zDelta), MAKELPARAM(pt.x, pt.y));
				return TRUE;
			}
		}
	}
	return CDialogEx::OnMouseWheel(nFlags, zDelta, pt);
}

void CXiaoGongPDFDlg::SyncCurrentPageEditText()
{
	if (!m_editCurrent.GetSafeHwnd())
		return;

	CString expectedText(_T("0"));
	const CPDFDocument* pDoc = GetActiveDocument();
	if (pDoc && pDoc->IsOpen() && pDoc->GetTotalPages() > 0 && pDoc->GetCurrentPage() >= 0)
		expectedText.Format(_T("%d"), pDoc->GetCurrentPage() + 1);

	CString existingText;
	m_editCurrent.GetWindowText(existingText);
	if (existingText != expectedText)
		m_editCurrent.SetWindowText(expectedText);
}

void CXiaoGongPDFDlg::UpdatePageControls()
{
	CString prevTotalText;
	if (m_pageTotal.GetSafeHwnd())
		m_pageTotal.GetWindowText(prevTotalText);

	const CPDFDocument* pDoc = GetActiveDocument();
	const int titleH = TitleBarHeight();
	const int toolbarH = ToolbarHeight();

	if (!pDoc || !pDoc->IsOpen())
	{
		SyncCurrentPageEditText();
		const CString emptyTotal(_T("/ 0"));
		if (prevTotalText != emptyTotal)
		{
			m_pageTotal.SetWindowText(emptyTotal);
			if (!m_isFullscreen && GetSafeHwnd())
			{
				CRect clientRect;
				GetClientRect(&clientRect);
				layoutToolbar(clientRect.Width());
				CRect toolbarArea(0, titleH, clientRect.Width(), titleH + toolbarH);
				RedrawWindow(&toolbarArea, NULL,
					RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);
			}
		}
		return;
	}

	SyncCurrentPageEditText();
	m_editCurrent.UpdateWindow();

	CString totalPages;
	totalPages.Format(_T("/ %d"), pDoc->GetTotalPages());
	if (prevTotalText != totalPages)
	{
		m_pageTotal.SetWindowText(totalPages);
		if (!m_isFullscreen && GetSafeHwnd())
		{
			CRect clientRect;
			GetClientRect(&clientRect);
			layoutToolbar(clientRect.Width());
			CRect toolbarArea(0, titleH, clientRect.Width(), titleH + toolbarH);
			RedrawWindow(&toolbarArea, NULL,
				RDW_INVALIDATE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);
		}
	}

	UpdateStatusBar();

	m_btnFirst.Invalidate(FALSE);
	m_btnLast.Invalidate(FALSE);
	m_btnFullscreen.Invalidate(FALSE);
}

void CXiaoGongPDFDlg::UpdateStatusBar()
{
	SetStatusBarMessage(nullptr);
	m_statusBar.ShowWindow(m_isFullscreen ? SW_HIDE : SW_SHOW);
	m_zoomStatus.ShowWindow(m_isFullscreen ? SW_HIDE : SW_SHOW);
}

void CXiaoGongPDFDlg::UpdateZoomStatus()
{
	if (!m_zoomStatus.GetSafeHwnd())
		return;

	CString zoomText;
	const CPDFDocument* pDoc = GetActiveDocument();
	if (pDoc && pDoc->IsOpen() && pDoc->GetTotalPages() > 0)
	{
		const float scale = pDoc->GetUniformScale();
		if (scale > 0.0f)
			zoomText.Format(_T("%d%%"), max(1, static_cast<int>(scale * 100.0f + 0.5f)));
	}
	m_zoomStatus.SetWindowText(zoomText);
}

void CXiaoGongPDFDlg::SetStatusBarMessage(LPCTSTR message)
{
	const CPDFDocument* pDoc = GetActiveDocument();
	CString status(_T("  "));
	if (pDoc && pDoc->IsOpen())
	{
		status += pDoc->GetFilePath();
		const int curPage = pDoc->GetCurrentPage();
		if (curPage >= 0 && curPage < pDoc->GetTotalPages())
		{
			float pageW = 0.0f;
			float pageH = 0.0f;
			if (pDoc->GetPageBounds(curPage, pageW, pageH) && pageW > 0.0f && pageH > 0.0f)
			{
				status += _T("    |    ");
				status += FormatPagePhysicalSize(pageW, pageH, false);
			}
			if (pDoc->GetLayoutMode() == LAYOUT_TWO_PAGE_SPREAD)
				status += _T("  [双页并排]");
		}
	}
	else
	{
		status += _T("就绪");
	}
	if (message && *message)
	{
		status += _T("    |    ");
		status += message;
	}
	m_statusBar.SetWindowText(status);
	UpdateZoomStatus();
}

void CXiaoGongPDFDlg::OnBtnFirst()
{
	if (HasActiveOpenDocument())
		GoToPage(0);
}

void CXiaoGongPDFDlg::OnBtnPrevPage()
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (pDoc && pDoc->IsOpen() && pDoc->GetCurrentPage() > 0)
		GoToPage(GetPrevSpreadPage(pDoc->GetCurrentPage()), false);
}

void CXiaoGongPDFDlg::OnBtnNextPage()
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (pDoc && pDoc->IsOpen() && pDoc->GetCurrentPage() + 1 < pDoc->GetTotalPages())
		GoToPage(GetNextSpreadPage(pDoc->GetCurrentPage()), false);
}

void CXiaoGongPDFDlg::OnBtnLast()
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (pDoc && pDoc->IsOpen() && pDoc->GetTotalPages() > 0)
		GoToPage(pDoc->GetTotalPages() - 1);
}

void CXiaoGongPDFDlg::OnBtnFullscreen()
{
	if (!m_isFullscreen)
		EnterFullscreen();
	else
		ExitFullscreen();
}

void CXiaoGongPDFDlg::OnBtnRotateLeft()
{
	if (HasActiveOpenDocument())
		RotatePage(-90);
}

void CXiaoGongPDFDlg::OnBtnRotateRight()
{
	if (HasActiveOpenDocument())
		RotatePage(90);
}

void CXiaoGongPDFDlg::OnBtnEdit()
{
	OpenEditDialog(false);
}

void CXiaoGongPDFDlg::OnMenuSaveSelectedPdf()
{
	OpenEditDialog(true);
}

void CXiaoGongPDFDlg::OpenEditDialog(bool autoOpenSelectSave)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		MessageBox(_T("请先打开PDF文件"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}

	FinishInlineTextAnnot(false);
	CancelAreaCaptureMode(false);
	CleanupSearches();

	ScopedFileWatchSuspend suspendFileWatch(this);

	auto normalizeFilePath = [](const CString& path) -> CString
	{
		return NormalizeFullFilePath(path);
	};

	struct LockedDocState
	{
		int index = -1;
		CPDFDocument* doc = nullptr;
		bool wasActive = false;
		int savedPage = 0;
		ZoomMode savedZoomMode = ZOOM_CUSTOM;
		float savedCustomZoom = 1.0f;
		float savedUniformScale = 0.0f;
		int savedScroll = 0;
		int savedScrollH = 0;
		PageLayoutMode savedLayoutMode = LAYOUT_SINGLE_CONTINUOUS;
		std::map<int, int> savedRotations;
		CString filePath;
		std::vector<char> password;
	};

	std::vector<LockedDocState> lockedDocs;

	CPDFEditDialog editDlg(pDoc->GetContext(), pDoc->GetDocument(),
		pDoc->GetFilePath(), pDoc->GetPassword(), this);
	editDlg.SetInitialSelectSaveMode(autoOpenSelectSave, pDoc->GetCurrentPage());
	editDlg.SetTargetFileHandlers(
		[&](const CString& targetPath)
		{
			lockedDocs.clear();
			const CString normalizedTarget = normalizeFilePath(targetPath);
			if (normalizedTarget.IsEmpty())
				return;

			for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
			{
				CPDFDocument* openDoc = m_documents[i];
				if (!openDoc || !openDoc->IsOpen())
					continue;
				if (normalizeFilePath(openDoc->GetFilePath()).CompareNoCase(normalizedTarget) != 0)
					continue;

				const bool isActive = (i == m_activeDocIndex);
				if (isActive)
				{
					ClearSelection();
					CleanupBitmap();
					m_layoutEngine.Clear();
				}

				LockedDocState state;
				state.index = i;
				state.doc = openDoc;
				state.wasActive = isActive;
				state.savedPage = openDoc->GetCurrentPage();
				state.savedZoomMode = openDoc->GetZoomMode();
				state.savedCustomZoom = openDoc->GetCustomZoom();
				state.savedUniformScale = openDoc->GetUniformScale();
				state.savedScroll = openDoc->GetScrollPosition();
				state.savedScrollH = openDoc->GetHorizontalScrollPosition();
				state.savedLayoutMode = openDoc->GetLayoutMode();
				state.savedRotations = openDoc->GetPageRotations();
				state.filePath = openDoc->GetFilePath();
				state.password = openDoc->GetPassword();
				lockedDocs.push_back(std::move(state));

				openDoc->CloseDocument();
				if (isActive)
					editDlg.RebindBorrowedDocument(nullptr);
			}
		},
		[&](const CString& /*targetPath*/, bool moved)
		{
			std::vector<CPDFDocument*> failedDocs;
			for (auto& state : lockedDocs)
			{
				if (!state.doc || state.filePath.IsEmpty())
					continue;

				const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, state.filePath, -1, NULL, 0, NULL, NULL);
				std::vector<char> utf8Path(max(1, utf8Len), 0);
				WideCharToMultiByte(CP_UTF8, 0, state.filePath, -1, utf8Path.data(), utf8Len, NULL, NULL);
				const char* pwd = state.password.empty() ? nullptr : state.password.data();

				const bool reopened = (state.doc->OpenDocument(utf8Path.data(), pwd) == PDFOpenResult::Success);
				if (reopened)
				{
					const int totalPages = state.doc->GetTotalPages();
					const int clampedPage = max(0, min(state.savedPage, totalPages - 1));
					state.doc->SetCurrentPage(clampedPage);
					state.doc->RestoreReadingZoom(state.savedZoomMode, state.savedCustomZoom, state.savedUniformScale);
					state.doc->SetScrollPosition(state.savedScroll);
					state.doc->SetHorizontalScrollPosition(state.savedScrollH);
					state.doc->SetLayoutMode(state.savedLayoutMode);
					if (!moved)
					{
						for (const auto& rotPair : state.savedRotations)
						{
							if (rotPair.first >= 0 && rotPair.first < totalPages)
								state.doc->SetPageRotation(rotPair.first, rotPair.second);
						}
					}
					else
					{
						CReadingSessionStore::ClearSavedRotations(state.filePath);
					}
				}
				else
				{
					failedDocs.push_back(state.doc);
				}

				if (!state.password.empty())
					SecureZeroMemory(state.password.data(), state.password.size());

				if (state.wasActive && state.doc->IsOpen())
				{
					BindActiveDocumentToUI();
					ClearSearchResults();
					editDlg.RebindBorrowedDocument(state.doc->GetDocument());
					const ZoomMode zMode = state.doc->GetZoomMode();
					if (state.doc->GetUniformScale() <= 0.0f)
						CalculatePagePositions(true);
					else
						CalculatePagePositions(zMode == ZOOM_FIT_WIDTH || zMode == ZOOM_FIT_PAGE);
					UpdateScrollBar();
					RenderVisiblePages();
					m_sidebarSyncedDoc = nullptr;
					SyncSidebarForActiveDocument();
					UpdatePageControls();
					UpdateStatusBar();
				}
			}
			lockedDocs.clear();

			if (!failedDocs.empty())
			{
				for (CPDFDocument* pFailedDoc : failedDocs)
				{
					auto it = std::find(m_documents.begin(), m_documents.end(), pFailedDoc);
					if (it != m_documents.end())
					{
						const int failedIdx = static_cast<int>(it - m_documents.begin());
						CloseDocument(failedIdx, false);
					}
				}
				MessageBox(_T("重新加载被覆盖的 PDF 文件失败，相关标签页已关闭。"),
					_T("提示"), MB_OK | MB_ICONWARNING);
			}
		});

	if (editDlg.DoModal() == IDOK)
	{
		CString newFilePath = editDlg.GetSavedFilePath();
		if (!newFilePath.IsEmpty())
		{
			const CString normalizedNew = normalizeFilePath(newFilePath);
			int existingIndex = -1;
			for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
			{
				if (m_documents[i] &&
					normalizeFilePath(m_documents[i]->GetFilePath()).CompareNoCase(normalizedNew) == 0)
				{
					existingIndex = i;
					break;
				}
			}

			if (existingIndex >= 0)
			{
				if (existingIndex != m_activeDocIndex)
				{
					if (m_tabCtrl.GetSafeHwnd())
						m_tabCtrl.SetCurSel(existingIndex);
					SwitchToDocument(existingIndex);
				}
				SetStatusBarMessage(_T("已覆盖保存并重新加载当前PDF"));
			}
			else
			{
				OpenPDFInNewTab(newFilePath);
			}
		}
	}
}

void CXiaoGongPDFDlg::OnBtnCompress()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		MessageBox(_T("请先打开需要压缩的 PDF 文档。"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}

	FinishInlineTextAnnot(false);
	CancelAreaCaptureMode(false);

	pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return;

	if (pDoc->HasUnsavedAnnotations())
	{
		CString prompt;
		prompt.Format(
			_T("文档 \"%s\" 含有尚未写回原文件的批注修改。\n\n是否先保存批注到原文件后再进行压缩？\n（选择“否”将直接基于磁盘上的原文件压缩）"),
			pDoc->GetFileName().GetString());
		const int choice = MessageBox(prompt, _T("未保存批注提示"), MB_YESNOCANCEL | MB_ICONQUESTION);
		if (choice == IDCANCEL)
			return;
		if (choice == IDYES)
		{
			if (!SaveDocumentEdits(pDoc, false))
				return;
			pDoc = GetActiveDocument();
			if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
				return;
		}
	}

	pDoc->SetPanOffset(CPoint(pDoc->GetHorizontalScrollPosition(), 0));
	pDoc->SaveCurrentPageZoomState();
	CleanupSearches();

	ScopedFileWatchSuspend suspendFileWatch(this);

	const CString sourceFilePath = pDoc->GetFilePath();
	const CString displayFileName = pDoc->GetFileName();
	const int totalPages = pDoc->GetTotalPages();
	std::vector<char> docPassword = pDoc->GetPassword();
	const std::map<int, int> viewerRotations = pDoc->GetPageRotations();

	struct LockedCompressDocState
	{
		CPDFDocument* doc = nullptr;
		bool wasActive = false;
		int savedPage = 0;
		ZoomMode savedZoomMode = ZOOM_CUSTOM;
		float savedCustomZoom = 1.0f;
		float savedUniformScale = 0.0f;
		int savedScroll = 0;
		int savedScrollH = 0;
		PageLayoutMode savedLayoutMode = LAYOUT_SINGLE_CONTINUOUS;
		std::map<int, int> savedRotations;
		std::vector<ReadingHistoryEntry> savedBackHistory;
		std::vector<ReadingHistoryEntry> savedForwardHistory;
		bool savedUnsavedAnnots = false;
		CString filePath;
		std::vector<char> password;
	};
	std::vector<LockedCompressDocState> lockedDocs;

	PDFCompressResult compResult;
	const bool compressedOk = RunCompressDocumentDialog(
		this,
		sourceFilePath,
		displayFileName,
		totalPages,
		docPassword,
		viewerRotations,
		[&](const CString& replacePath)
		{
			lockedDocs.clear();
			const CString normReplace = NormalizeFullFilePath(replacePath);
			if (normReplace.IsEmpty())
				return;

			for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
			{
				CPDFDocument* openDoc = m_documents[i];
				if (!openDoc || !openDoc->IsOpen())
					continue;
				if (NormalizeFullFilePath(openDoc->GetFilePath()).CompareNoCase(normReplace) != 0)
					continue;

				const bool isActive = (i == m_activeDocIndex);
				if (isActive)
				{
					ClearSelection();
					InvalidateLinkCache();
					CleanupBitmap();
					m_layoutEngine.Clear();
				}

				LockedCompressDocState st;
				st.doc = openDoc;
				st.wasActive = isActive;
				st.savedPage = openDoc->GetCurrentPage();
				st.savedZoomMode = openDoc->GetZoomMode();
				st.savedCustomZoom = openDoc->GetCustomZoom();
				st.savedUniformScale = openDoc->GetUniformScale();
				st.savedScroll = openDoc->GetScrollPosition();
				st.savedScrollH = openDoc->GetHorizontalScrollPosition();
				st.savedLayoutMode = openDoc->GetLayoutMode();
				st.savedRotations = openDoc->GetPageRotations();
				st.savedBackHistory = openDoc->GetBackHistory();
				st.savedForwardHistory = openDoc->GetForwardHistory();
				st.savedUnsavedAnnots = openDoc->HasUnsavedAnnotations();
				st.filePath = openDoc->GetFilePath();
				st.password = openDoc->GetPassword();
				lockedDocs.push_back(std::move(st));

				openDoc->CloseDocument();
			}
		},
		[&](const CString& /*replacePath*/, bool moved)
		{
			std::vector<CPDFDocument*> failedDocs;
			for (auto& st : lockedDocs)
			{
				if (!st.doc || st.filePath.IsEmpty())
					continue;

				const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, st.filePath, -1, NULL, 0, NULL, NULL);
				std::vector<char> utf8Path(static_cast<size_t>(max(1, utf8Len)), 0);
				WideCharToMultiByte(CP_UTF8, 0, st.filePath, -1, utf8Path.data(), utf8Len, NULL, NULL);
				const char* pwd = st.password.empty() ? nullptr : st.password.data();

				const bool reopened = (st.doc->OpenDocument(utf8Path.data(), pwd) == PDFOpenResult::Success);
				if (!st.password.empty())
					SecureZeroMemory(st.password.data(), st.password.size());

				if (reopened)
				{
					const int reopenedPages = st.doc->GetTotalPages();
					const int clampedPage = max(0, min(st.savedPage, max(0, reopenedPages - 1)));
					st.doc->SetCurrentPage(clampedPage);
					st.doc->RestoreReadingZoom(st.savedZoomMode, st.savedCustomZoom, st.savedUniformScale);
					st.doc->SetScrollPosition(st.savedScroll);
					st.doc->SetHorizontalScrollPosition(st.savedScrollH);
					st.doc->SetLayoutMode(st.savedLayoutMode);
					st.doc->RestoreNavigationHistory(
						std::move(st.savedBackHistory), std::move(st.savedForwardHistory));

					if (moved)
					{
						st.doc->SetUnsavedAnnotations(false);
						CReadingSessionStore::ClearSavedRotations(st.filePath);
						SaveReadingPosition(st.doc);
					}
					else
					{
						st.doc->SetUnsavedAnnotations(st.savedUnsavedAnnots);
						for (const auto& rotPair : st.savedRotations)
						{
							if (rotPair.first >= 0 && rotPair.first < reopenedPages)
								st.doc->SetPageRotation(rotPair.first, rotPair.second);
						}
					}
				}
				else
				{
					failedDocs.push_back(st.doc);
				}

				if (st.wasActive && st.doc->IsOpen())
				{
					BindActiveDocumentToUI();
					ClearSearchResults();
					if (st.doc->GetUniformScale() <= 0.0f)
					{
						CalculatePagePositions(true);
					}
					else
					{
						const ZoomMode zm = st.doc->GetZoomMode();
						CalculatePagePositions(zm == ZOOM_FIT_WIDTH || zm == ZOOM_FIT_PAGE);
					}
					UpdateScrollBar();
					RenderVisiblePages();
					m_sidebarSyncedDoc = nullptr;
					SyncSidebarForActiveDocument();
					UpdateDocumentDirtyTitle();
					UpdatePageControls();
					UpdateStatusBar();
				}
				else if (st.doc->IsOpen())
				{
					st.doc->TrimInactiveCaches(true);
				}
			}
			lockedDocs.clear();

			for (CPDFDocument* pFailedDoc : failedDocs)
			{
				auto it = std::find(m_documents.begin(), m_documents.end(), pFailedDoc);
				if (it != m_documents.end())
					CloseDocument(static_cast<int>(it - m_documents.begin()), false);
			}
		},
		compResult);

	if (!docPassword.empty())
		SecureZeroMemory(docPassword.data(), docPassword.size());

	if (!compressedOk)
	{
		if (!compResult.cancelled && !compResult.errorMessage.IsEmpty())
			MessageBox(compResult.errorMessage, _T("压缩失败"), MB_OK | MB_ICONERROR);
		return;
	}

	const CString normOut = NormalizeFullFilePath(compResult.outputFilePath);
	int existingTabIndex = -1;
	for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
	{
		if (m_documents[i] &&
			NormalizeFullFilePath(m_documents[i]->GetFilePath()).CompareNoCase(normOut) == 0)
		{
			existingTabIndex = i;
			break;
		}
	}

	const CString origSizeStr = FormatPdfFileSizeText(compResult.originalBytes);
	const CString newSizeStr = FormatPdfFileSizeText(compResult.compressedBytes);

	if (compResult.keptOriginalFile)
	{
		SetStatusBarMessage(_T("该 PDF 内部数据已高度精简，无需进一步压缩"));
		CString infoMsg;
		if (existingTabIndex >= 0)
		{
			infoMsg.Format(
				_T("该 PDF 内部图像与结构已高度精简，当前档位下无可继续缩减体积（文件大小保持 %s）。"),
				origSizeStr.GetString());
			MessageBox(infoMsg, _T("压缩结果"), MB_OK | MB_ICONINFORMATION);
		}
		else
		{
			infoMsg.Format(
				_T("该 PDF 内部图像与结构已高度精简，当前档位下无可继续缩减体积（文件大小保持 %s）。\n已为您保存原质量副本至：\n%s"),
				origSizeStr.GetString(),
				compResult.outputFilePath.GetString());
			MessageBox(infoMsg, _T("压缩结果"), MB_OK | MB_ICONINFORMATION);
		}
		return;
	}

	const uint64_t savedBytes = (compResult.originalBytes > compResult.compressedBytes) ?
		(compResult.originalBytes - compResult.compressedBytes) : 0;
	const double savedPercent = (compResult.originalBytes > 0 && savedBytes > 0) ?
		(static_cast<double>(savedBytes) * 100.0 / static_cast<double>(compResult.originalBytes)) : 0.0;
	const CString savedSizeStr = FormatPdfFileSizeText(savedBytes);

	CString statusSummary;
	if (savedBytes > 0)
	{
		statusSummary.Format(_T("PDF 压缩完成：%s → %s（减小 %.1f%%）"),
			origSizeStr.GetString(), newSizeStr.GetString(), savedPercent);
	}
	else
	{
		statusSummary.Format(_T("PDF 压缩完成：当前大小 %s"), newSizeStr.GetString());
	}

	if (existingTabIndex >= 0)
	{
		if (existingTabIndex != m_activeDocIndex)
		{
			if (m_tabCtrl.GetSafeHwnd())
				m_tabCtrl.SetCurSel(existingTabIndex);
			SwitchToDocument(existingTabIndex);
		}
		SetStatusBarMessage(statusSummary);

		CString doneMsg;
		doneMsg.Format(
			_T("PDF 压缩完成并已更新当前文档！\n\n原始大小：%s\n压缩后大小：%s\n减小体积：%s（%.1f%%）"),
			origSizeStr.GetString(),
			newSizeStr.GetString(),
			savedSizeStr.GetString(),
			savedPercent);
		MessageBox(doneMsg, _T("压缩完成"), MB_OK | MB_ICONINFORMATION);
	}
	else
	{
		SetStatusBarMessage(statusSummary);

		CString doneMsg;
		doneMsg.Format(
			_T("PDF 压缩完成！\n\n原始大小：%s\n压缩后大小：%s\n减小体积：%s（%.1f%%）\n\n保存位置：%s\n\n是否立即在新标签页中打开压缩后的 PDF 文件？"),
			origSizeStr.GetString(),
			newSizeStr.GetString(),
			savedSizeStr.GetString(),
			savedPercent,
			compResult.outputFilePath.GetString());
		if (MessageBox(doneMsg, _T("压缩完成"), MB_YESNO | MB_ICONINFORMATION) == IDYES)
		{
			OpenPDFInNewTab(compResult.outputFilePath);
		}
	}
}

void CXiaoGongPDFDlg::OnCheckThumbnail()
{
	m_outlineVisible = !m_outlineVisible;
	if (m_outlineVisible)
		m_searchResultsVisible = false;
	UpdateOutlineButtonColors();
	m_btnOutline.SetToolTipText(m_outlineVisible ?
		_T("隐藏侧栏 (F9)") : _T("显示侧栏：目录 / 缩略图 / 批注 (F9)"));
	if (m_outlineVisible && HasActiveOpenDocument())
		SyncSidebarForActiveDocument();
	UpdateSidebarWindowsVisibility(true);
	CRect rect;
	GetClientRect(&rect);
	SendMessage(WM_SIZE, SIZE_RESTORED, MAKELPARAM(rect.Width(), rect.Height()));
}

void CXiaoGongPDFDlg::RotatePage(int degrees)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0 || pDoc->GetCurrentPage() < 0)
		return;

	const int curPage = pDoc->GetCurrentPage();
	FinishInlineTextAnnot(false);
	ClearSelection();
	ClearActiveCaptureRect();
	InvalidateLinkCache();

	float relPageOffset = 0.0f;
	bool hasRelPageOffset = false;
	const auto& rowTops = m_layoutEngine.GetPageRowTops();
	const auto& rowHeights = m_layoutEngine.GetPageRowHeights();
	if (curPage >= 0 &&
		curPage < static_cast<int>(rowTops.size()) &&
		curPage < static_cast<int>(rowHeights.size()) &&
		rowHeights[curPage] > 0)
	{
		relPageOffset = static_cast<float>(pDoc->GetScrollPosition() - rowTops[curPage]) /
			static_cast<float>(rowHeights[curPage]);
		hasRelPageOffset = true;
	}

	const int currentRotation = pDoc->GetPageRotation(curPage);
	const int newRotation = (currentRotation + degrees + 360) % 360;
	pDoc->SetPageRotation(curPage, newRotation);
	{
		CSingleLock lock(&m_renderLock, TRUE);
		pDoc->InvalidatePageRenderCache(curPage);
	}
	m_panOffset = CPoint(0, 0);

	CalculatePagePositions();
	const auto& nextRowTops = m_layoutEngine.GetPageRowTops();
	const auto& nextRowHeights = m_layoutEngine.GetPageRowHeights();
	if (hasRelPageOffset &&
		curPage >= 0 &&
		curPage < static_cast<int>(nextRowTops.size()) &&
		curPage < static_cast<int>(nextRowHeights.size()))
	{
		CRect viewRect;
		m_pdfView.GetClientRect(&viewRect);
		const int maxScroll = max(0, m_layoutEngine.GetTotalScrollHeight() - viewRect.Height());
		const int targetY = nextRowTops[curPage] +
			static_cast<int>(relPageOffset * nextRowHeights[curPage]);
		pDoc->SetScrollPosition(max(0, min(targetY, maxScroll)));
	}
	UpdateScrollBar();
	RenderVisiblePages();
	m_thumbnailListWnd.NotifyPageInvalidated(curPage);

	SaveCurrentPageZoomState();
	SaveReadingPosition(pDoc);
	UpdateStatusBar();
}

int CXiaoGongPDFDlg::GetPageRotation(int pageNumber) const
{
	const CPDFDocument* pDoc = GetActiveDocument();
	return pDoc ? pDoc->GetPageRotation(pageNumber) : 0;
}

void CXiaoGongPDFDlg::OnEnChangeEditCurrent()
{
}

void CXiaoGongPDFDlg::OnEnChangeEditSearch()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || m_isUpdatingSearchEdit)
		return;

	CString searchText;
	m_editSearch.GetWindowText(searchText);
	searchText.Trim();
	if (searchText == pDoc->GetSearchKeyword())
		return;
	if (!m_isSearching && pDoc->GetSearchMatches().empty() && !m_searchResultsVisible &&
		pDoc->GetSearchKeyword().IsEmpty())
	{
		return;
	}

	StopSearch();
	ClearSearchResults();
	UpdateStatusBar();
}

void CXiaoGongPDFDlg::OnEditCurrentKillFocus()
{
	// 页码输入框失焦时仅同步恢复为当前实际页码，不触发 GoToPage 跳页（仅按 Enter 确认跳转），
	// 防止鼠标滚轮滚动页面后点击正文选字或点击其他控件时页面被拉回该页顶部
	SyncCurrentPageEditText();
}

void CXiaoGongPDFDlg::InitializeToolbar()
{
	m_toolbar.ModifyStyle(WS_BORDER, WS_CLIPSIBLINGS, SWP_FRAMECHANGED);
	m_toolbar.SetWindowPos(&CWnd::wndBottom, 0, 0, 0, 0,
		SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);

	LOGFONT lf = {};
	lf.lfHeight = -DpiScalePx(16);
	lf.lfWeight = FW_MEDIUM;
	lf.lfCharSet = DEFAULT_CHARSET;
	lf.lfOutPrecision = OUT_DEFAULT_PRECIS;
	lf.lfClipPrecision = CLIP_DEFAULT_PRECIS;
	lf.lfQuality = CLEARTYPE_QUALITY;
	lf.lfPitchAndFamily = DEFAULT_PITCH | FF_SWISS;
	_tcscpy_s(lf.lfFaceName, _T("微软雅黑"));

	if (m_buttonFont.GetSafeHandle())
		m_buttonFont.DeleteObject();
	m_buttonFont.CreateFontIndirect(&lf);

	m_editCurrent.ModifyStyle(WS_TABSTOP, WS_CLIPSIBLINGS | ES_CENTER);
	m_pageTotal.ModifyStyle(SS_TYPEMASK,
		WS_CLIPSIBLINGS | SS_CENTER | SS_CENTERIMAGE | SS_NOPREFIX);
	CWnd* rcToolbarButtons[] = {
		&m_btnFirst, &m_btnLast, &m_btnFullscreen, &m_btnRotateLeft,
		&m_btnRotateRight, &m_btnEdit, &m_btnOutline, &m_btnFind
	};
	for (CWnd* pBtn : rcToolbarButtons)
	{
		if (pBtn->GetSafeHwnd())
			pBtn->ModifyStyle(0, WS_CLIPSIBLINGS);
	}

	m_btnFirst.SetWindowText(_T("首页"));
	m_btnOpen.SetWindowText(_T("打开"));
	m_btnOpen.SetIconGlyph(0xE8E5);
	m_btnOpen.SetIconAndText(true);
	m_btnLast.SetWindowText(_T("末页"));
	m_btnFullscreen.SetWindowText(_T("全屏"));
	m_btnRotateLeft.SetWindowText(_T("左旋"));
	m_btnRotateRight.SetWindowText(_T("右旋"));
	m_btnEdit.SetWindowText(_T("编辑"));
	m_btnCompress.SetWindowText(_T("压缩"));
	m_btnSnapshot.SetWindowText(_T("截图"));
	m_btnPageLayout.SetWindowText(_T("双页"));
	m_btnAnnotate.SetWindowText(_T("批注"));
	m_btnFind.SetWindowText(_T("查找"));
	m_btnFind.SetIconAndText(true);
	m_btnFitPage.SetWindowText(_T("适页"));
	m_btnOutline.SetWindowText(_T("侧栏"));
	m_btnOutline.SetIconAndText(true);
	m_btnMore.SetWindowText(_T("更多"));
	m_btnMore.SetIconAndText(true);
	m_btnPrevMatch.SetWindowText(_T("上个"));
	m_btnNextMatch.SetWindowText(_T("下个"));
	m_btnFirst.SetIconGlyph(0xE892);
	m_btnPrevPage.SetIconGlyph(0xE76B);
	m_btnNextPage.SetIconGlyph(0xE76C);
	m_btnPrint.SetIconGlyph(0xE749);
	m_btnLast.SetIconGlyph(0xE893);
	m_btnFullscreen.SetIconGlyph(0xE740);
	m_btnRotateLeft.SetIconImage(IDR_ROTATE_LEFT_PNG);
	m_btnRotateRight.SetIconImage(IDR_ROTATE_RIGHT_PNG);
	m_btnEdit.SetIconGlyph(0xE70F);
	m_btnCompress.SetIconGlyph(0xE7B8);
	m_btnSnapshot.SetIconGlyph(0xE7A8);
	m_btnPageLayout.SetIconGlyph(0xE89A);
	m_btnAnnotate.SetIconGlyph(0xE929);
	m_btnFind.SetIconGlyph(0xE721);
	m_btnPrevMatch.SetIconGlyph(0xE76B);
	m_btnNextMatch.SetIconGlyph(0xE76C);
	m_btnMore.SetIconGlyph(0xE712);
	m_btnOutline.SetIconGlyph(0xE8FD);
	m_btnMinimize.SetIconGlyph(0xE921);
	m_btnMaximize.SetIconGlyph(0xE922);
	m_btnCloseWindow.SetIconGlyph(0xE8BB);
	m_btnFirst.SetToolTipText(_T("首页"));
	m_btnPrevPage.SetToolTipText(_T("上一页"));
	m_btnNextPage.SetToolTipText(_T("下一页"));
	m_btnPrint.SetToolTipText(_T("打印"));
	m_btnOpen.SetToolTipText(_T("打开 PDF 文件"));
	m_btnZoomOut.SetToolTipText(_T("缩小"));
	m_btnFitWidth.SetToolTipText(_T("适合宽度"));
	m_btnFitPage.SetToolTipText(_T("适合页面"));
	UpdateFitButton();
	m_btnZoomIn.SetToolTipText(_T("放大"));
	m_btnMore.SetToolTipText(_T("更多操作"));
	m_btnOutline.SetToolTipText(_T("显示侧栏：目录 / 缩略图 / 批注 (F9)"));
	m_btnMinimize.SetToolTipText(_T("最小化"));
	m_btnMaximize.SetToolTipText(_T("最大化"));
	m_btnCloseWindow.SetToolTipText(_T("关闭"));
	m_btnLast.SetToolTipText(_T("末页"));
	m_btnFullscreen.SetToolTipText(_T("全屏"));
	m_btnRotateLeft.SetToolTipText(_T("向左旋转"));
	m_btnRotateRight.SetToolTipText(_T("向右旋转"));
	m_btnEdit.SetToolTipText(_T("编辑页面"));
	m_btnCompress.SetToolTipText(_T("压缩 PDF 体积"));
	m_btnSnapshot.SetToolTipText(_T("区域截图 (Ctrl+Shift+S)"));
	m_btnPageLayout.SetToolTipText(_T("切换单页连续 / 双页并排视图"));
	m_btnAnnotate.SetToolTipText(_T("PDF 批注与保存 (Ctrl+S)"));
	UpdatePageLayoutButton();
	m_btnFind.SetToolTipText(_T("查找"));
	m_btnPrevMatch.SetToolTipText(_T("上一个匹配项"));
	m_btnNextMatch.SetToolTipText(_T("下一个匹配项"));
	m_editSearch.SetCueBanner(_T("搜索文档"));

	m_editCurrent.SetWindowText(_T("0"));
	m_pageTotal.SetWindowText(_T("/ 0"));

	m_btnFirst.EnableWindow(TRUE);
	m_btnLast.EnableWindow(TRUE);
	m_btnFullscreen.EnableWindow(TRUE);
	m_btnRotateLeft.EnableWindow(TRUE);
	m_btnRotateRight.EnableWindow(TRUE);
	m_btnEdit.EnableWindow(TRUE);
	m_editCurrent.EnableWindow(TRUE);

	m_btnFirst.SetCornerRadius(6);
	m_btnPrevPage.SetCornerRadius(6);
	m_btnNextPage.SetCornerRadius(6);
	m_btnPrint.SetCornerRadius(6);
	m_btnOpen.SetCornerRadius(5);
	m_btnZoomOut.SetCornerRadius(5);
	m_btnFitWidth.SetCornerRadius(5);
	m_btnFitPage.SetCornerRadius(5);
	m_btnZoomIn.SetCornerRadius(5);
	m_btnMore.SetCornerRadius(5);
	m_btnMinimize.SetCornerRadius(4);
	m_btnMaximize.SetCornerRadius(4);
	m_btnCloseWindow.SetCornerRadius(4);
	m_btnLast.SetCornerRadius(6);
	m_btnFullscreen.SetCornerRadius(6);
	m_btnRotateLeft.SetCornerRadius(6);
	m_btnRotateRight.SetCornerRadius(6);
	m_btnEdit.SetCornerRadius(6);
	m_btnSnapshot.SetCornerRadius(6);
	m_btnPageLayout.SetCornerRadius(6);
	m_btnAnnotate.SetCornerRadius(6);
	m_btnFind.SetCornerRadius(6);
	m_btnPrevMatch.SetCornerRadius(6);
	m_btnNextMatch.SetCornerRadius(6);
}

void CXiaoGongPDFDlg::OnKeyDown(UINT nChar, UINT nRepCnt, UINT nFlags)
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		CDialogEx::OnKeyDown(nChar, nRepCnt, nFlags);
		return;
	}

	const int curPage = pDoc->GetCurrentPage();
	const int totalPages = pDoc->GetTotalPages();

	switch (nChar)
	{
	case VK_LEFT:
	case VK_PRIOR:
		if (curPage > 0)
			GoToPage(GetPrevSpreadPage(curPage), false);
		break;

	case VK_RIGHT:
	case VK_NEXT:
		if (curPage < totalPages - 1)
			GoToPage(GetNextSpreadPage(curPage), false);
		break;

	case VK_HOME:
		if (curPage != 0)
			GoToPage(0);
		break;

	case VK_END:
		if (curPage != totalPages - 1)
			GoToPage(totalPages - 1);
		break;

	default:
		CDialogEx::OnKeyDown(nChar, nRepCnt, nFlags);
		break;
	}
}

BOOL CXiaoGongPDFDlg::PreTranslateMessage(MSG* pMsg)
{
	CPDFDocument* pDoc = GetActiveDocument();
	const bool hasDoc = (pDoc != nullptr && pDoc->IsOpen() && pDoc->GetTotalPages() > 0);

	if (hasDoc && GetSafeHwnd() &&
		(pMsg->hwnd == GetSafeHwnd() || ::IsChild(GetSafeHwnd(), pMsg->hwnd)))
	{
		if (pMsg->message == WM_XBUTTONDOWN || pMsg->message == WM_XBUTTONDBLCLK)
		{
			const WORD xBtn = GET_XBUTTON_WPARAM(pMsg->wParam);
			if (xBtn == XBUTTON1)
			{
				NavigateReadingHistoryBack();
				return TRUE;
			}
			if (xBtn == XBUTTON2)
			{
				NavigateReadingHistoryForward();
				return TRUE;
			}
		}
		else if (pMsg->message == WM_XBUTTONUP)
		{
			const WORD xBtn = GET_XBUTTON_WPARAM(pMsg->wParam);
			if (xBtn == XBUTTON1 || xBtn == XBUTTON2)
				return TRUE;
		}
	}

	if ((pMsg->message == WM_SYSKEYDOWN || pMsg->message == WM_KEYDOWN) &&
		(pMsg->wParam == VK_LEFT || pMsg->wParam == VK_RIGHT))
	{
		const bool altDown = ((GetKeyState(VK_MENU) & 0x8000) != 0) ||
			((HIWORD(pMsg->lParam) & KF_ALTDOWN) != 0);
		const bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
		const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
		if (altDown && !ctrlDown && !shiftDown && !IsEditControlFocused() && !m_inlineAnnotCtrl.IsActive())
		{
			if (hasDoc)
			{
				if (pMsg->wParam == VK_LEFT)
					NavigateReadingHistoryBack();
				else
					NavigateReadingHistoryForward();
			}
			return TRUE;
		}
	}

	if (pMsg->message == WM_LBUTTONDOWN && !m_isFullscreen &&
		m_tabCtrl.GetSafeHwnd() && m_tabCtrl.IsWindowVisible() &&
		pMsg->hwnd == GetSafeHwnd())
	{
		CPoint screenPoint(GET_X_LPARAM(pMsg->lParam), GET_Y_LPARAM(pMsg->lParam));
		::ClientToScreen(pMsg->hwnd, &screenPoint);
		CRect tabRect;
		m_tabCtrl.GetWindowRect(&tabRect);
		if (tabRect.PtInRect(screenPoint) && m_tabCtrl.HitTestTabScreen(screenPoint) < 0)
		{
			StartWindowDrag();
			return TRUE;
		}
	}
	if (pMsg->message == WM_KEYUP && pMsg->wParam == VK_SPACE)
	{
		if (m_spaceKeyDown)
		{
			m_spaceKeyDown = false;
			if (!m_isDragging && m_pdfView.GetSafeHwnd())
			{
				SendMessage(WM_SETCURSOR,
					reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
					MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
			}
		}
	}

	if (pMsg->message == WM_KEYDOWN || pMsg->message == WM_CHAR)
	{
		const HWND hAnnotEdit = m_inlineAnnotCtrl.GetEditHwnd();
		if (m_inlineAnnotCtrl.IsActive() && hAnnotEdit &&
			pMsg->hwnd == hAnnotEdit && pMsg->wParam == VK_RETURN &&
			!(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000))
		{
			if (pMsg->message == WM_KEYDOWN)
				::TranslateMessage(pMsg);
			::DispatchMessage(pMsg);
			return TRUE;
		}
	}

	if (pMsg->message == WM_KEYDOWN)
	{
		if (pMsg->wParam == VK_SPACE && !IsEditControlFocused() &&
			!(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000))
		{
			if (!m_spaceKeyDown)
			{
				m_spaceKeyDown = true;
				if (!m_isDragging && m_pdfView.GetSafeHwnd())
				{
					SendMessage(WM_SETCURSOR,
						reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
						MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
				}
			}
			return TRUE;
		}

		if (pMsg->wParam == VK_ESCAPE)
		{
			if (m_inlineAnnotCtrl.IsActive())
			{
				if (m_inlineAnnotCtrl.IsColorPopupOpen())
					m_inlineAnnotCtrl.CloseColorPopup();
				else
					FinishInlineTextAnnot(false);
				return TRUE;
			}
			if (m_editCurrent.GetSafeHwnd() && ::GetFocus() == m_editCurrent.GetSafeHwnd())
			{
				SyncCurrentPageEditText();
				FocusPdfView();
				return TRUE;
			}
			if (m_areaCapture.IsActive())
			{
				CancelAreaCaptureMode(true);
				return TRUE;
			}
			if (m_isSearching)
			{
				StopSearch();
				RefreshSearchResultsList();
			}
			else if (m_searchToolsVisible)
			{
				OnCloseSearchPopup();
			}
			else if (m_isFullscreen)
			{
				ExitFullscreen();
			}
			else if (m_hasSelection)
			{
				ClearSelection();
				InvalidateSelection();
			}
			return TRUE;
		}

		const bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
		const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
		const bool altDown = (GetKeyState(VK_MENU) & 0x8000) != 0;

		if (m_areaCapture.IsActive() && m_areaCapture.HasCaptureRect() && !IsEditControlFocused() && !altDown)
		{
			if ((!ctrlDown && !shiftDown && pMsg->wParam == VK_RETURN) ||
				(ctrlDown && !shiftDown && pMsg->wParam == 'C'))
			{
				CopyCapturedRegionToClipboard();
				return TRUE;
			}
			if (ctrlDown && !shiftDown && pMsg->wParam == 'S')
			{
				SaveCapturedRegionAsPng();
				return TRUE;
			}
		}

		if (ctrlDown && !shiftDown && !altDown && pMsg->wParam == 'D')
		{
			OnMenuDocProperties();
			return TRUE;
		}

		if (ctrlDown && !shiftDown && !altDown && !m_areaCapture.IsActive() && pMsg->wParam == 'S')
		{
			OnMenuSavePdf();
			return TRUE;
		}

		if (ctrlDown && !shiftDown && !altDown && !IsEditControlFocused())
		{
			if (pMsg->wParam == 'H')
			{
				OnMenuAnnotHighlight();
				return TRUE;
			}
			if (pMsg->wParam == 'U')
			{
				OnMenuAnnotUnderline();
				return TRUE;
			}
			if (pMsg->wParam == 'T')
			{
				OnMenuAnnotTextNote();
				return TRUE;
			}
		}

		if (ctrlDown && shiftDown && !altDown && pMsg->wParam == 'S')
		{
			OnMenuRegionCapture();
			return TRUE;
		}

		if (ctrlDown && shiftDown && !altDown && pMsg->wParam == 'E')
		{
			OnMenuExportImages();
			return TRUE;
		}

		if (ctrlDown && !altDown && !shiftDown && pMsg->wParam == 'Q')
		{
			onMenuExit();
			return TRUE;
		}

		if (ctrlDown && !altDown &&
			((!shiftDown && pMsg->wParam == 'W') || pMsg->wParam == VK_F4))
		{
			if (!m_documents.empty())
				CloseCurrentDocument();
			return TRUE;
		}

		if (ctrlDown && !altDown && pMsg->wParam == VK_TAB)
		{
			const int docCount = static_cast<int>(m_documents.size());
			if (docCount > 1)
			{
				const int cur = (m_activeDocIndex >= 0 && m_activeDocIndex < docCount) ?
					m_activeDocIndex : 0;
				const int next = shiftDown ?
					((cur - 1 + docCount) % docCount) : ((cur + 1) % docCount);
				if (m_tabCtrl.GetSafeHwnd())
				{
					m_tabCtrl.SetCurSel(next);
					m_tabCtrl.UpdateWindow();
				}
				SwitchToDocument(next);
			}
			return TRUE;
		}

		if (ctrlDown && !altDown && !shiftDown && pMsg->wParam == 'G')
		{
			if (m_isFullscreen)
				ExitFullscreen();
			if (m_editCurrent.GetSafeHwnd() && m_editCurrent.IsWindowVisible())
			{
				m_editCurrent.SetFocus();
				m_editCurrent.SetSel(0, -1);
			}
			return TRUE;
		}

		if (ctrlDown && !altDown && !IsEditControlFocused())
		{
			if (pMsg->wParam == VK_OEM_PLUS || pMsg->wParam == VK_ADD)
			{
				if (hasDoc)
					OnBtnZoomIn();
				return TRUE;
			}
			if (pMsg->wParam == VK_OEM_MINUS || pMsg->wParam == VK_SUBTRACT)
			{
				if (hasDoc)
					OnBtnZoomOut();
				return TRUE;
			}
			if (!shiftDown && (pMsg->wParam == '0' || pMsg->wParam == VK_NUMPAD0))
			{
				if (hasDoc)
					OnBtnFitWidth();
				return TRUE;
			}
		}

		if (ctrlDown && pMsg->wParam == 'C')
		{
			if (m_hasSelection && !IsEditControlFocused())
			{
				CopySelectionToClipboard();
				return TRUE;
			}
		}

		if (ctrlDown && pMsg->wParam == 'O')
		{
			onMenuOpen();
			return TRUE;
		}

		if (ctrlDown && pMsg->wParam == 'P')
		{
			onMenuPrint();
			return TRUE;
		}

		if (pMsg->wParam == VK_F9)
		{
			ToggleThumbnailPanel();
			return TRUE;
		}

		if (ctrlDown && shiftDown && pMsg->wParam == 'F')
		{
			m_searchCaseSensitive = !m_searchCaseSensitive;
			if (pDoc && !pDoc->GetSearchKeyword().IsEmpty())
				SearchPDF(pDoc->GetSearchKeyword(), m_searchCaseSensitive);
			else
				SetStatusBarMessage(m_searchCaseSensitive ?
					_T("搜索：区分大小写") : _T("搜索：忽略大小写"));
			return TRUE;
		}

		if (ctrlDown && pMsg->wParam == 'F')
		{
			ShowSearchTools();
			return TRUE;
		}

		if (pMsg->wParam == VK_F3)
		{
			if (shiftDown)
				GoToPrevMatch();
			else
				GoToNextMatch();
			return TRUE;
		}

		if (pMsg->wParam == VK_F11)
		{
			OnBtnFullscreen();
			return TRUE;
		}

		if (ctrlDown && pMsg->wParam == 'L')
		{
			OnBtnRotateLeft();
			return TRUE;
		}

		if (ctrlDown && pMsg->wParam == 'R')
		{
			OnBtnRotateRight();
			return TRUE;
		}

		if (pMsg->wParam == VK_RETURN)
		{
			CWnd* pFocusWnd = GetFocus();
			if (pFocusWnd && pFocusWnd->GetSafeHwnd() == m_editCurrent.GetSafeHwnd())
			{
				if (hasDoc)
				{
					CString strPageNum;
					m_editCurrent.GetWindowText(strPageNum);
					strPageNum.Trim();
					if (!strPageNum.IsEmpty())
					{
						const int pageNum = _ttoi(strPageNum);
						if (pageNum >= 1 && pageNum <= pDoc->GetTotalPages())
						{
							GoToPage(pageNum - 1);
							FocusPdfView();
						}
						else
						{
							SyncCurrentPageEditText();
							m_editCurrent.SetSel(0, -1);

							CString msg;
							msg.Format(_T("页码必须在 1 到 %d 之间"), pDoc->GetTotalPages());
							MessageBox(msg, _T("提示"), MB_OK | MB_ICONINFORMATION);
						}
					}
					else
					{
						SyncCurrentPageEditText();
						FocusPdfView();
					}
				}
				return TRUE;
			}
			else if (pFocusWnd && pFocusWnd->GetSafeHwnd() == m_editSearch.GetSafeHwnd())
			{
				OnBtnFind();
				return TRUE;
			}
		}

		if (!IsEditControlFocused() &&
			(pMsg->wParam == VK_LEFT || pMsg->wParam == VK_RIGHT ||
				pMsg->wParam == VK_PRIOR || pMsg->wParam == VK_NEXT ||
				pMsg->wParam == VK_HOME || pMsg->wParam == VK_END))
		{
			OnKeyDown(static_cast<UINT>(pMsg->wParam), 1, 0);
			return TRUE;
		}
	}

	return CDialogEx::PreTranslateMessage(pMsg);
}

void CXiaoGongPDFDlg::OnGetMinMaxInfo(MINMAXINFO* lpMMI)
{
	CDialogEx::OnGetMinMaxInfo(lpMMI);

	const UINT dpi = GetSafeHwnd() ? GetDpiForHwnd(GetSafeHwnd()) : m_dpi;
	lpMMI->ptMinTrackSize.x = ::DpiScale(APP_MINWIDTH, dpi);
	lpMMI->ptMinTrackSize.y = ::DpiScale(APP_MINHEIGHT, dpi);

	if (m_isFullscreen || !GetSafeHwnd())
		return;

	MONITORINFO monitorInfo = { sizeof(MONITORINFO) };
	HMONITOR hMonitor = ::MonitorFromWindow(GetSafeHwnd(), MONITOR_DEFAULTTONEAREST);
	if (::GetMonitorInfo(hMonitor, &monitorInfo))
	{
		const RECT& monitor = monitorInfo.rcMonitor;
		const RECT& work = monitorInfo.rcWork;
		RECT frame = { 0, 0, 0, 0 };
		AdjustWindowRectExForDpiCompat(&frame, GetStyle(), FALSE, GetExStyle(), dpi);
		lpMMI->ptMaxPosition.x = work.left - monitor.left + frame.left;
		lpMMI->ptMaxPosition.y = work.top - monitor.top + frame.top;
		lpMMI->ptMaxSize.x = work.right - work.left + frame.right - frame.left;
		lpMMI->ptMaxSize.y = work.bottom - work.top + frame.bottom - frame.top;
	}
}

void CXiaoGongPDFDlg::EnterFullscreen()
{
	if (m_isFullscreen)
		return;

	m_wasMaximized = (IsZoomed() != FALSE);
	GetWindowRect(&m_windowRect);

	CPDFDocument* pDoc = GetActiveDocument();
	if (pDoc && pDoc->IsOpen())
	{
		m_savedZoomMode = pDoc->GetZoomMode();
		m_savedCustomZoom = pDoc->GetCustomZoom();
		m_savedPanOffset = CPoint(pDoc->GetHorizontalScrollPosition(), pDoc->GetScrollPosition());
		m_savedScrollPosition = pDoc->GetScrollPosition();
		m_savedUniformScale = pDoc->GetUniformScale();
		m_savedFullscreenPage = pDoc->GetCurrentPage();
	}
	else
	{
		m_savedFullscreenPage = -1;
	}

	CRect monitorRect(0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN));
	MONITORINFO monitorInfo = { sizeof(MONITORINFO) };
	HMONITOR hMonitor = ::MonitorFromWindow(GetSafeHwnd(), MONITOR_DEFAULTTONEAREST);
	if (::GetMonitorInfo(hMonitor, &monitorInfo))
		monitorRect = monitorInfo.rcMonitor;

	m_isFullscreen = true;
	KillTimer(TIMER_ID_RESIZE_DEBOUNCE);

	if (m_wasMaximized)
		ShowWindow(SW_RESTORE);

	ModifyStyle(WS_CAPTION | WS_THICKFRAME, 0, SWP_FRAMECHANGED);
	SetControlsVisible(false);

	SetWindowPos(NULL, monitorRect.left, monitorRect.top,
		monitorRect.Width(), monitorRect.Height(), SWP_NOZORDER);

	if (m_pdfView.GetSafeHwnd())
		m_pdfView.MoveWindow(0, 0, monitorRect.Width(), monitorRect.Height());
	if (m_pdfVerticalScrollBar.GetSafeHwnd())
		m_pdfVerticalScrollBar.ShowWindow(SW_HIDE);
	if (m_pdfHorizontalScrollBar.GetSafeHwnd())
		m_pdfHorizontalScrollBar.ShowWindow(SW_HIDE);
	if (m_pdfScrollCorner.GetSafeHwnd())
		m_pdfScrollCorner.ShowWindow(SW_HIDE);

	if (pDoc && pDoc->IsOpen() && pDoc->GetCurrentPage() >= 0 && pDoc->GetCurrentPage() < pDoc->GetTotalPages())
	{
		pDoc->SetZoom(0.5f, ZOOM_CUSTOM);
		SetZoom(1.0f, ZOOM_FIT_PAGE);
	}
	FocusPdfView();
}

void CXiaoGongPDFDlg::ExitFullscreen()
{
	if (!m_isFullscreen)
		return;

	CPDFDocument* pDoc = GetActiveDocument();
	const bool hasDoc = (pDoc != nullptr && pDoc->IsOpen() && pDoc->GetCurrentPage() >= 0);
	const bool pageChangedInFullscreen = hasDoc &&
		(m_savedFullscreenPage >= 0 && pDoc->GetCurrentPage() != m_savedFullscreenPage);

	if (hasDoc)
	{
		pDoc->RestoreReadingZoom(m_savedZoomMode, m_savedCustomZoom, m_savedUniformScale);
		m_panOffset = CPoint(0, 0);
		if (!pageChangedInFullscreen)
		{
			pDoc->SetHorizontalScrollPosition(max(0, m_savedPanOffset.x));
			pDoc->SetScrollPosition(max(0, m_savedScrollPosition));
		}
		else
		{
			pDoc->SetHorizontalScrollPosition(0);
			pDoc->SetScrollPosition(0);
		}
	}

	ModifyStyle(0, WS_THICKFRAME, SWP_FRAMECHANGED);
	m_isFullscreen = false;
	SetControlsVisible(true);

	m_suppressResizeRender = true;
	if (m_wasMaximized)
	{
		if (m_lastNormalWindowRect.Width() >= MinWindowWidth() &&
			m_lastNormalWindowRect.Height() >= MinWindowHeight())
		{
			SetWindowPos(NULL, m_lastNormalWindowRect.left, m_lastNormalWindowRect.top,
				m_lastNormalWindowRect.Width(), m_lastNormalWindowRect.Height(),
				SWP_NOZORDER | SWP_NOACTIVATE);
		}
		ShowWindow(SW_MAXIMIZE);
		CRect clientRect;
		GetClientRect(&clientRect);
		SendMessage(WM_SIZE, SIZE_MAXIMIZED,
			MAKELPARAM(clientRect.Width(), clientRect.Height()));
	}
	else
	{
		SetWindowPos(NULL, m_windowRect.left, m_windowRect.top,
			m_windowRect.Width(), m_windowRect.Height(), SWP_NOZORDER);
	}
	m_suppressResizeRender = false;

	KillTimer(TIMER_ID_RESIZE_DEBOUNCE);

	if (hasDoc)
	{
		if (m_savedUniformScale > 0.0f)
			pDoc->SetUniformScale(m_savedUniformScale);
		CalculatePagePositions(false);

		CRect viewRect;
		m_pdfView.GetClientRect(&viewRect);
		const int maxScroll = max(0, m_layoutEngine.GetTotalScrollHeight() - viewRect.Height());
		const auto& rowTops = m_layoutEngine.GetPageRowTops();
		const int curPage = pDoc->GetCurrentPage();
		if (pageChangedInFullscreen && curPage < static_cast<int>(rowTops.size()))
			pDoc->SetScrollPosition(max(0, min(rowTops[curPage], maxScroll)));
		else
			pDoc->SetScrollPosition(max(0, min(m_savedScrollPosition, maxScroll)));
		pDoc->SetHorizontalScrollPosition(pageChangedInFullscreen ? 0 : max(0, m_savedPanOffset.x));

		UpdateScrollBar();
		RenderVisiblePages();
		SaveCurrentPageZoomState();
		UpdateZoomStatus();
	}

	m_savedFullscreenPage = -1;
	FocusPdfView();
	Invalidate(FALSE);
	UpdateWindow();
}

void CXiaoGongPDFDlg::SaveCurrentPageZoomState()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen())
		return;
	const int curPage = pDoc->GetCurrentPage();
	if (curPage < 0 || curPage >= pDoc->GetTotalPages())
		return;

	pDoc->SetPanOffset(CPoint(pDoc->GetHorizontalScrollPosition(), 0));
	pDoc->SaveCurrentPageZoomState();
}

void CXiaoGongPDFDlg::RestorePageZoomState(int pageNumber)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pageNumber < 0 || pageNumber >= pDoc->GetTotalPages())
		return;

	pDoc->RestorePageZoomState(pageNumber);
	const ZoomMode zMode = pDoc->GetZoomMode();
	if (zMode == ZOOM_FIT_PAGE || zMode == ZOOM_FIT_WIDTH)
	{
		m_nextFitMode = (zMode == ZOOM_FIT_PAGE) ? ZOOM_FIT_WIDTH : ZOOM_FIT_PAGE;
		UpdateFitButton();
	}
	m_panOffset = CPoint(0, 0);
}

::PageZoomState CXiaoGongPDFDlg::GetPageZoomState(int pageNumber) const
{
	const CPDFDocument* pDoc = GetActiveDocument();
	return pDoc ? pDoc->GetPageZoomState(pageNumber) : ::PageZoomState();
}

float CXiaoGongPDFDlg::GetCurrentZoomBaseForStep() const
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || !m_pdfView.GetSafeHwnd())
		return 1.0f;

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	return m_layoutEngine.ComputeZoomBaseForStep(pDoc, viewRect.Size(), m_dpi);
}

void CXiaoGongPDFDlg::OnBtnZoomOut()
{
	const float baseZoom = GetCurrentZoomBaseForStep();
	SetZoom(max(0.25f, baseZoom / 1.1f), ZOOM_CUSTOM);
}

void CXiaoGongPDFDlg::OnBtnFitWidth()
{
	SetZoom(1.0f, ZOOM_FIT_WIDTH);
}

void CXiaoGongPDFDlg::OnBtnFitPage()
{
	SetZoom(1.0f, ZOOM_FIT_PAGE);
}

void CXiaoGongPDFDlg::OnBtnToggleFit()
{
	SetZoom(1.0f, m_nextFitMode);
}

void CXiaoGongPDFDlg::UpdateFitButton()
{
	if (!m_btnFitPage.GetSafeHwnd())
		return;
	const bool fitPageNext = (m_nextFitMode == ZOOM_FIT_PAGE);
	m_btnFitPage.SetWindowText(fitPageNext ? _T("适页") : _T("适宽"));
	m_btnFitPage.SetToolTipText(fitPageNext ? _T("适合页面") : _T("适合宽度"));
}

void CXiaoGongPDFDlg::OnBtnZoomIn()
{
	const float baseZoom = GetCurrentZoomBaseForStep();
	SetZoom(min(4.0f, baseZoom * 1.1f), ZOOM_CUSTOM);
}

void CXiaoGongPDFDlg::OnBtnMore()
{
	CMenu menu;
	if (!menu.CreatePopupMenu())
		return;

	const auto& recentFiles = m_sessionStore.GetRecentFiles();
	if (!recentFiles.empty())
	{
		CMenu recent;
		if (recent.CreatePopupMenu())
		{
			const int count = min(static_cast<int>(recentFiles.size()), RECENT_FILE_NUMS);
			for (int i = 0; i < count; ++i)
			{
				CString fileName = recentFiles[i];
				const int slash = max(fileName.ReverseFind(_T('\\')), fileName.ReverseFind(_T('/')));
				if (slash >= 0)
					fileName = fileName.Mid(slash + 1);
				fileName.Replace(_T("&"), _T("&&"));
				CString label;
				label.Format(_T("%d  %s"), i + 1, fileName.GetString());
				recent.AppendMenu(MF_STRING, ID_MENU_RECENT_FILE_1 + i, label);
			}
			if (menu.AppendMenu(MF_POPUP,
				reinterpret_cast<UINT_PTR>(recent.GetSafeHmenu()), _T("最近打开")))
			{
				recent.Detach();
				menu.AppendMenu(MF_SEPARATOR);
			}
		}
	}

	const CPDFDocument* pDoc = GetActiveDocument();
	const bool hasDoc = (pDoc != nullptr && pDoc->IsOpen() && pDoc->GetTotalPages() > 0);
	bool hasOverflowItems = false;
	auto appendOverflowItem = [&](UINT flags, UINT_PTR id, LPCTSTR label)
	{
		menu.AppendMenu(MF_STRING | flags, id, label);
		hasOverflowItems = true;
	};
	const UINT docFlag = hasDoc ? 0 : MF_GRAYED;
	if (m_btnOpen.GetSafeHwnd() && !m_btnOpen.IsWindowVisible())
		appendOverflowItem(0, ID_MENU_OPEN, _T("打开"));
	if (m_btnOutline.GetSafeHwnd() && !m_btnOutline.IsWindowVisible())
		appendOverflowItem(docFlag | (m_outlineVisible ? MF_CHECKED : 0),
			IDC_CHECK_THUMBNAIL, _T("侧栏"));
	if (m_btnFind.GetSafeHwnd() && !m_btnFind.IsWindowVisible())
		appendOverflowItem(docFlag, IDC_BTN_FIND, _T("查找"));
	if (m_btnZoomOut.GetSafeHwnd() && !m_btnZoomOut.IsWindowVisible())
		appendOverflowItem(docFlag, IDC_BTN_ZOOM_OUT, _T("缩小"));
	if (m_btnZoomIn.GetSafeHwnd() && !m_btnZoomIn.IsWindowVisible())
		appendOverflowItem(docFlag, IDC_BTN_ZOOM_IN, _T("放大"));
	if (m_btnFitPage.GetSafeHwnd() && !m_btnFitPage.IsWindowVisible())
	{
		appendOverflowItem(docFlag, IDC_BTN_FIT_PAGE,
			m_nextFitMode == ZOOM_FIT_PAGE ? _T("适合页面") : _T("适合宽度"));
	}
	if (m_btnPrint.GetSafeHwnd() && !m_btnPrint.IsWindowVisible())
		appendOverflowItem(docFlag, ID_MENU_PRINT, _T("打印"));
	if (m_btnRotateRight.GetSafeHwnd() && !m_btnRotateRight.IsWindowVisible())
		appendOverflowItem(docFlag, IDC_BTN_ROTATE_RIGHT, _T("向右旋转"));
	if (m_btnEdit.GetSafeHwnd() && !m_btnEdit.IsWindowVisible())
		appendOverflowItem(docFlag, IDC_BTN_EDIT, _T("编辑页面"));
	if (m_btnCompress.GetSafeHwnd() && !m_btnCompress.IsWindowVisible())
		appendOverflowItem(docFlag, IDC_BTN_COMPRESS, _T("压缩 PDF"));
	if (m_btnFirst.GetSafeHwnd() && !m_btnFirst.IsWindowVisible())
		appendOverflowItem(docFlag, IDC_BTN_FIRST, _T("首页"));
	if (m_btnLast.GetSafeHwnd() && !m_btnLast.IsWindowVisible())
		appendOverflowItem(docFlag, IDC_BTN_LAST, _T("末页"));
	if (m_btnFullscreen.GetSafeHwnd() && !m_btnFullscreen.IsWindowVisible())
		appendOverflowItem(0, IDC_BTN_FULLSCREEN, _T("全屏"));
	if (hasOverflowItems)
		menu.AppendMenu(MF_SEPARATOR);

	const PageLayoutMode curLayout = pDoc ? pDoc->GetLayoutMode() : LAYOUT_SINGLE_CONTINUOUS;
	CMenu layoutMenu;
	if (layoutMenu.CreatePopupMenu())
	{
		layoutMenu.AppendMenu(MF_STRING | docFlag, ID_MENU_LAYOUT_SINGLE, _T("单页连续视图"));
		layoutMenu.AppendMenu(MF_STRING | docFlag, ID_MENU_LAYOUT_TWO_PAGE, _T("双页并排视图"));
		layoutMenu.CheckMenuRadioItem(ID_MENU_LAYOUT_SINGLE, ID_MENU_LAYOUT_TWO_PAGE,
			ID_MENU_LAYOUT_SINGLE + static_cast<int>(curLayout), MF_BYCOMMAND);
		if (menu.AppendMenu(MF_POPUP, reinterpret_cast<UINT_PTR>(layoutMenu.GetSafeHmenu()),
			_T("页面视图")))
		{
			layoutMenu.Detach();
		}
	}

	CMenu readingMenu;
	if (readingMenu.CreatePopupMenu())
	{
		readingMenu.AppendMenu(MF_STRING, ID_MENU_READING_NORMAL, _T("正常"));
		readingMenu.AppendMenu(MF_STRING, ID_MENU_READING_NIGHT, _T("夜间（智能保色）"));
		readingMenu.AppendMenu(MF_STRING, ID_MENU_READING_DARK_SOFT, _T("深色柔和（保留原色）"));
		readingMenu.AppendMenu(MF_STRING, ID_MENU_READING_EYE, _T("护眼"));
		readingMenu.CheckMenuRadioItem(ID_MENU_READING_NORMAL, ID_MENU_READING_DARK_SOFT,
			ID_MENU_READING_NORMAL + static_cast<int>(m_readingMode), MF_BYCOMMAND);
		if (menu.AppendMenu(MF_POPUP, reinterpret_cast<UINT_PTR>(readingMenu.GetSafeHmenu()),
			_T("阅读模式")))
		{
			readingMenu.Detach();
		}
	}
	menu.AppendMenu(MF_SEPARATOR);
	menu.AppendMenu(MF_STRING | docFlag, ID_MENU_SAVE_SELECTED_PDF, _T("选择页面保存为新 PDF..."));
	menu.AppendMenu(MF_STRING | docFlag, ID_MENU_EXPORT_IMAGES, _T("导出页面为图片..."));
	menu.AppendMenu(MF_SEPARATOR);
	menu.AppendMenu(MF_STRING, ID_MENU_SHORTCUTS, _T("快捷键"));
	menu.AppendMenu(MF_STRING, ID_MENU_SET_DEFAULT, _T("设为默认 PDF 阅读器"));
	menu.AppendMenu(MF_SEPARATOR);
	menu.AppendMenu(MF_STRING, ID_MENU_ABOUT, _T("关于"));
	menu.AppendMenu(MF_SEPARATOR);
	menu.AppendMenu(MF_STRING, ID_MENU_EXIT, _T("退出"));

	CRect buttonRect;
	m_btnMore.GetWindowRect(&buttonRect);
	const UINT command = static_cast<UINT>(menu.TrackPopupMenu(
		TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
		buttonRect.right, buttonRect.bottom, this));
	if (command != 0)
		PostMessage(WM_COMMAND, MAKEWPARAM(command, 0));
}

void CXiaoGongPDFDlg::OnReadingMode(UINT nID)
{
	if (nID < ID_MENU_READING_NORMAL || nID > ID_MENU_READING_DARK_SOFT)
		return;
	ApplyReadingMode(static_cast<ReadingMode>(nID - ID_MENU_READING_NORMAL));
	AfxGetApp()->WriteProfileInt(_T("Appearance"), _T("ReadingMode"), m_readingMode);
}

void CXiaoGongPDFDlg::ApplyReadingMode(ReadingMode mode)
{
	m_readingMode = mode;
	m_pdfView.SetReadingMode(mode);
	const bool dark = IsDarkReadingMode(mode);
	m_pdfVerticalScrollBar.SetDark(dark);
	m_pdfHorizontalScrollBar.SetDark(dark);
	m_sidebarHeader.SetDark(dark);
	m_thumbnailListWnd.SetDark(dark);
	m_annotListWnd.SetDark(dark);
	if (m_thumbnailListWnd.GetSafeHwnd() && m_thumbnailListWnd.IsWindowVisible())
	{
		m_thumbnailListWnd.Invalidate(FALSE);
		m_thumbnailListWnd.TriggerVisibleRender();
	}

	const COLORREF tab = dark ? RGB(36, 39, 43) : RGB(230, 238, 253);
	const COLORREF toolbar = dark ? RGB(39, 43, 47) : RGB(255, 255, 255);
	const COLORREF hover = dark ? RGB(55, 65, 72) : RGB(236, 244, 255);
	const COLORREF pressed = dark ? RGB(69, 82, 91) : RGB(219, 235, 255);
	const COLORREF text = dark ? RGB(226, 231, 235) : RGB(32, 33, 36);
	const COLORREF searchPopupBg = dark ? RGB(50, 54, 58) : RGB(255, 255, 255);

	m_whiteBrush.DeleteObject();
	m_whiteBrush.CreateSolidBrush(tab);
	m_toolbarBrush.DeleteObject();
	m_toolbarBrush.CreateSolidBrush(toolbar);
	m_searchPopupBrush.DeleteObject();
	m_searchPopupBrush.CreateSolidBrush(searchPopupBg);
	m_tabCtrl.SetColors(tab, dark ? RGB(49, 54, 59) : RGB(240, 246, 255),
		dark ? toolbar : RGB(250, 252, 255));
	if (m_outlineTree.GetSafeHwnd())
	{
		m_outlineTree.SetBkColor(toolbar);
		m_outlineTree.SetTextColor(text);
		m_outlineTree.Invalidate(FALSE);
	}
	if (m_searchResultsList.GetSafeHwnd())
	{
		m_searchResultsList.SetBkColor(toolbar);
		m_searchResultsList.SetTextBkColor(toolbar);
		m_searchResultsList.SetTextColor(text);
		m_searchResultsList.Invalidate(FALSE);
	}
	CCustomButton* buttons[] = { &m_btnOpen, &m_btnZoomOut, &m_btnFitWidth,
		&m_btnFitPage, &m_btnZoomIn, &m_btnOutline, &m_btnFirst, &m_btnLast,
		&m_btnPrevPage, &m_btnNextPage, &m_btnPrint, &m_btnSnapshot,
		&m_btnPageLayout, &m_btnAnnotate,
		&m_btnFullscreen, &m_btnRotateLeft, &m_btnRotateRight, &m_btnEdit, &m_btnCompress,
		&m_btnFind, &m_btnPrevMatch, &m_btnNextMatch, &m_btnMore,
		&m_btnCloseSearchResults };
	for (CCustomButton* pButton : buttons)
	{
		pButton->SetColors(toolbar, hover, pressed);
		pButton->SetTextColor(text);
	}
	CCustomButton* popupButtons[] = { &m_btnPrevMatch, &m_btnNextMatch, &m_btnCloseSearchPopup };
	for (CCustomButton* pButton : popupButtons)
	{
		pButton->SetColors(dark ? RGB(50, 54, 58) : RGB(255, 255, 255),
			dark ? RGB(65, 72, 80) : RGB(232, 241, 252),
			dark ? RGB(78, 86, 95) : RGB(211, 229, 250));
		pButton->SetTextColor(text);
	}
	UpdateOutlineButtonColors();
	UpdateSnapshotButtonColors();
	UpdatePageLayoutButton();
	UpdateAnnotateButtonColors();
	CCustomButton* titleButtons[] = { &m_btnMinimize, &m_btnMaximize };
	for (CCustomButton* pButton : titleButtons)
	{
		pButton->SetColors(tab, dark ? RGB(55, 60, 65) : RGB(213, 228, 251),
			dark ? RGB(72, 78, 84) : RGB(198, 220, 251));
		pButton->SetTextColor(text);
	}
	m_btnCloseWindow.SetColors(tab, RGB(232, 38, 51), RGB(192, 25, 38));
	m_btnCloseWindow.SetTextColor(text);

	BOOL enabled = dark ? TRUE : FALSE;
	if (FAILED(DwmSetWindowAttribute(GetSafeHwnd(), 20, &enabled, sizeof(enabled))))
		DwmSetWindowAttribute(GetSafeHwnd(), 19, &enabled, sizeof(enabled));
	Invalidate(FALSE);
	if (m_toolbar.GetSafeHwnd()) m_toolbar.Invalidate(FALSE);
	if (m_statusBar.GetSafeHwnd()) m_statusBar.Invalidate(FALSE);
	if (m_zoomStatus.GetSafeHwnd()) m_zoomStatus.Invalidate(FALSE);
	if (m_pageTotal.GetSafeHwnd()) m_pageTotal.Invalidate(FALSE);
	if (m_searchResultsHeader.GetSafeHwnd()) m_searchResultsHeader.Invalidate(FALSE);
	if (m_editCurrent.GetSafeHwnd()) m_editCurrent.Invalidate(FALSE);
	if (m_editSearch.GetSafeHwnd()) m_editSearch.Invalidate(FALSE);
	if (m_searchPopup.GetSafeHwnd()) m_searchPopup.Invalidate(FALSE);
	if (m_searchMatchCount.GetSafeHwnd()) m_searchMatchCount.Invalidate(FALSE);
	if (m_pdfScrollCorner.GetSafeHwnd()) m_pdfScrollCorner.Invalidate(FALSE);

	if (HasActiveOpenDocument() && m_pdfView.GetSafeHwnd())
		RenderVisiblePages();
}

void CXiaoGongPDFDlg::UpdateOutlineButtonColors()
{
	const bool dark = IsDarkReadingMode(m_readingMode);
	m_btnOutline.SetColors(
		m_outlineVisible ? (dark ? RGB(65, 82, 88) : RGB(221, 235, 252)) :
			(dark ? RGB(39, 43, 47) : RGB(255, 255, 255)),
		dark ? RGB(55, 65, 72) : RGB(236, 244, 255),
		dark ? RGB(69, 82, 91) : RGB(219, 235, 255));
}

void CXiaoGongPDFDlg::UpdateSnapshotButtonColors()
{
	if (!m_btnSnapshot.GetSafeHwnd())
		return;
	const bool dark = IsDarkReadingMode(m_readingMode);
	m_btnSnapshot.SetColors(
		m_areaCapture.IsActive() ? (dark ? RGB(65, 82, 88) : RGB(221, 235, 252)) :
			(dark ? RGB(39, 43, 47) : RGB(255, 255, 255)),
		dark ? RGB(55, 65, 72) : RGB(236, 244, 255),
		dark ? RGB(69, 82, 91) : RGB(219, 235, 255));
}

void CXiaoGongPDFDlg::UpdatePageLayoutButton()
{
	if (!m_btnPageLayout.GetSafeHwnd())
		return;
	const bool dark = IsDarkReadingMode(m_readingMode);
	const CPDFDocument* pDoc = GetActiveDocument();
	const bool twoPageActive = (pDoc && pDoc->GetLayoutMode() == LAYOUT_TWO_PAGE_SPREAD);
	m_btnPageLayout.SetIconGlyph(twoPageActive ? 0xE89A : 0xE7C3);
	m_btnPageLayout.SetToolTipText(twoPageActive ?
		_T("当前：双页并排视图（点击切换为单页连续）") :
		_T("当前：单页连续视图（点击切换为双页并排）"));

	m_btnPageLayout.SetColors(
		twoPageActive ? (dark ? RGB(65, 82, 88) : RGB(221, 235, 252)) :
			(dark ? RGB(39, 43, 47) : RGB(255, 255, 255)),
		dark ? RGB(55, 65, 72) : RGB(236, 244, 255),
		dark ? RGB(69, 82, 91) : RGB(219, 235, 255));
	m_btnPageLayout.Invalidate(FALSE);
}

void CXiaoGongPDFDlg::UpdateAnnotateButtonColors()
{
	if (!m_btnAnnotate.GetSafeHwnd())
		return;
	const bool dark = IsDarkReadingMode(m_readingMode);
	const CPDFDocument* pDoc = GetActiveDocument();
	const bool hasDirty = (pDoc && pDoc->HasUnsavedAnnotations());
	m_btnAnnotate.SetColors(
		hasDirty ? (dark ? RGB(65, 82, 88) : RGB(221, 235, 252)) :
			(dark ? RGB(39, 43, 47) : RGB(255, 255, 255)),
		dark ? RGB(55, 65, 72) : RGB(236, 244, 255),
		dark ? RGB(69, 82, 91) : RGB(219, 235, 255));
	m_btnAnnotate.Invalidate(FALSE);
}

void CXiaoGongPDFDlg::UpdateDocumentDirtyTitle()
{
	UpdateTabControl();
	if (m_tabCtrl.GetSafeHwnd())
		m_tabCtrl.Invalidate(FALSE);
	if (const CPDFDocument* pDoc = GetActiveDocument())
	{
		CString title;
		title.Format(pDoc->HasUnsavedAnnotations() ?
			_T("小龚PDF阅读器 - * %s") : _T("小龚PDF阅读器 - %s"),
			pDoc->GetFileName().GetString());
		SetWindowText(title);
	}
	UpdateAnnotateButtonColors();
}

void CXiaoGongPDFDlg::OnBtnMinimize()
{
	ShowWindow(SW_MINIMIZE);
}

void CXiaoGongPDFDlg::OnBtnMaximize()
{
	ShowWindow(IsZoomed() ? SW_RESTORE : SW_MAXIMIZE);
}

void CXiaoGongPDFDlg::OnBtnCloseWindow()
{
	PostMessage(WM_CLOSE);
}

void CXiaoGongPDFDlg::SetZoom(float zoom, ZoomMode mode)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return;

	if (!m_isFullscreen && (mode == ZOOM_FIT_PAGE || mode == ZOOM_FIT_WIDTH))
	{
		m_nextFitMode = (mode == ZOOM_FIT_PAGE) ? ZOOM_FIT_WIDTH : ZOOM_FIT_PAGE;
		UpdateFitButton();
	}

	if (pDoc->GetZoomMode() == mode && fabs(pDoc->GetCustomZoom() - zoom) < 0.001f)
		return;

	pDoc->SetZoom(zoom, mode);
	ClearActiveCaptureRect();

	if (mode != ZOOM_CUSTOM)
		ResetPanOffset();

	if (!m_isFullscreen)
		SaveCurrentPageZoomState();

	float scrollRatio = 0.0f;
	const int oldTotalH = m_layoutEngine.GetTotalScrollHeight();
	if (oldTotalH > 0)
		scrollRatio = static_cast<float>(pDoc->GetScrollPosition()) / oldTotalH;

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);

	CalculatePagePositions();

	const int newTotalH = m_layoutEngine.GetTotalScrollHeight();
	if (newTotalH > 0)
	{
		const int maxScroll = max(0, newTotalH - viewRect.Height());
		const int nextPos = max(0, min(static_cast<int>(scrollRatio * newTotalH), maxScroll));
		pDoc->SetScrollPosition(nextPos);
	}

	UpdateScrollBar();
	RenderVisiblePages();
	UpdateStatusBar();
}

void CXiaoGongPDFDlg::onMenuPrint()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		MessageBox(_T("请先打开PDF文档"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}

	ScopedFileWatchSuspend suspendFileWatch(this);

	CCustomPrintDlg printDlg(pDoc->GetTotalPages(), this);
	if (printDlg.DoModal() == IDOK)
	{
		pDoc = GetActiveDocument();
		if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		{
			MessageBox(_T("文档已关闭或不可用，打印已取消。"), _T("提示"), MB_OK | MB_ICONINFORMATION);
			return;
		}

		const int docTotalPages = pDoc->GetTotalPages();
		if (!printDlg.m_bPrintAll)
		{
			printDlg.m_pageFrom = max(1, min(printDlg.m_pageFrom, docTotalPages));
			printDlg.m_pageTo = max(1, min(printDlg.m_pageTo, docTotalPages));
			if (printDlg.m_pageFrom > printDlg.m_pageTo)
			{
				MessageBox(_T("打印页码范围无效，请重试。"), _T("提示"), MB_OK | MB_ICONWARNING);
				return;
			}
		}

		const std::vector<int> pagesToPrint = printDlg.BuildSelectedPages(docTotalPages);
		if (pagesToPrint.empty())
		{
			MessageBox(_T("所选页码范围内没有符合奇偶页筛选条件的页面。"),
				_T("提示"), MB_OK | MB_ICONWARNING);
			return;
		}

		DEVMODE* pDevMode = printDlg.GetDevMode();
		if (pDevMode)
		{
			pDevMode->dmFields |= DM_COPIES;
			pDevMode->dmCopies = 1;
		}

		HDC hPrinterDC = CreateDC(NULL, printDlg.m_printerName, NULL, pDevMode);
		if (!hPrinterDC)
		{
			MessageBox(_T("无法获取打印机设备"), _T("错误"), MB_OK | MB_ICONERROR);
			return;
		}

		CDC dcPrint;
		dcPrint.Attach(hPrinterDC);
		const int horRes = dcPrint.GetDeviceCaps(HORZRES);
		const int verRes = dcPrint.GetDeviceCaps(VERTRES);

		DOCINFO di = {};
		di.cbSize = sizeof(DOCINFO);
		di.lpszDocName = _T("小龚PDF阅读器 打印");

		if (dcPrint.StartDoc(&di) < 0)
		{
			MessageBox(_T("无法开始打印"), _T("错误"), MB_OK | MB_ICONERROR);
			dcPrint.DeleteDC();
			return;
		}

		CProgressDlg progress(this);
		progress.SetLoadCancelNotification(false);
		if (!progress.Create(IDD_PROGRESS_DIALOG, this))
		{
			dcPrint.AbortDoc();
			dcPrint.DeleteDC();
			MessageBox(_T("无法创建打印进度窗口"), _T("错误"), MB_OK | MB_ICONERROR);
			return;
		}
		progress.SetWindowText(_T("正在打印"));
		progress.SetIndeterminate(false);
		progress.ShowWindow(SW_SHOW);
		EnableWindow(FALSE);
		progress.EnableWindow(TRUE);

		long long completedPages = 0;
		const long long totalPagesToPrint =
			static_cast<long long>(pagesToPrint.size()) * printDlg.m_copies;
		auto printPage = [&](int pageNum) -> bool
		{
			CString status;
			status.Format(_T("正在打印第 %d 页 (%lld / %lld)"), pageNum + 1,
				completedPages + 1, totalPagesToPrint);
			progress.SetStatus(status);
			progress.UpdateWindow();
			if (!PrintPDFPageToDC(dcPrint, pDoc->GetContext(), pDoc->GetDocument(), pageNum,
				pDoc->GetPageRotation(pageNum), m_renderLock, horRes, verRes))
			{
				return false;
			}
			++completedPages;
			progress.SetProgress(static_cast<int>(completedPages * 100LL / totalPagesToPrint));
			MSG message;
			while (::PeekMessage(&message, progress.GetSafeHwnd(), 0, 0, PM_REMOVE))
			{
				if (!progress.IsDialogMessage(&message))
				{
					::TranslateMessage(&message);
					::DispatchMessage(&message);
				}
			}
			return !progress.IsCancelled();
		};
		auto closeProgress = [&]()
		{
			EnableWindow(TRUE);
			progress.DestroyWindow();
			SetActiveWindow();
		};

		bool failed = false;
		int failedPage = -1;
		bool cancelled = false;

		try
		{
			const int totalCopies = printDlg.m_copies;
			if (printDlg.m_bCollate)
			{
				for (int copy = 0; copy < totalCopies && !failed; copy++)
				{
					for (int pageNum : pagesToPrint)
					{
						if (failed)
							break;
						failed = !printPage(pageNum);
						if (failed)
							failedPage = pageNum;
					}
				}
			}
			else
			{
				for (int pageNum : pagesToPrint)
				{
					if (failed)
						break;
					for (int copy = 0; copy < totalCopies && !failed; copy++)
					{
						failed = !printPage(pageNum);
						if (failed)
							failedPage = pageNum;
					}
				}
			}

			cancelled = progress.IsCancelled();
			closeProgress();
			if (failed || cancelled)
			{
				dcPrint.AbortDoc();
				if (!cancelled)
				{
					CString message;
					message.Format(_T("第 %d 页打印失败，任务已取消。"), failedPage + 1);
					MessageBox(message, _T("错误"), MB_OK | MB_ICONERROR);
				}
			}
			else if (dcPrint.EndDoc() < 0)
			{
				MessageBox(_T("打印机未能完成任务。"), _T("错误"), MB_OK | MB_ICONERROR);
			}
			else
			{
				MessageBox(_T("打印任务已发送到打印机"), _T("提示"), MB_OK | MB_ICONINFORMATION);
			}
		}
		catch (...)
		{
			if (progress.GetSafeHwnd())
				closeProgress();
			dcPrint.AbortDoc();
			MessageBox(_T("打印过程中发生错误"), _T("错误"), MB_OK | MB_ICONERROR);
		}

		dcPrint.DeleteDC();
	}
}

void CXiaoGongPDFDlg::onMenuRecentFile(UINT nID)
{
	OpenRecentFileAt(static_cast<int>(nID - ID_MENU_RECENT_FILE_1));
}

void CXiaoGongPDFDlg::OpenRecentFileAt(int index)
{
	const auto& recent = m_sessionStore.GetRecentFiles();
	if (index < 0 || index >= static_cast<int>(recent.size()))
		return;

	const CString filePath = recent[index];
	if (!PdfPathFileExists(filePath))
	{
		MessageBox(_T("文件不存在或已被删除"), _T("错误"), MB_OK | MB_ICONERROR);
		m_sessionStore.RemoveRecentFileAt(index);
		if (m_documents.empty() && m_pdfView.GetSafeHwnd())
			m_pdfView.Invalidate(FALSE);
		return;
	}

	OpenPDFInNewTab(filePath);
}

void CXiaoGongPDFDlg::RemoveRecentFileAt(int index)
{
	if (m_sessionStore.RemoveRecentFileAt(index) &&
		m_documents.empty() && m_pdfView.GetSafeHwnd())
	{
		m_pdfView.Invalidate(FALSE);
	}
}

void CXiaoGongPDFDlg::ClearRecentFiles()
{
	if (m_sessionStore.ClearRecentFiles() &&
		m_documents.empty() && m_pdfView.GetSafeHwnd())
	{
		m_pdfView.Invalidate(FALSE);
	}
}

void CXiaoGongPDFDlg::LoadRecentFiles()
{
	m_sessionStore.LoadRecentFiles();
}

void CXiaoGongPDFDlg::SaveRecentFiles()
{
	m_sessionStore.SaveRecentFiles();
}

void CXiaoGongPDFDlg::AddRecentFile(const CString& filePath)
{
	m_sessionStore.AddRecentFile(filePath);
}

void CXiaoGongPDFDlg::OnDropFiles(HDROP hDropInfo)
{
	const UINT fileCount = DragQueryFile(hDropInfo, 0xFFFFFFFF, NULL, 0);
	if (fileCount > 0)
	{
		std::vector<CString> pdfPaths;
		int rejectedCount = 0;
		for (UINT i = 0; i < fileCount; ++i)
		{
			const UINT charCount = DragQueryFile(hDropInfo, i, nullptr, 0);
			if (charCount == 0 || charCount > 32768)
				continue;
			std::vector<TCHAR> filePathBuf(static_cast<size_t>(charCount) + 1, _T('\0'));
			if (DragQueryFile(hDropInfo, i, filePathBuf.data(), charCount + 1) == 0)
				continue;
			CString path(filePathBuf.data());
			CString ext = path.Right(4);
			ext.MakeLower();
			if (ext == _T(".pdf"))
				pdfPaths.push_back(path);
			else
				++rejectedCount;
		}

		if (!pdfPaths.empty())
			OpenMultiplePdfFiles(pdfPaths);
		else if (rejectedCount > 0)
			MessageBox(_T("请拖放PDF文件"), _T("提示"), MB_OK | MB_ICONINFORMATION);
	}

	DragFinish(hDropInfo);
}

BOOL CXiaoGongPDFDlg::OnCopyData(CWnd* pWnd, COPYDATASTRUCT* pCopyDataStruct)
{
	if (pCopyDataStruct && pCopyDataStruct->lpData != nullptr &&
		pCopyDataStruct->cbData >= sizeof(TCHAR) &&
		(pCopyDataStruct->dwData == 1 || pCopyDataStruct->dwData == 2))
	{
		const TCHAR* rawChars = static_cast<const TCHAR*>(pCopyDataStruct->lpData);
		const size_t totalChars = pCopyDataStruct->cbData / sizeof(TCHAR);

		std::vector<CString> paths;
		size_t index = 0;
		while (index < totalChars)
		{
			size_t length = 0;
			while (index + length < totalChars && rawChars[index + length] != _T('\0'))
				++length;
			if (length == 0)
				break;

			CString filePath(rawChars + index, static_cast<int>(length));
			filePath.Trim();
			if (!filePath.IsEmpty() && PdfPathFileExists(filePath))
				paths.push_back(filePath);

			index += length + 1;
			if (pCopyDataStruct->dwData == 1)
				break;
		}

		if (!paths.empty())
		{
			OpenMultiplePdfFiles(paths);
			return TRUE;
		}
	}

	return CDialogEx::OnCopyData(pWnd, pCopyDataStruct);
}

void CXiaoGongPDFDlg::OpenMultiplePdfFiles(const std::vector<CString>& paths)
{
	if (paths.empty() || m_closePending)
		return;

	OpenPDFInNewTab(paths.front());
	if (paths.size() == 1)
		return;

	if (m_sessionRestoreIndex >= m_sessionRestorePaths.size())
	{
		m_sessionRestorePaths.clear();
		m_sessionRestoreIndex = 0;
		m_sessionActivePath.Empty();
	}

	for (size_t i = 1; i < paths.size(); ++i)
		m_sessionRestorePaths.push_back(FullPathForComparison(paths[i]));
	OpenNextRestoredTab();
}

// ============ 多文档标签页管理功能 ============

void CXiaoGongPDFDlg::InitializeTabControl()
{
	if (!m_tabCtrl.GetSafeHwnd())
		return;

	m_tabCtrl.EnableCloseButton(TRUE);
	m_tabCtrl.SetTabHeight(TitleBarHeight());
	m_tabCtrl.SetColors(RGB(240, 244, 248), RGB(225, 234, 244), RGB(255, 255, 255));
	m_tabCtrl.ModifyStyle(0, TCS_SCROLLOPPOSITE | TCS_TOOLTIPS | TCS_FIXEDWIDTH);
	UpdateTabWidth();
	m_tabCtrl.ShowWindow(SW_SHOW);
}

void CXiaoGongPDFDlg::UpdateTabWidth()
{
	if (!m_tabCtrl.GetSafeHwnd())
		return;

	CRect rect;
	m_tabCtrl.GetClientRect(&rect);
	const int tabCount = max(1, m_tabCtrl.GetItemCount());
	const int tabWidth = m_tabCtrl.CalculateTabWidth(rect.Width(), tabCount);
	m_tabCtrl.SendMessage(TCM_SETITEMSIZE, 0, MAKELPARAM(tabWidth, TitleBarHeight()));
	m_tabCtrl.HideOverflowButtons();
	m_tabCtrl.Invalidate(FALSE);
}

bool CXiaoGongPDFDlg::OpenPDFInNewTab(const CString& filePath, bool restoringSession)
{
	if (m_closePending)
		return false;

	const CString normalizedNewPath = FullPathForComparison(filePath);
	for (int i = 0; i < static_cast<int>(m_documents.size()); i++)
	{
		if (!m_documents[i])
			continue;
		const CString normalizedExistingPath = FullPathForComparison(m_documents[i]->GetFilePath());
		if (normalizedNewPath.CompareNoCase(normalizedExistingPath) == 0)
		{
			if (m_tabCtrl.GetSafeHwnd())
				m_tabCtrl.SetCurSel(i);
			SwitchToDocument(i);
			if (!restoringSession)
				SetStatusBarMessage(_T("该文件已经打开，已切换到对应标签页"));
			return true;
		}
	}
	for (PDFLoadParams* pPending : m_pendingLoads)
	{
		if (normalizedNewPath.CompareNoCase(pPending->filePath) == 0)
			return true;
	}

	CStringW wPath(normalizedNewPath);
	const int utf8Length = WideCharToMultiByte(CP_UTF8, 0, wPath, -1, NULL, 0, NULL, NULL);
	if (utf8Length <= 0)
		return false;

	std::vector<char> utf8Path(static_cast<size_t>(utf8Length));
	if (WideCharToMultiByte(CP_UTF8, 0, wPath, -1, utf8Path.data(), utf8Length, NULL, NULL) <= 0)
		return false;

	CPDFDocument* newDoc = new CPDFDocument();
	PDFLoadParams* pParams = new PDFLoadParams();
	pParams->filePath = normalizedNewPath;
	pParams->utf8Path = std::move(utf8Path);
	pParams->notifyWnd = GetSafeHwnd();
	pParams->pDoc = newDoc;
	pParams->success = false;
	pParams->restoringSession = restoringSession;
	if (!restoringSession)
	{
		CProgressDlg* pProgressDlg = new CProgressDlg(this);
		if (!pProgressDlg->Create(IDD_PROGRESS_DIALOG, this))
		{
			delete pProgressDlg;
			delete newDoc;
			delete pParams;
			return false;
		}
		pParams->pProgressDlg = pProgressDlg;
		pProgressDlg->ShowWindow(SW_SHOW);
		pProgressDlg->UpdateWindow();
	}

	pParams->pThread = AfxBeginThread(PDFLoadThreadProc, pParams, THREAD_PRIORITY_NORMAL, 0, CREATE_SUSPENDED);
	if (pParams->pThread)
	{
		pParams->pThread->m_bAutoDelete = FALSE;
		m_pendingLoads.push_back(pParams);
		pParams->pThread->ResumeThread();
	}
	else
	{
		const DWORD dwError = GetLastError();
		delete newDoc;
		CloseProgressDialog(pParams);
		delete pParams;
		CString strMsg;
		strMsg.Format(_T("启动后台线程失败 (错误码: %lu)\n\n可能原因：系统资源不足\n建议：保存当前工作，重启程序后重试"),
			dwError);
		AfxMessageBox(strMsg, MB_OK | MB_ICONERROR);
		return false;
	}

	return true;
}

void CXiaoGongPDFDlg::SwitchToDocument(int index)
{
	if (index < 0 || index >= static_cast<int>(m_documents.size()))
		return;
	if (index != m_activeDocIndex)
		StopSearch();

	FinishInlineTextAnnot(false);
	ClearSelection();
	CancelAreaCaptureMode(false);
	InvalidateLinkCache();

	CPDFDocument* oldDoc = GetActiveDocument();
	CPDFDocument* newDoc = m_documents[index];
	if (!newDoc)
		return;

	if (oldDoc)
	{
		oldDoc->SetPanOffset(CPoint(oldDoc->GetHorizontalScrollPosition(), 0));
		oldDoc->SaveCurrentPageZoomState();
		SaveReadingPosition(oldDoc);

		// 多标签页内存优化：切离标签页时立即回收旧文档的页面位图缓存、DisplayList 与 MuPDF 解码仓库
		// 仅保留轻量的 m_pageBoundsCache 与缩略图，使后台多开大图 PDF 时内存不再成倍堆积
		if (oldDoc != newDoc)
		{
			CSingleLock lock(&m_renderLock, TRUE);
			oldDoc->TrimInactiveCaches(false);
		}
	}

	const bool wasNoActiveDoc = (m_activeDocIndex < 0);
	m_activeDocIndex = index;
	newDoc->SetCanDrag(false);
	BindActiveDocumentToUI();
	m_layoutEngine.Clear();

	UpdateDocumentDirtyTitle();

	const bool hadSearchPanel = m_searchResultsVisible;
	m_searchResultsVisible = false;
	if (m_editSearch.GetSafeHwnd())
	{
		m_isUpdatingSearchEdit = true;
		m_editSearch.SetWindowText(newDoc->GetSearchKeyword());
		m_isUpdatingSearchEdit = false;
	}
	RefreshSearchResultsList();
	if ((wasNoActiveDoc || hadSearchPanel) && GetSafeHwnd())
	{
		CRect clientRect;
		GetClientRect(&clientRect);
		m_suppressResizeRender = true;
		SendMessage(WM_SIZE, SIZE_RESTORED, MAKELPARAM(clientRect.Width(), clientRect.Height()));
		m_suppressResizeRender = false;
		KillTimer(TIMER_ID_RESIZE_DEBOUNCE);
	}

	const ZoomMode zMode = newDoc->GetZoomMode();
	const float savedUniformScale = newDoc->GetUniformScale();
	if (savedUniformScale > 0.0f)
	{
		CalculatePagePositions(zMode == ZOOM_FIT_WIDTH || zMode == ZOOM_FIT_PAGE);
	}
	else if (zMode == ZOOM_FIT_WIDTH || zMode == ZOOM_FIT_PAGE)
	{
		newDoc->SetZoom(1.0f, zMode);
		CalculatePagePositions(true);
	}
	else
	{
		const float desiredScale = (newDoc->GetCustomZoom() > 0.0f) ? newDoc->GetCustomZoom() : 1.0f;
		newDoc->SetZoom(1.0f, ZOOM_CUSTOM);
		CalculatePagePositions(true);
		const float baseScale = newDoc->GetUniformScale();
		if (baseScale > 0.0f)
		{
			newDoc->SetZoom(desiredScale / baseScale, ZOOM_CUSTOM);
			newDoc->SetUniformScale(desiredScale);
		}
		CalculatePagePositions(false);
	}
	UpdateScrollBar();
	RenderVisiblePages();

	UpdatePageControls();
	UpdateStatusBar();
	SyncSidebarForActiveDocument();
	if (!m_searchToolsVisible || ::GetFocus() != m_editSearch.GetSafeHwnd())
		FocusPdfView();
}

bool CXiaoGongPDFDlg::CloseDocument(int index, bool promptUnsaved)
{
	if (index < 0 || index >= static_cast<int>(m_documents.size()))
		return false;

	if (index == m_activeDocIndex)
		FinishInlineTextAnnot(false);

	CPDFDocument* doc = m_documents[index];
	if (promptUnsaved && doc && doc->HasUnsavedAnnotations())
	{
		if (!PromptSaveUnsavedAnnotations(doc))
			return false;
		auto curIt = std::find(m_documents.begin(), m_documents.end(), doc);
		if (curIt == m_documents.end())
			return true;
		index = static_cast<int>(curIt - m_documents.begin());
	}

	const bool isActiveDocument = (index == m_activeDocIndex);
	const bool closingLastDocument = isActiveDocument && m_documents.size() == 1;

	if (doc && !doc->GetFilePath().IsEmpty())
		m_fileWatcher.RemoveWatch(doc->GetFilePath());
	if (m_pSearchParams && m_pSearchParams->pDoc == doc)
		StopSearch();
	if (closingLastDocument)
		m_pdfView.SetRedraw(FALSE);

	if (isActiveDocument)
	{
		KillTimer(TIMER_ID_PAGE_PREFETCH);
		ClearSelection();
		CancelAreaCaptureMode(false);
		InvalidateLinkCache();
		m_pdfView.SetDisplayBitmap(NULL);
		SafeDeleteBitmap(m_hContinuousViewBitmap);

		if (doc)
		{
			doc->SetPanOffset(CPoint(doc->GetHorizontalScrollPosition(), 0));
			doc->SaveCurrentPageZoomState();
			SaveReadingPosition(doc);
		}
		m_panOffset = CPoint(0, 0);
		m_searchResultsVisible = false;
	}

	if (m_sidebarSyncedDoc == doc)
		m_sidebarSyncedDoc = nullptr;
	delete doc;

	m_documents.erase(m_documents.begin() + index);
	m_tabCtrl.DeleteItem(index);
	UpdateTabWidth();

	if (isActiveDocument)
	{
		if (m_documents.empty())
		{
			m_activeDocIndex = -1;
			m_layoutEngine.Clear();
			UpdatePageLayoutButton();
			UpdateAnnotateButtonColors();
			RefreshSearchResultsList();

			if (m_editSearch.GetSafeHwnd())
			{
				m_isUpdatingSearchEdit = true;
				m_editSearch.SetWindowText(_T(""));
				m_isUpdatingSearchEdit = false;
			}
			SetWindowText(_T("小龚PDF阅读器"));
			m_sidebarSyncedDoc = nullptr;
			m_currentDocHasOutline = false;
			if (m_outlineTree.GetSafeHwnd())
				m_outlineTree.DeleteAllItems();
			m_thumbnailListWnd.ClearThumbnails();
			m_annotListWnd.ClearAnnotations();
			m_sidebarHeader.SetAnnotationCount(0);
			UpdateSidebarWindowsVisibility(false);

			if (m_tabCtrl.GetSafeHwnd())
			{
				m_tabCtrl.DeleteAllItems();
				m_tabCtrl.ShowWindow(SW_HIDE);
			}

			CleanupBitmap();
			if (m_isFullscreen)
				ExitFullscreen();
			UpdatePageControls();
			UpdateStatusBar();

			CRect rect;
			GetClientRect(&rect);
			SendMessage(WM_SIZE, SIZE_RESTORED, MAKELPARAM(rect.Width(), rect.Height()));

			m_pdfView.ShowScrollBar(SB_VERT, FALSE);
			m_pdfView.ShowScrollBar(SB_HORZ, FALSE);
			m_pdfView.SetRedraw(TRUE);
			m_pdfView.RedrawWindow(NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
		}
		else
		{
			const int newIndex = (index > 0) ? (index - 1) : 0;
			m_activeDocIndex = -1;
			if (m_tabCtrl.GetSafeHwnd())
				m_tabCtrl.SetCurSel(newIndex);
			SwitchToDocument(newIndex);
		}
	}
	else if (index < m_activeDocIndex)
	{
		m_activeDocIndex--;
	}
	return true;
}

void CXiaoGongPDFDlg::CloseCurrentDocument()
{
	if (m_activeDocIndex >= 0)
		CloseDocument(m_activeDocIndex);
}

void CXiaoGongPDFDlg::UpdateTabControl()
{
	if (!m_tabCtrl.GetSafeHwnd())
		return;

	for (int i = 0; i < static_cast<int>(m_documents.size()); i++)
	{
		CPDFDocument* pDoc = m_documents[i];
		if (!pDoc)
			continue;

		CString tabTitle = pDoc->GetFileName();
		const int dotPos = tabTitle.ReverseFind(_T('.'));
		if (dotPos != -1)
		{
			CString ext = tabTitle.Mid(dotPos);
			ext.MakeLower();
			if (ext == _T(".pdf"))
				tabTitle = tabTitle.Left(dotPos);
		}

		if (pDoc->HasUnsavedAnnotations())
			tabTitle = _T("* ") + tabTitle;

		TCITEM tci = { 0 };
		tci.mask = TCIF_TEXT | TCIF_PARAM;
		tci.pszText = const_cast<LPTSTR>(static_cast<LPCTSTR>(tabTitle));
		tci.lParam = reinterpret_cast<LPARAM>(pDoc);
		m_tabCtrl.SetItem(i, &tci);
	}
}

void CXiaoGongPDFDlg::RefreshDocumentLayout()
{
	CRect rect;
	GetClientRect(&rect);
	PostMessage(WM_SIZE, SIZE_RESTORED, MAKELPARAM(rect.Width(), rect.Height()));
}

void CXiaoGongPDFDlg::AppendOutlineItems(CPDFDocument* pDoc, const fz_outline* pOutline, HTREEITEM parent)
{
	if (!pDoc || !pDoc->IsOpen())
		return;
	fz_context* ctx = pDoc->GetContext();
	fz_document* doc = pDoc->GetDocument();
	const int totalPages = pDoc->GetTotalPages();

	for (const fz_outline* pItem = pOutline; pItem; pItem = pItem->next)
	{
		CString title;
		if (pItem->title && *pItem->title)
		{
			const int length = MultiByteToWideChar(CP_UTF8, 0, pItem->title, -1, nullptr, 0);
			if (length > 1)
			{
				LPWSTR pBuffer = title.GetBuffer(length);
				MultiByteToWideChar(CP_UTF8, 0, pItem->title, -1, pBuffer, length);
				title.ReleaseBuffer();
			}
		}
		if (title.IsEmpty())
			title = _T("未命名章节");

		HTREEITEM item = m_outlineTree.InsertItem(title, parent, TVI_LAST);
		if (!item)
			continue;
		if (pItem->page.chapter >= 0 && pItem->page.page >= 0)
		{
			int pageNumber = -1;
			fz_var(pageNumber);
			fz_try(ctx)
			{
				pageNumber = fz_page_number_from_location(ctx, doc, pItem->page);
			}
			fz_catch(ctx)
			{
				pageNumber = -1;
			}
			if (pageNumber >= 0 && pageNumber < totalPages)
				m_outlineTree.SetItemData(item, static_cast<DWORD_PTR>(pageNumber + 1));
		}
		if (pItem->down)
		{
			AppendOutlineItems(pDoc, pItem->down, item);
			if (pItem->is_open)
				m_outlineTree.Expand(item, TVE_EXPAND);
		}
	}
}

void CXiaoGongPDFDlg::UpdateOutlineTree()
{
	if (!m_outlineTree.GetSafeHwnd())
		return;
	m_isUpdatingOutline = true;
	m_currentDocHasOutline = false;
	m_outlineTree.SetRedraw(FALSE);
	m_outlineTree.DeleteAllItems();

	CPDFDocument* pDoc = GetActiveDocument();
	if (pDoc && pDoc->IsOpen() && pDoc->GetContext() && pDoc->GetDocument())
	{
		fz_context* ctx = pDoc->GetContext();
		fz_document* doc = pDoc->GetDocument();
		fz_outline* pOutline = nullptr;
		fz_var(pOutline);
		bool failed = false;
		{
			CSingleLock lock(&m_renderLock, TRUE);
			fz_try(ctx)
			{
				pOutline = fz_load_outline(ctx, doc);
			}
			fz_catch(ctx)
			{
				if (pOutline)
					fz_drop_outline(ctx, pOutline);
				pOutline = nullptr;
				failed = true;
			}
			if (pOutline)
			{
				AppendOutlineItems(pDoc, pOutline, TVI_ROOT);
				fz_drop_outline(ctx, pOutline);
			}
		}
		m_currentDocHasOutline = (m_outlineTree.GetRootItem() != nullptr);
		if (!m_currentDocHasOutline)
		{
			m_outlineTree.InsertItem(failed ?
				_T("目录读取失败") : _T("此文档没有目录（可点上方“缩略图”浏览）"));
		}
	}
	m_outlineTree.SetRedraw(TRUE);
	m_outlineTree.Invalidate(FALSE);
	m_isUpdatingOutline = false;
}

void CXiaoGongPDFDlg::OnOutlineSelectionChanged(NMHDR* pNMHDR, LRESULT* pResult)
{
	*pResult = 0;
	const CPDFDocument* pDoc = GetActiveDocument();
	if (m_isUpdatingOutline || !pDoc || !pDoc->IsOpen())
		return;
	const NMTREEVIEW* pChange = reinterpret_cast<NMTREEVIEW*>(pNMHDR);
	if (!pChange->itemNew.hItem)
		return;
	const DWORD_PTR page = m_outlineTree.GetItemData(pChange->itemNew.hItem);
	if (page > 0 && page <= static_cast<DWORD_PTR>(pDoc->GetTotalPages()))
		GoToPage(static_cast<int>(page - 1));
}

void CXiaoGongPDFDlg::OnTabSelChange(NMHDR*, LRESULT* pResult)
{
	const int newSel = m_tabCtrl.GetCurSel();
	if (newSel != m_activeDocIndex && newSel >= 0)
		SwitchToDocument(newSel);
	*pResult = 0;
}

LRESULT CXiaoGongPDFDlg::OnTabCloseButton(WPARAM wParam, LPARAM)
{
	const int index = static_cast<int>(wParam);
	if (index >= 0 && index < static_cast<int>(m_documents.size()))
		CloseDocument(index);
	return 0;
}

LRESULT CXiaoGongPDFDlg::OnTabReorder(WPARAM wParam, LPARAM lParam)
{
	const int fromIndex = static_cast<int>(wParam);
	const int toIndex = static_cast<int>(lParam);
	const int count = static_cast<int>(m_documents.size());
	if (fromIndex < 0 || fromIndex >= count ||
		toIndex < 0 || toIndex >= count || fromIndex == toIndex)
	{
		return 0;
	}

	CPDFDocument* pActiveDoc = GetActiveDocument();
	CPDFDocument* pMovedDoc = m_documents[fromIndex];
	m_documents.erase(m_documents.begin() + fromIndex);
	m_documents.insert(m_documents.begin() + toIndex, pMovedDoc);

	if (pActiveDoc)
	{
		auto it = std::find(m_documents.begin(), m_documents.end(), pActiveDoc);
		if (it != m_documents.end())
			m_activeDocIndex = static_cast<int>(it - m_documents.begin());
	}

	UpdateTabControl();
	if (m_tabCtrl.GetSafeHwnd() && m_activeDocIndex >= 0)
	{
		m_tabCtrl.SetCurSel(m_activeDocIndex);
		m_tabCtrl.Invalidate(FALSE);
	}
	SaveOpenTabs();
	return 0;
}

LRESULT CXiaoGongPDFDlg::OnTabContextMenu(WPARAM wParam, LPARAM lParam)
{
	const int tabIndex = static_cast<int>(wParam);
	if (tabIndex < 0 || tabIndex >= static_cast<int>(m_documents.size()))
		return 0;

	CPDFDocument* pTargetDoc = m_documents[tabIndex];
	if (!pTargetDoc)
		return 0;

	enum TabMenuCmd
	{
		CMD_TAB_CLOSE = 1,
		CMD_TAB_CLOSE_OTHERS,
		CMD_TAB_CLOSE_RIGHT,
		CMD_TAB_CLOSE_ALL,
		CMD_TAB_SAVE_PDF,
		CMD_TAB_DOC_PROPS,
		CMD_TAB_COPY_PATH,
		CMD_TAB_OPEN_FOLDER
	};

	CMenu menu;
	if (!menu.CreatePopupMenu())
		return 0;

	const int docCount = static_cast<int>(m_documents.size());
	menu.AppendMenu(MF_STRING, CMD_TAB_CLOSE, _T("关闭标签页\tCtrl+W"));
	menu.AppendMenu(MF_STRING | (docCount > 1 ? 0 : MF_GRAYED),
		CMD_TAB_CLOSE_OTHERS, _T("关闭其他标签页"));
	menu.AppendMenu(MF_STRING | (tabIndex < docCount - 1 ? 0 : MF_GRAYED),
		CMD_TAB_CLOSE_RIGHT, _T("关闭右侧标签页"));
	menu.AppendMenu(MF_STRING, CMD_TAB_CLOSE_ALL, _T("关闭所有标签"));
	menu.AppendMenu(MF_SEPARATOR);
	menu.AppendMenu(MF_STRING, CMD_TAB_SAVE_PDF, _T("保存批注与旋转\tCtrl+S"));
	menu.AppendMenu(MF_STRING, CMD_TAB_DOC_PROPS, _T("文档属性与幅面...\tCtrl+D"));
	menu.AppendMenu(MF_SEPARATOR);
	menu.AppendMenu(MF_STRING, CMD_TAB_COPY_PATH, _T("复制完整路径"));
	menu.AppendMenu(MF_STRING, CMD_TAB_OPEN_FOLDER, _T("打开文件所在位置"));

	const CPoint screenPt(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
	const UINT cmd = static_cast<UINT>(menu.TrackPopupMenu(
		TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
		screenPt.x, screenPt.y, this));

	auto curIt = std::find(m_documents.begin(), m_documents.end(), pTargetDoc);
	if (curIt == m_documents.end())
		return 0;
	const int curTabIndex = static_cast<int>(curIt - m_documents.begin());

	switch (cmd)
	{
	case CMD_TAB_CLOSE:
		CloseDocument(curTabIndex);
		break;

	case CMD_TAB_CLOSE_OTHERS:
		if (m_activeDocIndex != curTabIndex)
		{
			if (m_tabCtrl.GetSafeHwnd())
				m_tabCtrl.SetCurSel(curTabIndex);
			SwitchToDocument(curTabIndex);
		}
		for (int i = static_cast<int>(m_documents.size()) - 1; i >= 0; --i)
		{
			if (m_documents[i] != pTargetDoc)
			{
				if (!CloseDocument(i))
					break;
			}
		}
		break;

	case CMD_TAB_CLOSE_RIGHT:
		if (m_activeDocIndex > curTabIndex)
		{
			if (m_tabCtrl.GetSafeHwnd())
				m_tabCtrl.SetCurSel(curTabIndex);
			SwitchToDocument(curTabIndex);
		}
		for (int i = static_cast<int>(m_documents.size()) - 1; i > curTabIndex; --i)
		{
			if (!CloseDocument(i))
				break;
		}
		break;

	case CMD_TAB_CLOSE_ALL:
		// 先关闭后台标签，最后关闭当前文档，避免批量关闭时反复切换和渲染。
		while (!m_documents.empty())
		{
			int index = static_cast<int>(m_documents.size()) - 1;
			if (index == m_activeDocIndex && index > 0)
				--index;
			if (!CloseDocument(index))
				break;
		}
		break;

	case CMD_TAB_SAVE_PDF:
		SaveDocumentEdits(pTargetDoc, false);
		break;

	case CMD_TAB_DOC_PROPS:
		if (m_activeDocIndex != curTabIndex)
		{
			if (m_tabCtrl.GetSafeHwnd())
				m_tabCtrl.SetCurSel(curTabIndex);
			SwitchToDocument(curTabIndex);
		}
		OnMenuDocProperties();
		break;

	case CMD_TAB_COPY_PATH:
		if (CopyTextToClipboard(pTargetDoc->GetFilePath()))
			SetStatusBarMessage(_T("已复制文件完整路径"));
		break;

	case CMD_TAB_OPEN_FOLDER:
	{
		const CString filePath = pTargetDoc->GetFilePath();
		if (!filePath.IsEmpty())
		{
			PIDLIST_ABSOLUTE pidl = ::ILCreateFromPath(filePath);
			if (pidl)
			{
				::SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
				::ILFree(pidl);
			}
			else
			{
				CString folder = filePath;
				const int slash = max(folder.ReverseFind(_T('\\')), folder.ReverseFind(_T('/')));
				if (slash >= 0)
					folder = folder.Left(slash);
				::ShellExecute(nullptr, _T("open"), folder, nullptr, nullptr, SW_SHOWNORMAL);
			}
		}
		break;
	}
	default:
		break;
	}

	return 0;
}

void CXiaoGongPDFDlg::ToggleThumbnailPanel()
{
	OnCheckThumbnail();
}

void CXiaoGongPDFDlg::OnOK()
{
}

void CXiaoGongPDFDlg::OnCancel()
{
	FinishInlineTextAnnot(false);

	for (size_t i = 0; i < m_documents.size(); ++i)
	{
		CPDFDocument* pDoc = m_documents[i];
		if (pDoc && pDoc->HasUnsavedAnnotations())
		{
			if (!PromptSaveUnsavedAnnotations(pDoc))
				return;
		}
	}

	if (!m_pendingLoads.empty() || m_pSearchParams || !m_retiredSearches.empty())
	{
		m_closePending = true;
		for (PDFLoadParams* pParams : m_pendingLoads)
			pParams->cancelled.store(true);
		StopSearch();
		return;
	}
	CDialogEx::OnCancel();
}

void CXiaoGongPDFDlg::FinishPendingClose()
{
	if (m_closePending && m_pendingLoads.empty() &&
		!m_pSearchParams && m_retiredSearches.empty())
	{
		CDialogEx::OnCancel();
	}
}

void CXiaoGongPDFDlg::OnClose()
{
	OnCancel();
}

void CXiaoGongPDFDlg::OnDestroy()
{
	if (GetSafeHwnd())
		::RemoveProp(GetSafeHwnd(), XIAOGONG_MAINWND_PROP);
	m_fileWatcher.Stop();
	m_deferredFileChanges.clear();
	KillTimer(TIMER_ID_RESIZE_DEBOUNCE);
	KillTimer(TIMER_ID_PAGE_PREFETCH);
	KillTimer(TIMER_ID_ANNOT_CARET);
	KillTimer(TIMER_ID_INACTIVE_CACHE_TRIM);
	SaveWindowPlacementState();
	if (m_sessionRestoreStarted)
		SaveOpenTabs();
	FinishInlineTextAnnot(true);
	ClearSelection();
	CancelAreaCaptureMode(false);
	InvalidateLinkCache();
	CleanupSearches();
	CleanupPendingLoad();
	UIRelease();
	CDialogEx::OnDestroy();
}

void CXiaoGongPDFDlg::PostNcDestroy()
{
	CDialogEx::PostNcDestroy();
}

void CXiaoGongPDFDlg::UIRelease()
{
	HWND h = m_pdfView.GetSafeHwnd();
	if (h && ::IsWindow(h))
		m_pdfView.SetDisplayBitmap(NULL);

	HWND hTab = m_tabCtrl.GetSafeHwnd();
	if (hTab && ::IsWindow(hTab))
		m_tabCtrl.DeleteAllItems();

	if (m_shortcutsDialog.GetSafeHwnd() && ::IsWindow(m_shortcutsDialog.GetSafeHwnd()))
		m_shortcutsDialog.DestroyWindow();
}

void CXiaoGongPDFDlg::ResourceRelease()
{
}

// ============================================================================
// 鼠标拖拽平移、链接点击、区域截图与内联批注交互转发
// ============================================================================

void CXiaoGongPDFDlg::FocusPdfView()
{
	m_lastActiveFocusHwnd = nullptr;
	const HWND hPdfView = m_pdfView.GetSafeHwnd();
	if (hPdfView && ::IsWindow(hPdfView) && m_pdfView.IsWindowVisible())
	{
		if (::GetFocus() != hPdfView)
			::SetFocus(hPdfView);
	}
}

void CXiaoGongPDFDlg::RestorePreferredFocus()
{
	if (m_inlineAnnotCtrl.IsActive())
	{
		const HWND hAnnotEdit = m_inlineAnnotCtrl.GetEditHwnd();
		if (hAnnotEdit && ::IsWindow(hAnnotEdit) &&
			::IsWindowVisible(hAnnotEdit) && ::IsWindowEnabled(hAnnotEdit))
		{
			if (::GetFocus() != hAnnotEdit)
				::SetFocus(hAnnotEdit);
			return;
		}
	}

	if (m_lastActiveFocusHwnd &&
		(m_lastActiveFocusHwnd == m_editSearch.GetSafeHwnd() ||
		 m_lastActiveFocusHwnd == m_editCurrent.GetSafeHwnd()) &&
		::IsWindow(m_lastActiveFocusHwnd) &&
		::IsWindowVisible(m_lastActiveFocusHwnd) &&
		::IsWindowEnabled(m_lastActiveFocusHwnd))
	{
		if (::GetFocus() != m_lastActiveFocusHwnd)
			::SetFocus(m_lastActiveFocusHwnd);
		return;
	}

	FocusPdfView();
}

bool CXiaoGongPDFDlg::IsEditControlFocused() const
{
	HWND hFocus = ::GetFocus();
	if (!hFocus)
		return false;
	if (hFocus == m_editSearch.GetSafeHwnd() ||
		hFocus == m_editCurrent.GetSafeHwnd() ||
		hFocus == m_inlineAnnotCtrl.GetEditHwnd())
	{
		return true;
	}
	TCHAR className[32] = { 0 };
	if (::GetClassName(hFocus, className, _countof(className)) > 0 &&
		_tcsicmp(className, _T("Edit")) == 0)
	{
		return true;
	}
	return false;
}

bool CXiaoGongPDFDlg::IsHandPanModeActive() const
{
	if (m_tempHandDrag)
		return true;
	if (m_spaceKeyDown && !IsEditControlFocused() && (::GetAsyncKeyState(VK_SPACE) & 0x8000) != 0)
		return true;
	return false;
}

bool CXiaoGongPDFDlg::StartPanDrag(CPoint pdfViewPoint, bool temporaryPan)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return false;

	FocusPdfView();
	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	const int horizContentWidth = GetVisibleHorizontalContentWidth(viewRect.Height());
	const bool canDrag = (m_layoutEngine.GetTotalScrollHeight() > viewRect.Height()) ||
		(horizContentWidth > viewRect.Width());
	pDoc->SetCanDrag(canDrag);
	m_isDragging = true;
	m_tempHandDrag = temporaryPan;
	m_lastMousePos = pdfViewPoint;
	SetCapture();
	::SetCursor(m_hHandCursorGrab ? m_hHandCursorGrab : ::LoadCursor(nullptr, IDC_HAND));
	return true;
}

void CXiaoGongPDFDlg::StartWindowDrag()
{
	::GetCursorPos(&m_windowDragStartScreen);
	GetWindowRect(&m_windowDragStartRect);
	m_isWindowDragging = true;
	SetCapture();
}

void CXiaoGongPDFDlg::OnLButtonDown(UINT nFlags, CPoint point)
{
	m_pendingLinkHit = PdfLinkHit{};
	m_pendingLinkDocument = nullptr;

	CRect clientRect;
	GetClientRect(&clientRect);
	const int dragRight = (m_tabCtrl.GetSafeHwnd() && m_tabCtrl.IsWindowVisible()) ?
		TitleIconAreaWidth() : (clientRect.Width() - 3 * WinCtrlBtnWidth());
	if (!m_isFullscreen && point.x >= 0 && point.x < dragRight &&
		point.y >= 0 && point.y < TitleBarHeight())
	{
		StartWindowDrag();
		return;
	}

	CPDFDocument* pDoc = GetActiveDocument();
#ifdef _DEBUG
	TRACE(_T("OnLButtonDown: ENTRY point=(%d,%d) nFlags=0x%x pDoc=%p\n"),
		point.x, point.y, nFlags, pDoc);
#endif
	if (!pDoc || !pDoc->IsOpen())
	{
		CDialogEx::OnLButtonDown(nFlags, point);
		return;
	}

	CRect pdfRect;
	m_pdfView.GetWindowRect(&pdfRect);
	ScreenToClient(&pdfRect);

	if (pdfRect.PtInRect(point))
	{
		CPoint pdfViewPoint = point;
		pdfViewPoint.Offset(-pdfRect.left, -pdfRect.top);

		const bool spaceHeld = (::GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;
		if (!spaceHeld)
			m_spaceKeyDown = false;
		const bool temporarySpacePan = m_spaceKeyDown && !IsEditControlFocused() && spaceHeld;
		const int totalPages = pDoc->GetTotalPages();

		// 1. 框选区域截图模式优先处理（按住空格仍支持临时抓手平移页面）
		if (m_areaCapture.IsActive() && !temporarySpacePan && totalPages > 0)
		{
			FocusPdfView();
			bool hitActionButton = false;
			if (m_areaCapture.BeginPointerDown(pdfViewPoint, hitActionButton))
			{
				SetCapture();
				if (!hitActionButton)
					::SetCursor(::LoadCursor(nullptr, IDC_CROSS));
				InvalidateSelection();
				return;
			}
		}

		// 2. 选中文本浮动快捷操作条点击检测
		if (!temporarySpacePan && IsSelectionActionBarVisible())
		{
			const int hitSelAct = HitTestSelectionActionBar(pdfViewPoint);
			if (hitSelAct != SEL_BAR_NONE)
			{
				FocusPdfView();
				m_pressedSelectionAction = hitSelAct;
				SetCapture();
				InvalidateSelection();
				return;
			}
		}

		// 3. 页面内联文字批注编辑框与顶部悬浮样式栏交互处理
		if (!temporarySpacePan && IsInlineTextAnnotVisible())
		{
			bool needSetCapture = false;
			if (m_inlineAnnotCtrl.OnLButtonDown(
				nFlags, pdfViewPoint, m_panOffset, m_layoutEngine, needSetCapture))
			{
				if (needSetCapture)
					SetCapture();
				return;
			}
		}

		// 4. 页面超链接按下检测
		if (!temporarySpacePan && totalPages > 0)
		{
			m_linkPressPoint = pdfViewPoint;
			if (HitTestLink(pdfViewPoint, m_pendingLinkHit))
				m_pendingLinkDocument = pDoc->GetDocument();
		}

		// 5. 点击页面上已有的文字批注时直接进入内联编辑/移动状态
		if (!temporarySpacePan && m_pendingLinkHit.kind == PdfLinkKind::None && totalPages > 0)
		{
			int hitAnnotPage = -1;
			PageAnnotHitInfo hitAnnot;
			if (HitTestAnnotationAtViewPoint(pdfViewPoint, hitAnnotPage, hitAnnot) &&
				hitAnnot.type == PDF_ANNOT_FREE_TEXT)
			{
				ClearSelection();
				StartInlineTextAnnotFromExisting(hitAnnotPage, hitAnnot);
				return;
			}
		}

		// 6. 未按住空格临时抓手时：开始文本选择
		if (!temporarySpacePan && totalPages > 0)
		{
			ClearSelection();
			FocusPdfView();
			m_isSelecting = true;
			m_selStartView = pdfViewPoint;
			m_selEndView = pdfViewPoint;

			m_selPageNumber = GetPageAtViewPoint(pdfViewPoint, true);
			if (m_selPageNumber < 0 || m_selPageNumber >= totalPages)
				m_selPageNumber = pDoc->GetCurrentPage();

			fz_context* ctx = pDoc->GetContext();
			fz_document* doc = pDoc->GetDocument();
			if (ctx && doc)
			{
				fz_page* page = nullptr;
				fz_var(page);
				CSingleLock lock(&m_renderLock, TRUE);
				fz_try(ctx)
				{
					page = fz_load_page(ctx, doc, m_selPageNumber);
					if (page)
					{
						m_selectionTextPage = fz_new_stext_page_from_page(ctx, page, nullptr);
						if (m_selectionTextPage)
							m_selectionTextCtx = ctx;
					}
				}
				fz_always(ctx)
				{
					if (page)
						fz_drop_page(ctx, page);
				}
				fz_catch(ctx)
				{
					m_selectionTextPage = nullptr;
					m_selectionTextCtx = nullptr;
				}
			}

			SetCapture();
			return;
		}

		// 7. 按住空格键触发临时抓手拖动
		if (StartPanDrag(pdfViewPoint, temporarySpacePan))
			return;
	}

	CDialogEx::OnLButtonDown(nFlags, point);
}

void CXiaoGongPDFDlg::OnLButtonUp(UINT nFlags, CPoint point)
{
	const PdfLinkHit linkHit = m_pendingLinkHit;
	const fz_document* linkDocument = m_pendingLinkDocument;
	m_pendingLinkHit = PdfLinkHit{};
	m_pendingLinkDocument = nullptr;

	if (m_isWindowDragging)
	{
		m_isWindowDragging = false;
		if (::GetCapture() == GetSafeHwnd())
			::ReleaseCapture();
		return;
	}

	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen())
	{
		m_isDragging = false;
		m_tempHandDrag = false;
		if (m_isSelecting)
			ClearSelection();
		CancelAreaCaptureMode(false);
		if (::GetCapture() == GetSafeHwnd())
			::ReleaseCapture();
		CDialogEx::OnLButtonUp(nFlags, point);
		return;
	}

#ifdef _DEBUG
	TRACE(_T("OnLButtonUp: point=(%d,%d), isDragging=%d, isSelecting=%d\n"),
		point.x, point.y, m_isDragging, m_isSelecting);
#endif

	CRect linkViewRect;
	m_pdfView.GetWindowRect(&linkViewRect);
	ScreenToClient(&linkViewRect);
	CPoint linkReleasePoint = point;
	linkReleasePoint.Offset(-linkViewRect.left, -linkViewRect.top);

	// 1. 处理页面内联文字批注浮动栏点击、调色板选择、手柄拖拽与框内选字释放
	if (IsInlineTextAnnotVisible())
	{
		bool needReleaseCapture = false;
		bool needRefreshCursor = false;
		if (m_inlineAnnotCtrl.OnLButtonUp(
			linkReleasePoint, needReleaseCapture, needRefreshCursor))
		{
			if (needReleaseCapture && ::GetCapture() == GetSafeHwnd())
				::ReleaseCapture();
			if (needRefreshCursor && m_pdfView.GetSafeHwnd())
			{
				SendMessage(WM_SETCURSOR,
					reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
					MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
			}
			return;
		}
	}

	// 2. 处理选中文本快捷操作条按钮释放
	if (m_pressedSelectionAction != SEL_BAR_NONE)
	{
		const int pressedSel = m_pressedSelectionAction;
		m_pressedSelectionAction = SEL_BAR_NONE;
		if (::GetCapture() == GetSafeHwnd())
			::ReleaseCapture();
		const int releaseSel = HitTestSelectionActionBar(linkReleasePoint);
		InvalidateSelection();
		if (releaseSel == pressedSel)
		{
			if (releaseSel == SEL_BAR_COPY)
			{
				CopySelectionToClipboard();
				SetStatusBarMessage(_T("已复制选中文本"));
			}
			else if (releaseSel == SEL_BAR_HIGHLIGHT)
			{
				OnMenuAnnotHighlight();
			}
			else if (releaseSel == SEL_BAR_UNDERLINE)
			{
				OnMenuAnnotUnderline();
			}
			else if (releaseSel == SEL_BAR_NOTE)
			{
				OnMenuAnnotTextNote();
			}
		}
		return;
	}

	// 3. 处理区域截图浮动工具栏点击或框选拖拽完成
	if (m_areaCapture.IsActive())
	{
		CRect viewClient;
		m_pdfView.GetClientRect(&viewClient);
		CSize previewSize(0, 0);
		int previewDpi = 300;
		const auto outcome = m_areaCapture.EndPointerUp(
			linkReleasePoint, viewClient, pDoc, m_layoutEngine, m_panOffset,
			m_renderLock, previewSize, previewDpi);

		if (outcome != CAreaCaptureController::ReleaseOutcome::None)
		{
			if (::GetCapture() == GetSafeHwnd())
				::ReleaseCapture();
			InvalidateSelection();

			switch (outcome)
			{
			case CAreaCaptureController::ReleaseOutcome::ActionCopy:
				CopyCapturedRegionToClipboard();
				break;
			case CAreaCaptureController::ReleaseOutcome::ActionSave:
				SaveCapturedRegionAsPng();
				break;
			case CAreaCaptureController::ReleaseOutcome::ActionCancel:
				CancelAreaCaptureMode(true);
				break;
			case CAreaCaptureController::ReleaseOutcome::RectSelected:
			{
				CString tip;
				tip.Format(_T("已框选区域 (%d×%d px, %d DPI)：点击“复制截图”/按 Enter 复制，或点击“保存 PNG”"),
					previewSize.cx, previewSize.cy, previewDpi);
				SetStatusBarMessage(tip);
				break;
			}
			case CAreaCaptureController::ReleaseOutcome::RectTooSmall:
				SetStatusBarMessage(_T("区域截图模式：请在 PDF 页面有效内容区域内拖动鼠标框选，按 Esc 取消"));
				break;
			default:
				break;
			}
			return;
		}
	}

	// 4. 处理页面内/外部超链接点击释放
	const int clickTol = DpiScalePx(3);
	if (linkHit.kind != PdfLinkKind::None &&
		linkDocument == pDoc->GetDocument() &&
		linkViewRect.PtInRect(point) &&
		abs(linkReleasePoint.x - m_linkPressPoint.x) <= clickTol &&
		abs(linkReleasePoint.y - m_linkPressPoint.y) <= clickTol)
	{
		if (m_isSelecting)
			ClearSelection();
		if (m_isDragging)
		{
			m_isDragging = false;
			m_tempHandDrag = false;
			SaveCurrentPageZoomState();
		}
		if (::GetCapture() == GetSafeHwnd())
			::ReleaseCapture();

		if (linkHit.kind == PdfLinkKind::Internal && linkHit.targetPage >= 0)
		{
			ReadingHistoryEntry beforeLinkEntry;
			const bool hadBeforeLink = CaptureCurrentReadingHistoryEntry(beforeLinkEntry);

			::SetCursor(::LoadCursor(nullptr, IDC_ARROW));
			GoToPage(linkHit.targetPage, false);
			if (linkHit.targetY >= 0.0f || linkHit.targetX >= 0.0f)
			{
				fz_rect bounds;
				float scale = 0.0f;
				int offsetX = 0, offsetY = 0;
				if (GetSelectionPageTransform(linkHit.targetPage, bounds, scale, offsetX, offsetY))
				{
					const int rotation = GetPageRotation(linkHit.targetPage);
					float localY = -1.0f;
					if (linkHit.targetY >= 0.0f && rotation == 0)
						localY = linkHit.targetY - bounds.y0;
					else if (linkHit.targetY >= 0.0f && rotation == 180)
						localY = bounds.y1 - linkHit.targetY;
					else if (linkHit.targetX >= 0.0f && rotation == 90)
						localY = linkHit.targetX - bounds.x0;
					else if (linkHit.targetX >= 0.0f && rotation == 270)
						localY = bounds.x1 - linkHit.targetX;
					if (localY >= 0.0f)
					{
						ScrollToVerticalPosition(pDoc->GetScrollPosition() + offsetY +
							static_cast<int>(localY * scale) - DpiScalePx(24));
					}
				}
			}
			if (hadBeforeLink)
				CommitNavigationHistoryIfMoved(beforeLinkEntry);
			return;
		}
		else if (linkHit.kind == PdfLinkKind::External)
		{
			::SetCursor(::LoadCursor(nullptr, IDC_ARROW));
			OpenExternalLinkWithConfirm(linkHit.externalUri);
			return;
		}
	}

	// 5. 文本选择结束
	if (m_isSelecting)
	{
		CRect pdfRect;
		m_pdfView.GetWindowRect(&pdfRect);
		ScreenToClient(&pdfRect);
		m_selEndView = point;
		m_selEndView.Offset(-pdfRect.left, -pdfRect.top);
		m_isSelecting = false;
		UpdateSelectedText();
		if (m_selectionTextPage && m_selectionTextCtx)
		{
			CSingleLock lock(&m_renderLock, TRUE);
			fz_drop_stext_page(m_selectionTextCtx, m_selectionTextPage);
		}
		m_selectionTextPage = nullptr;
		m_selectionTextCtx = nullptr;
		if (::GetCapture() == GetSafeHwnd())
			::ReleaseCapture();

		const int dx = abs(m_selEndView.x - m_selStartView.x);
		const int dy = abs(m_selEndView.y - m_selStartView.y);
		const int minSelMove = DpiScalePx(3);
		if ((dx > minSelMove || dy > minSelMove) &&
			!m_selectionQuads.empty() && !m_selectedText.IsEmpty())
		{
			m_hasSelection = true;
		}
		else
		{
			ClearSelection();
		}
		InvalidateSelection();
		if (m_pdfView.GetSafeHwnd())
		{
			SendMessage(WM_SETCURSOR,
				reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
				MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		}
		return;
	}

	// 6. 结束抓手平移
	if (m_isDragging && !(nFlags & MK_MBUTTON))
	{
		m_isDragging = false;
		m_tempHandDrag = false;
		if (::GetCapture() == GetSafeHwnd())
			::ReleaseCapture();
		if (m_pdfView.GetSafeHwnd())
		{
			SendMessage(WM_SETCURSOR,
				reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
				MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		}
		SaveCurrentPageZoomState();
	}

	CDialogEx::OnLButtonUp(nFlags, point);
}

void CXiaoGongPDFDlg::OnMButtonDown(UINT nFlags, CPoint point)
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		CDialogEx::OnMButtonDown(nFlags, point);
		return;
	}

	CRect pdfRect;
	m_pdfView.GetWindowRect(&pdfRect);
	ScreenToClient(&pdfRect);
	if (pdfRect.PtInRect(point))
	{
		CPoint pdfViewPoint = point;
		pdfViewPoint.Offset(-pdfRect.left, -pdfRect.top);
		if (StartPanDrag(pdfViewPoint, true))
			return;
	}

	CDialogEx::OnMButtonDown(nFlags, point);
}

void CXiaoGongPDFDlg::OnMButtonUp(UINT nFlags, CPoint point)
{
	if (!HasActiveOpenDocument())
	{
		m_isDragging = false;
		m_tempHandDrag = false;
		if (::GetCapture() == GetSafeHwnd())
			::ReleaseCapture();
		CDialogEx::OnMButtonUp(nFlags, point);
		return;
	}

	if (m_isDragging && !(nFlags & MK_LBUTTON))
	{
		m_isDragging = false;
		m_tempHandDrag = false;
		if (::GetCapture() == GetSafeHwnd())
			::ReleaseCapture();
		if (m_pdfView.GetSafeHwnd())
		{
			SendMessage(WM_SETCURSOR,
				reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
				MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		}
		SaveCurrentPageZoomState();
		return;
	}

	CDialogEx::OnMButtonUp(nFlags, point);
}

void CXiaoGongPDFDlg::OnCaptureChanged(CWnd* pWnd)
{
	if (pWnd != this)
	{
		m_isWindowDragging = false;
		m_isDragging = false;
		m_tempHandDrag = false;
		m_pendingLinkHit = PdfLinkHit{};
		m_pendingLinkDocument = nullptr;
		m_pressedSelectionAction = SEL_BAR_NONE;
		m_inlineAnnotCtrl.OnCaptureLost();

		bool needCaptureRedraw = false;
		m_areaCapture.OnCaptureLost(needCaptureRedraw);
		if (needCaptureRedraw)
			InvalidateSelection();

		if (m_isSelecting)
		{
			ClearSelection();
			InvalidateSelection();
		}
	}
	CDialogEx::OnCaptureChanged(pWnd);
}

void CXiaoGongPDFDlg::OnMouseMove(UINT nFlags, CPoint point)
{
	if (m_isWindowDragging)
	{
		if (!(nFlags & MK_LBUTTON))
		{
			m_isWindowDragging = false;
			if (::GetCapture() == GetSafeHwnd())
				::ReleaseCapture();
		}
		else
		{
			CPoint cursor;
			::GetCursorPos(&cursor);
			if (IsZoomed())
			{
				const int dx = cursor.x - m_windowDragStartScreen.x;
				const int dy = cursor.y - m_windowDragStartScreen.y;
				const int dragThreshold = DpiScalePx(5);
				if (dx * dx + dy * dy < dragThreshold * dragThreshold)
					return;
				const int startWidth = m_windowDragStartRect.Width();
				const double xRatio = startWidth > 0 ?
					static_cast<double>(m_windowDragStartScreen.x - m_windowDragStartRect.left) / startWidth :
					0.5;
				ShowWindow(SW_RESTORE);
				GetWindowRect(&m_windowDragStartRect);
				m_windowDragStartRect.OffsetRect(
					cursor.x - m_windowDragStartRect.left -
					static_cast<int>(xRatio * m_windowDragStartRect.Width()),
					cursor.y - m_windowDragStartRect.top - TitleBarHeight() / 2);
				m_windowDragStartScreen = cursor;
			}
			SetWindowPos(nullptr,
				m_windowDragStartRect.left + cursor.x - m_windowDragStartScreen.x,
				m_windowDragStartRect.top + cursor.y - m_windowDragStartScreen.y,
				0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
			return;
		}
	}

	// 1. 页面内联文字批注拖拽移动、右侧圆柄调宽、框内拖选与浮动栏悬停
	if (IsInlineTextAnnotVisible() && m_pdfView.GetSafeHwnd())
	{
		CRect pdfRect;
		m_pdfView.GetWindowRect(&pdfRect);
		ScreenToClient(&pdfRect);
		CPoint pdfViewPoint = point;
		pdfViewPoint.Offset(-pdfRect.left, -pdfRect.top);

		if (m_inlineAnnotCtrl.OnMouseMove(
			nFlags, pdfViewPoint, m_panOffset, m_layoutEngine, m_isDragging))
		{
			return;
		}
	}

	// 2. 框选区域高清截图模式：更新框选矩形或悬浮操作按钮高亮
	if (m_areaCapture.IsActive() && m_pdfView.GetSafeHwnd())
	{
		CRect pdfRect;
		m_pdfView.GetWindowRect(&pdfRect);
		ScreenToClient(&pdfRect);
		CPoint pdfViewPoint = point;
		pdfViewPoint.Offset(-pdfRect.left, -pdfRect.top);

		CRect viewClient;
		m_pdfView.GetClientRect(&viewClient);
		bool needRedraw = false;
		const bool consumed = m_areaCapture.UpdatePointerMove(
			nFlags, pdfViewPoint, viewClient, needRedraw);
		if (needRedraw)
			InvalidateSelection();
		if (consumed)
			return;
	}

	// 3. 文本选择模式：更新选择区域
	if (m_isSelecting && (nFlags & MK_LBUTTON))
	{
		CRect pdfRect;
		m_pdfView.GetWindowRect(&pdfRect);
		ScreenToClient(&pdfRect);

		CPoint pdfViewPoint = point;
		pdfViewPoint.Offset(-pdfRect.left, -pdfRect.top);

		m_selEndView = pdfViewPoint;
		UpdateSelectedText();
		InvalidateSelection();
		return;
	}

	CPDFDocument* pDoc = GetActiveDocument();

	// 4. 抓手拖拽平移页面
	if (m_isDragging)
	{
		if (!((nFlags & MK_LBUTTON) || (nFlags & MK_MBUTTON)) || !pDoc || !pDoc->IsOpen())
		{
			m_isDragging = false;
			m_tempHandDrag = false;
			if (::GetCapture() == GetSafeHwnd())
				::ReleaseCapture();
			SaveCurrentPageZoomState();
		}
		else if (m_pdfView.GetSafeHwnd())
		{
			CRect pdfRect;
			m_pdfView.GetWindowRect(&pdfRect);
			ScreenToClient(&pdfRect);

			CPoint pdfViewPoint = point;
			pdfViewPoint.Offset(-pdfRect.left, -pdfRect.top);

			const CPoint delta = pdfViewPoint - m_lastMousePos;
			m_lastMousePos = pdfViewPoint;
			m_panOffset = CPoint(0, 0);

			CRect viewRect;
			m_pdfView.GetClientRect(&viewRect);
			const int maxScrollY = max(0, m_layoutEngine.GetTotalScrollHeight() - viewRect.Height());

			const int oldScrollY = pDoc->GetScrollPosition();
			const int oldScrollX = pDoc->GetHorizontalScrollPosition();
			const int nextScrollY = max(0, min(maxScrollY, oldScrollY - delta.y));
			const int horizContentWidth = GetVisibleHorizontalContentWidth(viewRect.Height());
			const int maxScrollX = max(0, horizContentWidth - viewRect.Width());
			const int nextScrollX = max(0, min(maxScrollX, oldScrollX - delta.x));

			pDoc->SetScrollPosition(nextScrollY);
			pDoc->SetHorizontalScrollPosition(nextScrollX);

			UpdateScrollBar();

			if (nextScrollY != oldScrollY || nextScrollX != oldScrollX)
			{
				ClearActiveCaptureRect();
				RenderVisiblePages();
			}
			return;
		}
	}

	// 5. 普通悬停移动：更新选中文本浮动条高亮，并检测链接/批注在状态栏实时预览
	if (pDoc && pDoc->IsOpen() && pDoc->GetTotalPages() > 0 &&
		!m_areaCapture.IsActive() && !m_isSelecting && !m_isDragging && m_pdfView.GetSafeHwnd())
	{
		CRect pdfRect;
		m_pdfView.GetWindowRect(&pdfRect);
		ScreenToClient(&pdfRect);
		if (pdfRect.PtInRect(point))
		{
			CPoint pdfViewPoint = point;
			pdfViewPoint.Offset(-pdfRect.left, -pdfRect.top);
			if (IsSelectionActionBarVisible())
			{
				const int hoverSel = HitTestSelectionActionBar(pdfViewPoint);
				if (hoverSel != m_hoverSelectionAction)
				{
					m_hoverSelectionAction = hoverSel;
					InvalidateSelection();
				}
			}
			UpdateHoverLinkFeedback(pdfViewPoint);
		}
		else
		{
			if (m_hoverSelectionAction != SEL_BAR_NONE)
			{
				m_hoverSelectionAction = SEL_BAR_NONE;
				InvalidateSelection();
			}
			ClearHoverLinkFeedback();
		}
	}

	CDialogEx::OnMouseMove(nFlags, point);
}

void CXiaoGongPDFDlg::OnContextMenu(CWnd* pWnd, CPoint point)
{
	if (!pWnd || pWnd->GetSafeHwnd() != m_pdfView.GetSafeHwnd())
	{
		CDialogEx::OnContextMenu(pWnd, point);
		return;
	}

	if (m_areaCapture.IsActive())
	{
		CancelAreaCaptureMode(true);
		return;
	}

	CPDFDocument* pActiveDoc = GetActiveDocument();
	if (!pActiveDoc || !pActiveDoc->IsOpen() || pActiveDoc->GetTotalPages() <= 0)
		return;

	CPoint menuScreenPt = point;
	if (menuScreenPt.x == -1 && menuScreenPt.y == -1)
		::GetCursorPos(&menuScreenPt);

	CPoint viewPt = menuScreenPt;
	m_pdfView.ScreenToClient(&viewPt);

	if (IsInlineTextAnnotVisible() &&
		m_inlineAnnotCtrl.TryShowContextMenu(this, viewPt, menuScreenPt))
	{
		return;
	}

	PdfLinkHit linkHit;
	HitTestLink(viewPt, linkHit);

	const int ctxPage = GetPageAtViewPoint(viewPt, true);
	float ctxFitzX = 0.0f;
	float ctxFitzY = 0.0f;
	const bool hasCtxPdfPt = (ctxPage >= 0) &&
		ScreenPointToPdfCoords(viewPt, ctxPage, ctxFitzX, ctxFitzY);

	int hitAnnotPage = -1;
	PageAnnotHitInfo hitAnnot;
	const bool hasHitAnnot = HitTestAnnotationAtViewPoint(viewPt, hitAnnotPage, hitAnnot);

	enum PageContextCmd
	{
		CMD_CTX_NAV_BACK = 1,
		CMD_CTX_NAV_FORWARD,
		CMD_CTX_COPY_TEXT,
		CMD_CTX_ANNOT_HIGHLIGHT,
		CMD_CTX_ANNOT_UNDERLINE,
		CMD_CTX_ANNOT_STRIKEOUT,
		CMD_CTX_ANNOT_SEL_NOTE,
		CMD_CTX_EDIT_HIT_ANNOT,
		CMD_CTX_DELETE_HIT_ANNOT,
		CMD_CTX_OPEN_LINK,
		CMD_CTX_COPY_LINK,
		CMD_CTX_ADD_NOTE_HERE,
		CMD_CTX_AREA_CAPTURE,
		CMD_CTX_COPY_PAGE_IMG
	};

	CMenu popup;
	if (!popup.CreatePopupMenu())
		return;

	bool hasTopGroup = false;
	if (pActiveDoc->CanNavigateBack() || pActiveDoc->CanNavigateForward())
	{
		popup.AppendMenu(MF_STRING | (pActiveDoc->CanNavigateBack() ? 0 : MF_GRAYED),
			CMD_CTX_NAV_BACK, _T("返回上一阅读位置\tAlt+←"));
		popup.AppendMenu(MF_STRING | (pActiveDoc->CanNavigateForward() ? 0 : MF_GRAYED),
			CMD_CTX_NAV_FORWARD, _T("前进下一阅读位置\tAlt+→"));
		hasTopGroup = true;
	}
	if (m_hasSelection && !m_selectionQuads.empty())
	{
		if (hasTopGroup)
			popup.AppendMenu(MF_SEPARATOR);
		if (!m_selectedText.IsEmpty())
			popup.AppendMenu(MF_STRING, CMD_CTX_COPY_TEXT, _T("复制选中文本\tCtrl+C"));
		popup.AppendMenu(MF_STRING, CMD_CTX_ANNOT_HIGHLIGHT, _T("高亮选中文本\tCtrl+H"));
		popup.AppendMenu(MF_STRING, CMD_CTX_ANNOT_UNDERLINE, _T("下划线选中文本\tCtrl+U"));
		popup.AppendMenu(MF_STRING, CMD_CTX_ANNOT_STRIKEOUT, _T("删除线选中文本"));
		popup.AppendMenu(MF_STRING, CMD_CTX_ANNOT_SEL_NOTE, _T("为选中内容添加批注..."));
		hasTopGroup = true;
	}
	if (hasHitAnnot)
	{
		if (hasTopGroup)
			popup.AppendMenu(MF_SEPARATOR);
		if (hitAnnot.type != PDF_ANNOT_STAMP)
		{
			CString editLabel;
			editLabel.Format(_T("编辑该%s内容..."), hitAnnot.typeLabel.GetString());
			popup.AppendMenu(MF_STRING, CMD_CTX_EDIT_HIT_ANNOT, editLabel);
		}
		CString delLabel;
		delLabel.Format(_T("删除该%s"), hitAnnot.typeLabel.GetString());
		popup.AppendMenu(MF_STRING, CMD_CTX_DELETE_HIT_ANNOT, delLabel);
		hasTopGroup = true;
	}
	if (linkHit.kind == PdfLinkKind::External && !linkHit.externalUri.IsEmpty())
	{
		if (hasTopGroup)
			popup.AppendMenu(MF_SEPARATOR);
		popup.AppendMenu(MF_STRING, CMD_CTX_OPEN_LINK, _T("打开外部链接..."));
		popup.AppendMenu(MF_STRING, CMD_CTX_COPY_LINK, _T("复制链接地址"));
		hasTopGroup = true;
	}
	if (hasTopGroup)
		popup.AppendMenu(MF_SEPARATOR);

	popup.AppendMenu(MF_STRING | (hasCtxPdfPt ? 0 : MF_GRAYED),
		CMD_CTX_ADD_NOTE_HERE, _T("在此处添加文字批注..."));
	popup.AppendMenu(MF_SEPARATOR);

	popup.AppendMenu(MF_STRING, CMD_CTX_AREA_CAPTURE, _T("区域截图\tCtrl+Shift+S"));
	popup.AppendMenu(MF_STRING, CMD_CTX_COPY_PAGE_IMG, _T("复制当前页为图片"));

	const UINT cmd = static_cast<UINT>(popup.TrackPopupMenu(
		TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
		menuScreenPt.x, menuScreenPt.y, this));

	switch (cmd)
	{
	case CMD_CTX_NAV_BACK:
		NavigateReadingHistoryBack();
		break;
	case CMD_CTX_NAV_FORWARD:
		NavigateReadingHistoryForward();
		break;
	case CMD_CTX_COPY_TEXT:
		CopySelectionToClipboard();
		break;
	case CMD_CTX_ANNOT_HIGHLIGHT:
		OnMenuAnnotHighlight();
		break;
	case CMD_CTX_ANNOT_UNDERLINE:
		OnMenuAnnotUnderline();
		break;
	case CMD_CTX_ANNOT_STRIKEOUT:
		OnMenuAnnotStrikeout();
		break;
	case CMD_CTX_ANNOT_SEL_NOTE:
		OnMenuAnnotTextNote();
		break;
	case CMD_CTX_EDIT_HIT_ANNOT:
		if (hitAnnot.type == PDF_ANNOT_FREE_TEXT)
		{
			StartInlineTextAnnotFromExisting(hitAnnotPage, hitAnnot);
		}
		else if (CPDFDocument* pDoc = GetActiveDocument())
		{
			ScopedFileWatchSuspend suspendWatch(this);
			CPDFAnnotNoteDlg noteDlg(true, hitAnnot.contents, this);
			if (noteDlg.DoModal() == IDOK)
			{
				CSingleLock lock(&m_renderLock, TRUE);
				if (UpdatePageAnnotationContents(pDoc, hitAnnotPage, hitAnnot.annotIndex, noteDlg.m_noteText))
				{
					lock.Unlock();
					UpdateDocumentDirtyTitle();
					m_thumbnailListWnd.NotifyPageInvalidated(hitAnnotPage);
					RenderVisiblePages();
					RefreshAnnotationsSidebar();
					SetStatusBarMessage(_T("已更新批注内容（按 Ctrl+S 保存写回原 PDF）"));
				}
			}
		}
		break;
	case CMD_CTX_DELETE_HIT_ANNOT:
		if (CPDFDocument* pDoc = GetActiveDocument())
		{
			CSingleLock lock(&m_renderLock, TRUE);
			if (DeletePageAnnotationAt(pDoc, hitAnnotPage, hitAnnot.annotIndex))
			{
				lock.Unlock();
				UpdateDocumentDirtyTitle();
				m_thumbnailListWnd.NotifyPageInvalidated(hitAnnotPage);
				RenderVisiblePages();
				RefreshAnnotationsSidebar();
				CString tip;
				tip.Format(_T("已删除%s（按 Ctrl+S 保存写回原 PDF）"), hitAnnot.typeLabel.GetString());
				SetStatusBarMessage(tip);
			}
		}
		break;
	case CMD_CTX_OPEN_LINK:
		OpenExternalLinkWithConfirm(linkHit.externalUri);
		break;
	case CMD_CTX_COPY_LINK:
		if (CopyTextToClipboard(linkHit.externalUri))
			SetStatusBarMessage(_T("已复制链接地址到剪贴板"));
		break;
	case CMD_CTX_ADD_NOTE_HERE:
		if (hasCtxPdfPt)
			PromptAddTextNoteAt(ctxPage, ctxFitzX, ctxFitzY);
		break;
	case CMD_CTX_AREA_CAPTURE:
		StartAreaCaptureMode();
		break;
	case CMD_CTX_COPY_PAGE_IMG:
		CopyCurrentPageAsImage();
		break;
	default:
		break;
	}
}

BOOL CXiaoGongPDFDlg::OnSetCursor(CWnd* pWnd, UINT nHitTest, UINT message)
{
	if (!m_pdfView.GetSafeHwnd())
		return CDialogEx::OnSetCursor(pWnd, nHitTest, message);

	CPoint point;
	::GetCursorPos(&point);
	CRect pdfRect;
	m_pdfView.GetWindowRect(&pdfRect);
	if (!pdfRect.PtInRect(point))
		return CDialogEx::OnSetCursor(pWnd, nHitTest, message);

	if (nHitTest != HTCLIENT)
	{
		::SetCursor(::LoadCursor(nullptr, IDC_ARROW));
		return TRUE;
	}

	if (m_spaceKeyDown && (::GetAsyncKeyState(VK_SPACE) & 0x8000) == 0)
		m_spaceKeyDown = false;

	if (m_isDragging)
	{
		::SetCursor(m_hHandCursorGrab ? m_hHandCursorGrab : ::LoadCursor(nullptr, IDC_HAND));
		return TRUE;
	}

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	m_pdfView.ScreenToClient(&point);
	if (!viewRect.PtInRect(point))
	{
		::SetCursor(::LoadCursor(nullptr, IDC_ARROW));
		return TRUE;
	}

	CPDFDocument* pDoc = GetActiveDocument();
	const bool hasDoc = (pDoc != nullptr && pDoc->IsOpen() && pDoc->GetTotalPages() > 0);

	if (!hasDoc && m_documents.empty() && m_pdfView.IsHoveringWelcomeAction())
	{
		::SetCursor(m_hHandCursor ? m_hHandCursor : ::LoadCursor(nullptr, IDC_HAND));
		return TRUE;
	}

	if (hasDoc && IsHandPanModeActive())
	{
		::SetCursor(m_hHandCursor ? m_hHandCursor : ::LoadCursor(nullptr, IDC_HAND));
		return TRUE;
	}

	if (hasDoc && m_areaCapture.IsActive())
	{
		if (m_areaCapture.HitTestActionBar(point) != CAreaCaptureController::CAPTURE_ACT_NONE)
			::SetCursor(m_hHandCursor ? m_hHandCursor : ::LoadCursor(nullptr, IDC_HAND));
		else
			::SetCursor(::LoadCursor(nullptr, IDC_CROSS));
		return TRUE;
	}

	if (hasDoc && IsInlineTextAnnotVisible())
	{
		HCURSOR hAnnotCursor = nullptr;
		if (m_inlineAnnotCtrl.QueryCursor(point, m_hHandCursor, hAnnotCursor) && hAnnotCursor)
		{
			::SetCursor(hAnnotCursor);
			return TRUE;
		}
	}

	if (hasDoc && IsSelectionActionBarVisible() &&
		HitTestSelectionActionBar(point) != SEL_BAR_NONE)
	{
		::SetCursor(m_hHandCursor ? m_hHandCursor : ::LoadCursor(nullptr, IDC_HAND));
		return TRUE;
	}

	bool overPage = false;
	bool overLink = false;
	bool overFreeTextAnnot = false;
	if (hasDoc)
	{
		const int pageNumber = GetPageAtViewPoint(point, false);
		if (pageNumber >= 0 && pageNumber < pDoc->GetTotalPages())
		{
			overPage = true;
			if (!m_isSelecting)
			{
				PdfLinkHit linkHit;
				overLink = HitTestLink(point, linkHit);
				if (!overLink && !IsInlineTextAnnotVisible())
				{
					int hitPage = -1;
					PageAnnotHitInfo hitInfo;
					if (HitTestAnnotationAtViewPoint(point, hitPage, hitInfo) &&
						hitInfo.type == PDF_ANNOT_FREE_TEXT)
					{
						overFreeTextAnnot = true;
					}
				}
			}
		}
	}

	if (overLink || overFreeTextAnnot)
		::SetCursor(m_hHandCursor ? m_hHandCursor : ::LoadCursor(nullptr, IDC_HAND));
	else if (overPage)
		::SetCursor(::LoadCursor(nullptr, IDC_IBEAM));
	else
		::SetCursor(::LoadCursor(nullptr, IDC_ARROW));
	return TRUE;
}

void CXiaoGongPDFDlg::ResetPanOffset()
{
	m_panOffset.x = 0;
	m_panOffset.y = 0;
}

// ============================================================================
// 连续滚动排版委托与页面渲染实现（O(1) LRU 缓存 + 智能保色夜间/深色柔和滤镜）
// ============================================================================

void CXiaoGongPDFDlg::CalculatePagePositions(bool recalcScale)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0 || !m_pdfView.GetSafeHwnd())
		return;

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	m_layoutEngine.CalculatePagePositions(pDoc, viewRect.Size(), m_dpi, recalcScale, &m_renderLock);
}

HBITMAP CXiaoGongPDFDlg::RenderContinuousPageToCache(int pageNumber, HDC hDC)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pageNumber < 0 || pageNumber >= pDoc->GetTotalPages())
		return nullptr;

	CSingleLock lock(&m_renderLock, TRUE);
	fz_context* ctx = pDoc->GetContext();
	fz_document* doc = pDoc->GetDocument();
	if (!ctx || !doc)
		return nullptr;

	const int rotation = pDoc->GetPageRotation(pageNumber);
	float pageWidth = 0.0f;
	float pageHeight = 0.0f;
	fz_rect bounds = { 0 };
	const bool gotBounds = pDoc->GetPageBounds(pageNumber, pageWidth, pageHeight);
	bool gotBaseBounds = pDoc->GetPageBaseBounds(pageNumber, bounds);
	if (!gotBounds || !gotBaseBounds)
	{
		fz_page* pPage = nullptr;
		bool loadFailed = false;
		fz_var(pPage);
		fz_var(bounds);
		fz_var(gotBaseBounds);
		fz_var(loadFailed);
		fz_try(ctx)
		{
			pPage = fz_load_page(ctx, doc, pageNumber);
			if (!pPage)
				fz_throw(ctx, FZ_ERROR_GENERIC, "Failed to load page");
			bounds = fz_bound_page(ctx, pPage);
			gotBaseBounds = true;
		}
		fz_always(ctx)
		{
			if (pPage)
				fz_drop_page(ctx, pPage);
		}
		fz_catch(ctx)
		{
			loadFailed = true;
		}
		if (loadFailed)
			return nullptr;

		if (!gotBounds)
		{
			pageWidth = bounds.x1 - bounds.x0;
			pageHeight = bounds.y1 - bounds.y0;
			if (rotation == 90 || rotation == 270)
				std::swap(pageWidth, pageHeight);
		}
	}

	const float uniformScale = pDoc->GetUniformScale();
	if (uniformScale <= 0.0f)
		return nullptr;

	int width = 0, height = 0;
	float renderScale = 0.0f;
	if (!CalculatePageCacheRenderSize(pageWidth, pageHeight, uniformScale, width, height, renderScale))
		return nullptr;
	const PageRenderTheme theme = CurrentPageRenderTheme();
	const ::PageCacheKey key{
		pageNumber,
		width,
		height,
		rotation,
		static_cast<unsigned char>(theme)
	};

	if (HBITMAP hCached = pDoc->FindCachedPageBitmap(key))
		return hCached;

	BITMAPINFO bmi = { 0 };
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = width;
	bmi.bmiHeader.biHeight = -height;
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	BYTE* pBits = nullptr;
	HBITMAP hBitmap = ::CreateDIBSection(hDC, &bmi, DIB_RGB_COLORS,
		reinterpret_cast<void**>(&pBits), nullptr, 0);
	if (!hBitmap || !pBits)
	{
		if (hBitmap)
			::DeleteObject(hBitmap);
		return nullptr;
	}

	fz_pixmap* pPixmap = nullptr;
	fz_device* pDev = nullptr;
	bool rendered = false;
	fz_var(pPixmap);
	fz_var(pDev);
	fz_var(rendered);
	fz_try(ctx)
	{
		fz_display_list* pList = pDoc->GetDisplayList(pageNumber);
		if (!pList)
			fz_throw(ctx, FZ_ERROR_GENERIC, "Failed to create display list");
		pPixmap = fz_new_pixmap_with_data(ctx, fz_device_bgr(ctx),
			width, height, nullptr, 1, width * 4, pBits);
		fz_clear_pixmap_with_value(ctx, pPixmap, 0xff);
		const fz_matrix ctm = BuildPageRenderMatrix(bounds, renderScale, rotation);
		pDev = fz_new_draw_device(ctx, ctm, pPixmap);
		fz_run_display_list(ctx, pList, pDev, fz_identity, fz_infinite_rect, nullptr);
		fz_close_device(ctx, pDev);
		rendered = true;
	}
	fz_always(ctx)
	{
		if (pDev)
		{
			fz_drop_device(ctx, pDev);
			pDev = nullptr;
		}
		if (pPixmap)
		{
			fz_drop_pixmap(ctx, pPixmap);
			pPixmap = nullptr;
		}
	}
	fz_catch(ctx)
	{
		rendered = false;
	}

	if (!rendered)
	{
		::DeleteObject(hBitmap);
		return nullptr;
	}

	ApplyThemeFilterToBitmapBits(theme, pBits, width, height, width * 4);
	const size_t bmpBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4u;
	if (!pDoc->PutCachedPageBitmap(key, hBitmap, bmpBytes))
	{
		::DeleteObject(hBitmap);
		return nullptr;
	}
	return hBitmap;
}

void CXiaoGongPDFDlg::PrefetchNearbyPages()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || !m_pdfView.GetSafeHwnd())
		return;

	const int totalPages = pDoc->GetTotalPages();
	const auto& pageYPositions = m_layoutEngine.GetPageYPositions();
	const auto& pageHeights = m_layoutEngine.GetPageHeights();
	if (totalPages <= 0 ||
		static_cast<int>(pageYPositions.size()) != totalPages ||
		static_cast<int>(pageHeights.size()) != totalPages)
	{
		return;
	}

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	const int screenHeight = viewRect.Height();
	if (screenHeight <= 0)
		return;

	const int scrollPos = pDoc->GetScrollPosition();
	const float uniformScale = pDoc->GetUniformScale();
	if (uniformScale <= 0.0f)
		return;

	const int top = max(0, scrollPos - 2 * screenHeight);
	const int bottom = scrollPos + 3 * screenHeight;
	const int center = scrollPos + screenHeight / 2;
	const unsigned char themeByte = static_cast<unsigned char>(CurrentPageRenderTheme());

	int bestPage = -1;
	int bestDistance = INT_MAX;
	{
		CSingleLock lock(&m_renderLock, TRUE);
		for (int i = 0; i < totalPages; ++i)
		{
			const int pageTop = pageYPositions[i];
			const int pageBottom = pageTop + pageHeights[i];
			if (pageBottom < top || pageTop > bottom ||
				(pageBottom >= scrollPos && pageTop <= scrollPos + screenHeight))
			{
				continue;
			}
			float width = 0.0f, height = 0.0f;
			if (!pDoc->GetPageBounds(i, width, height))
				continue;
			int renderWidth = 0, renderHeight = 0;
			float renderScale = 0.0f;
			if (!CalculatePageCacheRenderSize(width, height, uniformScale,
				renderWidth, renderHeight, renderScale))
				continue;
			const ::PageCacheKey key{
				i,
				renderWidth,
				renderHeight,
				pDoc->GetPageRotation(i),
				themeByte
			};
			if (pDoc->HasCachedPageBitmap(key))
				continue;
			const int distance = abs((pageTop + pageBottom) / 2 - center);
			if (distance < bestDistance)
			{
				bestPage = i;
				bestDistance = distance;
			}
		}
	}

	if (bestPage < 0)
		return;

	CDC* pDC = m_pdfView.GetDC();
	if (!pDC)
		return;
	const bool rendered = RenderContinuousPageToCache(bestPage, pDC->GetSafeHdc()) != nullptr;
	m_pdfView.ReleaseDC(pDC);
	if (rendered)
		SetTimer(TIMER_ID_PAGE_PREFETCH, 30, nullptr);
}

void CXiaoGongPDFDlg::RenderVisiblePages()
{
	CPDFDocument* pActiveDoc = GetActiveDocument();
	if (!pActiveDoc || !pActiveDoc->IsOpen() || !m_pdfView.GetSafeHwnd())
		return;

	const int totalPages = pActiveDoc->GetTotalPages();
	const auto& pageYPositions = m_layoutEngine.GetPageYPositions();
	const auto& pageHeights = m_layoutEngine.GetPageHeights();
	const auto& pageRowTops = m_layoutEngine.GetPageRowTops();
	if (totalPages <= 0 || pageYPositions.empty())
		return;

	if (static_cast<int>(pageYPositions.size()) < totalPages ||
		static_cast<int>(pageHeights.size()) < totalPages ||
		static_cast<int>(pageRowTops.size()) < totalPages)
	{
#ifdef _DEBUG
		TRACE(_T("RenderVisiblePages: vector大小不匹配，跳过渲染。totalPages=%d, yPos=%d\n"),
			totalPages, static_cast<int>(pageYPositions.size()));
#endif
		return;
	}

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	const int viewHeight = viewRect.Height();
	const int viewWidth = viewRect.Width();
	if (viewWidth <= 0 || viewHeight <= 0)
		return;

	pActiveDoc->TouchActive();

	const int scrollPos = pActiveDoc->GetScrollPosition();
	const float uniformScale = pActiveDoc->GetUniformScale();
	const int visibleTop = scrollPos;
	const int visibleBottom = scrollPos + viewHeight;
	const int pageSpacing = CPDFLayoutEngine::PageSpacing(m_dpi);

	CSingleLock lock(&m_renderLock, TRUE);

	CDC* pDC = m_pdfView.GetDC();
	if (!pDC)
		return;
	CDC memDC;
	CBitmap bmp;
	if (!memDC.CreateCompatibleDC(pDC) ||
		!bmp.CreateCompatibleBitmap(pDC, viewWidth, viewHeight))
	{
		m_pdfView.ReleaseDC(pDC);
		return;
	}
	CBitmap* pOldBmp = memDC.SelectObject(&bmp);

	memDC.FillSolidRect(0, 0, viewWidth, viewHeight, ViewBgColor());

	auto firstVisibleIt = std::lower_bound(pageRowTops.begin(),
		pageRowTops.begin() + totalPages, visibleTop);
	int firstVisibleIndex = static_cast<int>(firstVisibleIt - pageRowTops.begin());
	if (firstVisibleIndex >= totalPages)
		firstVisibleIndex = totalPages - 1;
	if (firstVisibleIndex > 0)
		--firstVisibleIndex;
	while (firstVisibleIndex > 0 &&
		pageRowTops[firstVisibleIndex - 1] == pageRowTops[firstVisibleIndex])
	{
		--firstVisibleIndex;
	}

	auto lastVisibleIt = std::upper_bound(pageRowTops.begin(),
		pageRowTops.begin() + totalPages, visibleBottom + pageSpacing);
	int lastVisibleIndex = static_cast<int>(lastVisibleIt - pageRowTops.begin());
	if (lastVisibleIndex < totalPages - 1)
		++lastVisibleIndex;
	while (lastVisibleIndex + 1 < totalPages &&
		pageRowTops[lastVisibleIndex + 1] == pageRowTops[lastVisibleIndex])
	{
		++lastVisibleIndex;
	}

	const auto& matchesByPage = pActiveDoc->GetSearchMatchesByPage();
	const auto& searchMatches = pActiveDoc->GetSearchMatches();
	const int curMatchIdx = pActiveDoc->GetCurrentMatchIndex();

	for (int i = firstVisibleIndex; i < totalPages && i <= lastVisibleIndex; ++i)
	{
		const int pageY = pageYPositions[i];
		const int pageHeight = pageHeights[i];

		if (pageY + pageHeight < visibleTop || pageY > visibleBottom)
			continue;

		HBITMAP hBitmap = RenderContinuousPageToCache(i, memDC.GetSafeHdc());
		if (!hBitmap)
			continue;

		BITMAP bmpInfo = { 0 };
		if (!::GetObject(hBitmap, sizeof(bmpInfo), &bmpInfo) ||
			bmpInfo.bmWidth <= 0 || bmpInfo.bmHeight == 0)
		{
			continue;
		}
		const int width = bmpInfo.bmWidth;
		const int height = abs(bmpInfo.bmHeight);
		const int rotation = pActiveDoc->GetPageRotation(i);

		const std::vector<int>* pMatchIndices =
			(i >= 0 && i < static_cast<int>(matchesByPage.size())) ? &matchesByPage[i] : nullptr;
		const bool pageHasHighlights = pMatchIndices && !pMatchIndices->empty();
		fz_rect bounds = { 0 };
		const bool gotBaseBounds = pageHasHighlights && TryGetPageBaseBounds(i, bounds);

		CDC pageDC;
		pageDC.CreateCompatibleDC(&memDC);
		HBITMAP oldPageBmp = static_cast<HBITMAP>(pageDC.SelectObject(hBitmap));

		int destX = 0;
		int destY = 0;
		int displayWidth = 0, displayHeight = 0;
		if (!GetPageViewPlacement(i, viewWidth, destX, destY, &displayWidth, &displayHeight))
		{
			pageDC.SelectObject(oldPageBmp);
			continue;
		}

		// 缓存分辨率受限时仍按原排版尺寸显示，保持滚动、命中测试和批注坐标一致。
		if (width == displayWidth && height == displayHeight)
		{
			memDC.BitBlt(destX, destY, width, height, &pageDC, 0, 0, SRCCOPY);
		}
		else
		{
			const int oldMode = memDC.SetStretchBltMode(HALFTONE);
			CPoint oldOrigin = memDC.SetBrushOrg(0, 0);
			memDC.StretchBlt(destX, destY, displayWidth, displayHeight,
				&pageDC, 0, 0, width, height, SRCCOPY);
			memDC.SetBrushOrg(oldOrigin);
			memDC.SetStretchBltMode(oldMode);
		}

		if (pageHasHighlights && pMatchIndices && gotBaseBounds)
		{
			for (int matchIdx : *pMatchIndices)
			{
				if (matchIdx < 0 || matchIdx >= static_cast<int>(searchMatches.size()))
					continue;
				CRect highlightRect = TransformQuadToBitmapRect(
					searchMatches[matchIdx].quad, bounds, rotation, uniformScale);
				highlightRect.OffsetRect(destX, destY);
				if (highlightRect.IsRectEmpty() || highlightRect.Width() <= 0 || highlightRect.Height() <= 0)
					continue;

				const COLORREF fillColor = (matchIdx == curMatchIdx) ? RGB(255, 150, 0) : RGB(255, 200, 0);

				CDC tempDC;
				tempDC.CreateCompatibleDC(&memDC);
				CBitmap tempBmp;
				tempBmp.CreateCompatibleBitmap(&memDC, highlightRect.Width(), highlightRect.Height());
				CBitmap* pOldTempBmp = tempDC.SelectObject(&tempBmp);
				tempDC.FillSolidRect(0, 0, highlightRect.Width(), highlightRect.Height(), fillColor);

				BLENDFUNCTION bf = {};
				bf.BlendOp = AC_SRC_OVER;
				bf.BlendFlags = 0;
				bf.SourceConstantAlpha = (matchIdx == curMatchIdx) ? 200 : 180;
				bf.AlphaFormat = 0;
				memDC.AlphaBlend(highlightRect.left, highlightRect.top,
					highlightRect.Width(), highlightRect.Height(),
					&tempDC, 0, 0, highlightRect.Width(), highlightRect.Height(), bf);
				tempDC.SelectObject(pOldTempBmp);

				CPen borderPen(PS_SOLID, 1, RGB(255, 140, 0));
				CPen* pOldPen = memDC.SelectObject(&borderPen);
				HGDIOBJ pOldBrush = memDC.SelectStockObject(NULL_BRUSH);
				memDC.Rectangle(highlightRect);
				memDC.SelectObject(pOldBrush);
				memDC.SelectObject(pOldPen);
			}
		}

		pageDC.SelectObject(oldPageBmp);
	}

	memDC.SelectObject(pOldBmp);
	HBITMAP hNewBitmap = static_cast<HBITMAP>(bmp.Detach());

	if (hNewBitmap)
	{
		m_pdfView.SetDisplayBitmap(hNewBitmap);
		SafeDeleteBitmap(m_hContinuousViewBitmap);
		m_hContinuousViewBitmap = hNewBitmap;
		m_pdfView.RedrawWindow(NULL, NULL, RDW_INVALIDATE | RDW_NOERASE);
	}

	m_pdfView.ReleaseDC(pDC);
	lock.Unlock();

	KillTimer(TIMER_ID_PAGE_PREFETCH);
	SetTimer(TIMER_ID_PAGE_PREFETCH, 180, nullptr);

	const int curPage = pActiveDoc->GetCurrentPage();
	const int newCurrentPage = GetPageAtPosition(scrollPos + viewHeight / 2);
	if (newCurrentPage != curPage && newCurrentPage >= 0 && newCurrentPage < totalPages &&
		!IsSameLayoutRow(curPage, newCurrentPage))
	{
		pActiveDoc->SetCurrentPage(newCurrentPage);
		UpdatePageControls();
		m_thumbnailListWnd.SetCurrentPage(newCurrentPage, true);
	}
}

void CXiaoGongPDFDlg::OnVScroll(UINT nSBCode, UINT nPos, CScrollBar* pScrollBar)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen())
	{
		CDialogEx::OnVScroll(nSBCode, nPos, pScrollBar);
		return;
	}

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	const int pageSize = viewRect.Height();
	const int lineStep = DpiScalePx(40);
	int newPos = pDoc->GetScrollPosition();

	switch (nSBCode)
	{
	case SB_TOP:
		newPos = 0;
		break;
	case SB_BOTTOM:
		newPos = max(0, m_layoutEngine.GetTotalScrollHeight() - pageSize);
		break;
	case SB_LINEUP:
		newPos -= lineStep;
		break;
	case SB_LINEDOWN:
		newPos += lineStep;
		break;
	case SB_PAGEUP:
		newPos -= pageSize;
		break;
	case SB_PAGEDOWN:
		newPos += pageSize;
		break;
	case SB_THUMBPOSITION:
	case SB_THUMBTRACK:
	default:
		return;
	}

	ScrollToVerticalPosition(newPos);
}

void CXiaoGongPDFDlg::OnHScroll(UINT nSBCode, UINT nPos, CScrollBar* pScrollBar)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen())
	{
		CDialogEx::OnHScroll(nSBCode, nPos, pScrollBar);
		return;
	}

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	const int pageSize = viewRect.Width();
	const int lineStep = DpiScalePx(40);
	const int horizContentWidth = GetVisibleHorizontalContentWidth(viewRect.Height());
	int newPos = pDoc->GetHorizontalScrollPosition();

	switch (nSBCode)
	{
	case SB_LEFT:
		newPos = 0;
		break;
	case SB_RIGHT:
		newPos = max(0, horizContentWidth - pageSize);
		break;
	case SB_LINELEFT:
		newPos -= lineStep;
		break;
	case SB_LINERIGHT:
		newPos += lineStep;
		break;
	case SB_PAGELEFT:
		newPos -= pageSize;
		break;
	case SB_PAGERIGHT:
		newPos += pageSize;
		break;
	case SB_THUMBPOSITION:
	case SB_THUMBTRACK:
	default:
		return;
	}

	ScrollToHorizontalPosition(newPos);
}

void CXiaoGongPDFDlg::UpdateScrollBar()
{
	if (m_isFullscreen)
	{
		m_pdfView.ShowScrollBar(SB_VERT, FALSE);
		m_pdfView.ShowScrollBar(SB_HORZ, FALSE);
		if (m_pdfVerticalScrollBar.GetSafeHwnd())
			m_pdfVerticalScrollBar.ShowWindow(SW_HIDE);
		if (m_pdfHorizontalScrollBar.GetSafeHwnd())
			m_pdfHorizontalScrollBar.ShowWindow(SW_HIDE);
		if (m_pdfScrollCorner.GetSafeHwnd())
			m_pdfScrollCorner.ShowWindow(SW_HIDE);
		return;
	}

	m_pdfView.ShowScrollBar(SB_VERT, FALSE);
	m_pdfView.ShowScrollBar(SB_HORZ, FALSE);

	CPDFDocument* pDoc = GetActiveDocument();
	const bool hasDoc = (pDoc != nullptr && pDoc->IsOpen());
	const int totalScrollH = m_layoutEngine.GetTotalScrollHeight();
	const int sbSize = ScrollBarThickness();

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	int scrollPos = hasDoc ? pDoc->GetScrollPosition() : 0;
	int scrollPosH = hasDoc ? pDoc->GetHorizontalScrollPosition() : 0;

	scrollPos = max(0, min(scrollPos, max(0, totalScrollH - viewRect.Height())));
	int horizontalContentWidth = GetVisibleHorizontalContentWidth(viewRect.Height());
	scrollPosH = max(0, min(scrollPosH, max(0, horizontalContentWidth - viewRect.Width())));
	if (hasDoc)
	{
		pDoc->SetScrollPosition(scrollPos);
		pDoc->SetHorizontalScrollPosition(scrollPosH);
	}

	bool showHorizontalBar = hasDoc && horizontalContentWidth > viewRect.Width();
	if (m_pdfHorizontalScrollBar.GetSafeHwnd() &&
		(m_pdfHorizontalScrollBar.IsWindowVisible() != FALSE) != showHorizontalBar &&
		m_statusBar.GetSafeHwnd())
	{
		CRect pdfRect, statusRect;
		m_pdfView.GetWindowRect(&pdfRect);
		m_statusBar.GetWindowRect(&statusRect);
		ScreenToClient(&pdfRect);
		ScreenToClient(&statusRect);
		const int viewHeight = max(1, statusRect.top - pdfRect.top - (showHorizontalBar ? sbSize : 0));
		m_pdfView.SetWindowPos(nullptr, 0, 0, pdfRect.Width(), viewHeight,
			SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
		if (m_pdfVerticalScrollBar.GetSafeHwnd())
		{
			m_pdfVerticalScrollBar.SetWindowPos(nullptr, 0, 0, sbSize, viewHeight,
				SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
		}
		m_pdfView.GetClientRect(&viewRect);
		scrollPos = max(0, min(scrollPos, max(0, totalScrollH - viewRect.Height())));
		horizontalContentWidth = GetVisibleHorizontalContentWidth(viewRect.Height());
		scrollPosH = max(0, min(scrollPosH, max(0, horizontalContentWidth - viewRect.Width())));
		if (hasDoc)
		{
			pDoc->SetScrollPosition(scrollPos);
			pDoc->SetHorizontalScrollPosition(scrollPosH);
		}
		showHorizontalBar = hasDoc && horizontalContentWidth > viewRect.Width();
	}

	if (m_pdfVerticalScrollBar.GetSafeHwnd())
	{
		m_pdfVerticalScrollBar.SetRange(totalScrollH, viewRect.Height(), scrollPos);
		m_pdfVerticalScrollBar.ShowWindow(hasDoc && totalScrollH > viewRect.Height() ?
			SW_SHOW : SW_HIDE);
	}
	if (m_pdfHorizontalScrollBar.GetSafeHwnd())
	{
		m_pdfHorizontalScrollBar.SetRange(horizontalContentWidth, viewRect.Width(), scrollPosH);
		m_pdfHorizontalScrollBar.ShowWindow(showHorizontalBar ? SW_SHOW : SW_HIDE);
	}
	if (m_pdfScrollCorner.GetSafeHwnd())
		m_pdfScrollCorner.ShowWindow(showHorizontalBar ? SW_SHOW : SW_HIDE);
}

int CXiaoGongPDFDlg::GetLayoutRowPixelWidth(int pageNumber) const
{
	return m_layoutEngine.GetLayoutRowPixelWidth(GetActiveDocument(), pageNumber, m_dpi);
}

int CXiaoGongPDFDlg::GetVisibleHorizontalContentWidth(int viewHeight) const
{
	return m_layoutEngine.GetVisibleHorizontalContentWidth(GetActiveDocument(), viewHeight, m_dpi);
}

void CXiaoGongPDFDlg::ScrollToVerticalPosition(int position)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen())
		return;
	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	position = max(0, min(position, max(0, m_layoutEngine.GetTotalScrollHeight() - viewRect.Height())));
	if (position == pDoc->GetScrollPosition())
		return;
	ClearActiveCaptureRect();
	pDoc->SetScrollPosition(position);
	UpdateScrollBar();
	RenderVisiblePages();
}

void CXiaoGongPDFDlg::ScrollToHorizontalPosition(int position)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen())
		return;
	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	const int horizContentWidth = GetVisibleHorizontalContentWidth(viewRect.Height());
	position = max(0, min(position, max(0, horizContentWidth - viewRect.Width())));
	if (position == pDoc->GetHorizontalScrollPosition())
		return;
	ClearActiveCaptureRect();
	pDoc->SetHorizontalScrollPosition(position);
	UpdateScrollBar();
	RenderVisiblePages();
}

int CXiaoGongPDFDlg::GetPageAtPosition(int yPos) const
{
	return m_layoutEngine.GetPageAtPosition(GetActiveDocument(), yPos);
}

void CXiaoGongPDFDlg::GetLayoutRowPages(int pageNumber, int& outLeftPage, int& outRightPage) const
{
	m_layoutEngine.GetLayoutRowPages(GetActiveDocument(), pageNumber, outLeftPage, outRightPage);
}

bool CXiaoGongPDFDlg::IsSameLayoutRow(int pageA, int pageB) const
{
	return m_layoutEngine.IsSameLayoutRow(GetActiveDocument(), pageA, pageB);
}

int CXiaoGongPDFDlg::GetPrevSpreadPage(int pageNumber) const
{
	return m_layoutEngine.GetPrevSpreadPage(GetActiveDocument(), pageNumber);
}

int CXiaoGongPDFDlg::GetNextSpreadPage(int pageNumber) const
{
	return m_layoutEngine.GetNextSpreadPage(GetActiveDocument(), pageNumber);
}

bool CXiaoGongPDFDlg::GetPageViewPlacement(int pageNumber, int viewWidth,
	int& outOffsetX, int& outOffsetY, int* pOutWidth, int* pOutHeight)
{
	return m_layoutEngine.GetPageViewPlacement(
		GetActiveDocument(), pageNumber, viewWidth, m_panOffset, m_dpi,
		outOffsetX, outOffsetY, pOutWidth, pOutHeight, &m_renderLock);
}

int CXiaoGongPDFDlg::GetPageAtViewPoint(CPoint viewPt, bool allowNearestFallback)
{
	if (!m_pdfView.GetSafeHwnd())
		return -1;
	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	return m_layoutEngine.GetPageAtViewPoint(
		GetActiveDocument(), viewPt, viewRect.Width(), m_panOffset, m_dpi,
		allowNearestFallback, &m_renderLock);
}

void CXiaoGongPDFDlg::ApplyPageLayoutMode(PageLayoutMode mode)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetLayoutMode() == mode)
		return;

	ClearSelection();
	ClearActiveCaptureRect();

	const int totalPages = pDoc->GetTotalPages();
	const int anchorPage = max(0, min(pDoc->GetCurrentPage(), max(0, totalPages - 1)));
	pDoc->SetLayoutMode(mode);
	UpdatePageLayoutButton();

	if (totalPages > 0)
	{
		if (pDoc->GetZoomMode() == ZOOM_CUSTOM)
			pDoc->SetZoom(1.0f, ZOOM_CUSTOM);
		CalculatePagePositions(true);

		CRect viewRect;
		m_pdfView.GetClientRect(&viewRect);
		const int maxScroll = max(0, m_layoutEngine.GetTotalScrollHeight() - viewRect.Height());
		const auto& rowTops = m_layoutEngine.GetPageRowTops();
		if (anchorPage < static_cast<int>(rowTops.size()))
			pDoc->SetScrollPosition(max(0, min(rowTops[anchorPage], maxScroll)));
		pDoc->SetHorizontalScrollPosition(0);
		pDoc->SetCurrentPage(anchorPage);

		UpdateScrollBar();
		RenderVisiblePages();
		UpdatePageControls();
		SaveReadingPosition(pDoc);
		UpdateStatusBar();
	}
}

// ============================================================================
// 全文搜索线程调度与结果导航实现（状态单一存储于 CPDFDocument）
// ============================================================================

void CXiaoGongPDFDlg::StopSearch()
{
	if (m_pSearchParams)
	{
		m_pSearchParams->cancelled.store(true);
		m_retiredSearches.push_back(m_pSearchParams);
		m_pSearchParams = nullptr;
	}
	m_isSearching = false;
}

void CXiaoGongPDFDlg::ReleaseSearchThread(PDFSearchParams* pParams)
{
	if (!pParams || !pParams->pThread)
		return;

	if (pParams->pThread->m_hThread)
		WaitForSingleObject(pParams->pThread->m_hThread, INFINITE);

	delete pParams->pThread;
	pParams->pThread = nullptr;
}

void CXiaoGongPDFDlg::CleanupSearches()
{
	StopSearch();
	while (!m_retiredSearches.empty())
	{
		PDFSearchParams* pParams = m_retiredSearches.back();
		m_retiredSearches.pop_back();
		if (pParams)
		{
			pParams->cancelled.store(true);
			ReleaseSearchThread(pParams);
			delete pParams;
		}
	}
}

void CXiaoGongPDFDlg::RefreshSearchResultsList()
{
	if (!m_searchResultsList.GetSafeHwnd())
		return;

	const CPDFDocument* pDoc = GetActiveDocument();
	static const std::vector<SearchMatch> kEmptyMatches;
	const std::vector<SearchMatch>& matches =
		(pDoc && pDoc->IsOpen()) ? pDoc->GetSearchMatches() : kEmptyMatches;
	const int curMatchIdx = (pDoc && pDoc->IsOpen()) ? pDoc->GetCurrentMatchIndex() : -1;

	CString title;
	if (m_isSearching)
		title = _T("正在搜索");
	else
		title.Format(_T("搜索结果 (%d)"), static_cast<int>(matches.size()));
	m_searchResultsHeader.SetWindowText(title);

	m_updatingSearchResultsList = true;
	m_searchResultsList.SetRedraw(FALSE);
	m_searchResultsList.DeleteAllItems();
	for (size_t i = 0; i < matches.size(); ++i)
	{
		CString page;
		page.Format(_T("%d"), matches[i].pageNumber + 1);
		const int row = m_searchResultsList.InsertItem(static_cast<int>(i), page);
		if (row >= 0)
		{
			m_searchResultsList.SetItemText(row, 1,
				matches[i].context.IsEmpty() ? _T("匹配内容") :
				matches[i].context.GetString());
		}
	}
	if (curMatchIdx >= 0 && curMatchIdx < m_searchResultsList.GetItemCount())
	{
		m_searchResultsList.SetItemState(curMatchIdx,
			LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
		m_searchResultsList.EnsureVisible(curMatchIdx, FALSE);
	}
	m_searchResultsList.SetRedraw(TRUE);
	m_searchResultsList.Invalidate(FALSE);
	m_updatingSearchResultsList = false;

	CString count;
	count.Format(_T("%d/%d"), curMatchIdx >= 0 ? curMatchIdx + 1 : 0,
		static_cast<int>(matches.size()));
	m_searchMatchCount.SetWindowText(count);

	const BOOL canNavigate = !m_isSearching && !matches.empty();
	m_btnPrevMatch.EnableWindow(canNavigate);
	m_btnNextMatch.EnableWindow(canNavigate);
}

void CXiaoGongPDFDlg::NavigateToSearchMatch(int index)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (m_isSearching || !pDoc || !pDoc->IsOpen())
		return;

	const auto& matches = pDoc->GetSearchMatches();
	if (index < 0 || index >= static_cast<int>(matches.size()))
		return;

	pDoc->SetCurrentMatchIndex(index);
	CString count;
	count.Format(_T("%d/%d"), index + 1, static_cast<int>(matches.size()));
	m_searchMatchCount.SetWindowText(count);
	if (m_searchResultsList.GetSafeHwnd() && index < m_searchResultsList.GetItemCount())
	{
		m_updatingSearchResultsList = true;
		m_searchResultsList.SetItemState(-1, 0, LVIS_SELECTED | LVIS_FOCUSED);
		m_searchResultsList.SetItemState(index,
			LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
		m_searchResultsList.EnsureVisible(index, FALSE);
		m_updatingSearchResultsList = false;
	}

	const int targetPage = matches[index].pageNumber;
	ReadingHistoryEntry beforeMatchEntry;
	const bool hadBeforeMatch = CaptureCurrentReadingHistoryEntry(beforeMatchEntry);
	const int prevScrollY = pDoc->GetScrollPosition();
	const int prevScrollX = pDoc->GetHorizontalScrollPosition();
	pDoc->SetCurrentPage(targetPage);
	UpdatePageControls();
	ScrollToMatchVisible(targetPage, matches[index].quad);
	if (pDoc->GetScrollPosition() == prevScrollY &&
		pDoc->GetHorizontalScrollPosition() == prevScrollX)
	{
		RenderVisiblePages();
	}
	if (hadBeforeMatch)
		CommitNavigationHistoryIfMoved(beforeMatchEntry, DpiScalePx(96));
}

void CXiaoGongPDFDlg::OnSearchResultSelected(NMHDR* pNMHDR, LRESULT* pResult)
{
	NMLISTVIEW* pChange = reinterpret_cast<NMLISTVIEW*>(pNMHDR);
	if (!m_updatingSearchResultsList && pChange->iItem >= 0 &&
		(pChange->uNewState & LVIS_SELECTED) && !(pChange->uOldState & LVIS_SELECTED))
	{
		NavigateToSearchMatch(pChange->iItem);
	}
	*pResult = 0;
}

void CXiaoGongPDFDlg::OnCloseSearchResults()
{
	m_searchResultsVisible = false;
	if (m_outlineVisible && HasActiveOpenDocument() && m_sidebarSyncedDoc != GetActiveDocument())
		SyncSidebarForActiveDocument();
	CRect rect;
	GetClientRect(&rect);
	SendMessage(WM_SIZE, SIZE_RESTORED, MAKELPARAM(rect.Width(), rect.Height()));
}

void CXiaoGongPDFDlg::OnCloseSearchPopup()
{
	StopSearch();
	ClearSearchResults();

	m_searchToolsVisible = false;
	m_searchPopup.ShowWindow(SW_HIDE);
	m_editSearch.ShowWindow(SW_HIDE);
	m_searchMatchCount.ShowWindow(SW_HIDE);
	m_btnPrevMatch.ShowWindow(SW_HIDE);
	m_btnNextMatch.ShowWindow(SW_HIDE);
	m_btnCloseSearchPopup.ShowWindow(SW_HIDE);
	m_pdfView.RedrawWindow(nullptr, nullptr,
		RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
	FocusPdfView();
}

LRESULT CXiaoGongPDFDlg::OnSearchProgress(WPARAM wParam, LPARAM lParam)
{
	UNREFERENCED_PARAMETER(wParam);
	UNREFERENCED_PARAMETER(lParam);
	return 0;
}

LRESULT CXiaoGongPDFDlg::OnSearchComplete(WPARAM wParam, LPARAM lParam)
{
	PDFSearchParams* pParams = reinterpret_cast<PDFSearchParams*>(lParam);
	auto retired = std::find(m_retiredSearches.begin(), m_retiredSearches.end(), pParams);
	if (retired != m_retiredSearches.end())
	{
		m_retiredSearches.erase(retired);
		ReleaseSearchThread(pParams);
		delete pParams;
		FinishPendingClose();
		return 0;
	}
	if (!pParams || pParams != m_pSearchParams || wParam != m_searchTaskId)
		return 0;

	m_isSearching = false;

	CPDFDocument* pActiveDoc = GetActiveDocument();
	if (pParams->cancelled.load() || m_closePending || pParams->pDoc != pActiveDoc ||
		!pActiveDoc || !pActiveDoc->IsOpen() || pActiveDoc->GetTotalPages() <= 0)
	{
		m_pSearchParams = nullptr;
		ReleaseSearchThread(pParams);
		delete pParams;
		FinishPendingClose();
		return 0;
	}

	if (!pParams->failed)
		pActiveDoc->SetSearchMatches(std::move(pParams->results));
	else
		pActiveDoc->SetSearchMatches(std::vector<SearchMatch>());

	const auto& matches = pActiveDoc->GetSearchMatches();
	if (matches.empty() && m_searchResultsVisible)
	{
		m_searchResultsVisible = false;
		RefreshDocumentLayout();
	}

	pActiveDoc->SetCurrentMatchIndex(matches.empty() ? -1 : 0);
	RefreshSearchResultsList();

	if (pParams->failed)
	{
		MessageBox(_T("无法读取文档文本，请检查文件是否仍可访问。"),
			_T("搜索失败"), MB_OK | MB_ICONERROR);
	}
	else if (!matches.empty())
	{
		NavigateToSearchMatch(0);
	}

	m_pSearchParams = nullptr;
	ReleaseSearchThread(pParams);
	delete pParams;

	RefreshCurrentView();
	FinishPendingClose();
	return 0;
}

void CXiaoGongPDFDlg::ClearSearchResults(bool keepPanel)
{
	CPDFDocument* pDoc = GetActiveDocument();
	const bool hadMatches = (pDoc && !pDoc->GetSearchMatches().empty());
	const bool hadPanel = m_searchResultsVisible;
	if (pDoc)
		pDoc->ClearSearchState();

	if (!keepPanel)
	{
		m_searchResultsVisible = false;
		if (hadPanel && m_outlineVisible && pDoc && pDoc->IsOpen() && m_sidebarSyncedDoc != pDoc)
			SyncSidebarForActiveDocument();
	}
	RefreshSearchResultsList();
	if (!keepPanel && hadPanel && m_searchResultsList.GetSafeHwnd())
		RefreshDocumentLayout();

	if (hadMatches && pDoc && pDoc->IsOpen() && pDoc->GetCurrentPage() >= 0)
		RenderVisiblePages();
}

bool CXiaoGongPDFDlg::TryGetPageBaseBounds(int pageNumber, fz_rect& outBounds) const
{
	return TryGetDocumentPageBaseBounds(
		const_cast<CXiaoGongPDFDlg*>(this)->GetActiveDocument(),
		pageNumber,
		outBounds,
		&const_cast<CXiaoGongPDFDlg*>(this)->m_renderLock);
}

void CXiaoGongPDFDlg::SearchPDF(const CString& keyword, bool caseSensitive)
{
	if (m_closePending)
		return;

	CString query(keyword);
	query.Trim();
	CPDFDocument* pActiveDoc = GetActiveDocument();
	if (!pActiveDoc || !pActiveDoc->IsOpen() || pActiveDoc->GetTotalPages() <= 0)
	{
		SetStatusBarMessage(_T("请先打开 PDF 文档"));
		return;
	}
	if (query.IsEmpty())
	{
		m_editSearch.SetFocus();
		return;
	}

	StopSearch();
	ClearSearchResults(true);

	pActiveDoc->SetSearchKeyword(query);
	m_searchCaseSensitive = caseSensitive;

	const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, query, -1, NULL, 0, NULL, NULL);
	if (utf8Len <= 0)
		return;
	std::vector<char> utf8Keyword(static_cast<size_t>(utf8Len));
	WideCharToMultiByte(CP_UTF8, 0, query, -1, utf8Keyword.data(), utf8Len, NULL, NULL);

	CStringW filePath(pActiveDoc->GetFilePath());
	const int pathLen = WideCharToMultiByte(CP_UTF8, 0, filePath, -1, NULL, 0, NULL, NULL);
	if (pathLen <= 0)
		return;
	std::vector<char> utf8Path(static_cast<size_t>(pathLen));
	WideCharToMultiByte(CP_UTF8, 0, filePath, -1, utf8Path.data(), pathLen, NULL, NULL);

	PDFSearchParams* pParams = new PDFSearchParams();
	pParams->notifyWnd = GetSafeHwnd();
	pParams->pDoc = pActiveDoc;
	pParams->taskId = ++m_searchTaskId;
	pParams->utf8Keyword = std::move(utf8Keyword);
	pParams->utf8Path = std::move(utf8Path);
	pParams->utf8Password = pActiveDoc->GetPassword();
	pParams->caseSensitive = caseSensitive;

	m_pSearchParams = pParams;
	m_isSearching = true;
	RefreshSearchResultsList();

	CWinThread* pSearchThread = AfxBeginThread(PDFSearchThreadProc, pParams,
		THREAD_PRIORITY_BELOW_NORMAL, 0, CREATE_SUSPENDED);
	if (pSearchThread)
	{
		pSearchThread->m_bAutoDelete = FALSE;
		pParams->pThread = pSearchThread;
		pSearchThread->ResumeThread();
	}
	else
	{
		m_isSearching = false;
		delete pParams;
		m_pSearchParams = nullptr;
		RefreshSearchResultsList();
		MessageBox(_T("无法启动搜索线程"), _T("错误"), MB_OK | MB_ICONERROR);
	}
}

void CXiaoGongPDFDlg::GoToNextMatch()
{
	if (m_isSearching)
		return;
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetSearchMatches().empty())
	{
		ShowSearchTools();
		return;
	}

	const int count = static_cast<int>(pDoc->GetSearchMatches().size());
	NavigateToSearchMatch((pDoc->GetCurrentMatchIndex() + 1) % count);
}

void CXiaoGongPDFDlg::GoToPrevMatch()
{
	if (m_isSearching)
		return;
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetSearchMatches().empty())
	{
		ShowSearchTools();
		return;
	}

	const int count = static_cast<int>(pDoc->GetSearchMatches().size());
	NavigateToSearchMatch((pDoc->GetCurrentMatchIndex() - 1 + count) % count);
}

void CXiaoGongPDFDlg::ShowSearchTools()
{
	if (m_isFullscreen)
		ExitFullscreen();
	m_searchToolsVisible = true;
	m_searchPopup.ShowWindow(SW_SHOW);
	m_editSearch.ShowWindow(SW_SHOW);
	m_searchMatchCount.ShowWindow(SW_SHOW);
	m_btnPrevMatch.ShowWindow(SW_SHOW);
	m_btnNextMatch.ShowWindow(SW_SHOW);
	m_btnCloseSearchPopup.ShowWindow(SW_SHOW);
	m_searchPopup.BringWindowToTop();
	m_editSearch.BringWindowToTop();
	m_searchMatchCount.BringWindowToTop();
	m_btnPrevMatch.BringWindowToTop();
	m_btnNextMatch.BringWindowToTop();
	m_btnCloseSearchPopup.BringWindowToTop();
	m_editSearch.SetFocus();
	m_editSearch.SetSel(0, -1);
	m_searchPopup.RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
	m_searchMatchCount.RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
	m_btnPrevMatch.RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
	m_btnNextMatch.RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
	m_btnCloseSearchPopup.RedrawWindow(nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_NOERASE);
}

void CXiaoGongPDFDlg::OnBtnFind()
{
	if (!m_searchToolsVisible)
	{
		ShowSearchTools();
		return;
	}
	if (m_isSearching)
		return;

	CString keyword;
	m_editSearch.GetWindowText(keyword);
	keyword.Trim();
	if (keyword.IsEmpty())
	{
		m_editSearch.SetFocus();
		return;
	}

	const CPDFDocument* pDoc = GetActiveDocument();
	if (!m_isSearching && pDoc && keyword == pDoc->GetSearchKeyword() &&
		!pDoc->GetSearchMatches().empty())
	{
		GoToNextMatch();
		return;
	}

	SearchPDF(keyword, m_searchCaseSensitive);
}

void CXiaoGongPDFDlg::OnBtnNextMatch()
{
	GoToNextMatch();
}

void CXiaoGongPDFDlg::OnBtnPrevMatch()
{
	GoToPrevMatch();
}

// ============================================================================
// 文本选择、超链接命中委托、区域截图与导出图片实现
// ============================================================================

bool CXiaoGongPDFDlg::ScreenPointToPdfCoords(CPoint viewPt, int pageNumber,
	float& pdfX, float& pdfY)
{
	if (!m_pdfView.GetSafeHwnd())
		return false;
	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	return m_layoutEngine.ScreenPointToPdfCoords(
		GetActiveDocument(), viewPt, pageNumber, viewRect.Width(),
		m_panOffset, m_dpi, pdfX, pdfY, &m_renderLock);
}

void CXiaoGongPDFDlg::InvalidateLinkCache()
{
	m_linkHitTester.Invalidate();
	ClearHoverLinkFeedback();
}

bool CXiaoGongPDFDlg::HitTestLink(CPoint viewPt, PdfLinkHit& outHit)
{
	outHit = PdfLinkHit{};
	if (!m_pdfView.GetSafeHwnd())
		return false;
	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	return m_linkHitTester.HitTest(
		GetActiveDocument(), m_layoutEngine, viewPt, viewRect.Width(),
		m_panOffset, m_dpi, m_renderLock, outHit);
}

void CXiaoGongPDFDlg::UpdateHoverLinkFeedback(CPoint viewPt)
{
	CString preview;
	PdfLinkHit hit;
	if (HitTestLink(viewPt, hit))
	{
		if (hit.kind == PdfLinkKind::Internal && hit.targetPage >= 0)
		{
			preview.Format(_T("链接：跳转到第 %d 页"), hit.targetPage + 1);
		}
		else if (hit.kind == PdfLinkKind::External && !hit.externalUri.IsEmpty())
		{
			CString displayUri = hit.externalUri;
			if (displayUri.GetLength() > 140)
				displayUri = displayUri.Left(137) + _T("...");
			CString lowerPrefix = hit.externalUri.Left(7);
			lowerPrefix.MakeLower();
			if (lowerPrefix == _T("mailto:"))
				preview.Format(_T("邮件链接：%s"), displayUri.GetString());
			else
				preview.Format(_T("外部链接：%s"), displayUri.GetString());
		}
	}
	else
	{
		int annotPage = -1;
		PageAnnotHitInfo annotHit;
		if (HitTestAnnotationAtViewPoint(viewPt, annotPage, annotHit))
		{
			if (!annotHit.contents.IsEmpty())
			{
				CString snippet = annotHit.contents;
				snippet.Replace(_T("\r\n"), _T(" "));
				snippet.Replace(_T("\n"), _T(" "));
				if (snippet.GetLength() > 100)
					snippet = snippet.Left(97) + _T("...");
				if (annotHit.type == PDF_ANNOT_FREE_TEXT)
				{
					preview.Format(_T("%s：%s（左键点击可直接编辑/移动/调色/调字号与字距）"),
						annotHit.typeLabel.GetString(), snippet.GetString());
				}
				else
				{
					preview.Format(_T("%s：%s（右键可编辑或删除）"),
						annotHit.typeLabel.GetString(), snippet.GetString());
				}
			}
			else
			{
				preview.Format(_T("%s（右键可删除）"), annotHit.typeLabel.GetString());
			}
		}
	}

	if (preview.IsEmpty())
	{
		ClearHoverLinkFeedback();
		return;
	}

	if (!m_hasHoverLinkStatus || m_lastHoverLinkPreview != preview)
	{
		m_hasHoverLinkStatus = true;
		m_lastHoverLinkPreview = preview;
		SetStatusBarMessage(preview);
	}
}

void CXiaoGongPDFDlg::ClearHoverLinkFeedback()
{
	if (!m_hasHoverLinkStatus)
		return;
	m_hasHoverLinkStatus = false;
	m_lastHoverLinkPreview.Empty();
	if (!m_areaCapture.IsActive() && m_statusBar.GetSafeHwnd())
		SetStatusBarMessage(nullptr);
}

void CXiaoGongPDFDlg::OnPdfViewMouseLeave()
{
	ClearHoverLinkFeedback();
	bool needRedraw = false;
	bool captureRedraw = false;
	bool annotRedraw = false;

	m_areaCapture.OnMouseLeave(captureRedraw);
	m_inlineAnnotCtrl.OnMouseLeave(annotRedraw);
	if (captureRedraw || annotRedraw)
		needRedraw = true;

	if (m_hoverSelectionAction != SEL_BAR_NONE)
	{
		m_hoverSelectionAction = SEL_BAR_NONE;
		needRedraw = true;
	}
	if (needRedraw)
		InvalidateSelection();
}

void CXiaoGongPDFDlg::OpenExternalLinkWithConfirm(const CString& externalUri)
{
	CString safeUri(externalUri);
	safeUri.Trim();
	if (safeUri.IsEmpty())
		return;

	for (int i = 0; i < safeUri.GetLength(); ++i)
	{
		const WCHAR ch = safeUri[i];
		if (ch < 0x20 || ch == 0x7F)
		{
			MessageBox(_T("检测到链接包含非法控制字符，已阻止打开。"),
				_T("安全提示"), MB_OK | MB_ICONWARNING);
			return;
		}
	}

	CString lowerUri(safeUri);
	lowerUri.MakeLower();
	const bool isHttp = (lowerUri.Left(7) == _T("http://"));
	const bool isHttps = (lowerUri.Left(8) == _T("https://"));
	const bool isMailto = (lowerUri.Left(7) == _T("mailto:"));

	CString displayUri = safeUri;
	if (displayUri.GetLength() > 500)
		displayUri = displayUri.Left(497) + _T("...");

	if (!isHttp && !isHttps && !isMailto)
	{
		CString blockMsg;
		blockMsg.Format(
			_T("出于安全考虑，小龚PDF阅读器仅允许打开 http / https / mailto 外部链接，已阻止以下协议地址：\n\n%s"),
			displayUri.GetString());
		MessageBox(blockMsg, _T("安全提示"), MB_OK | MB_ICONWARNING);
		return;
	}

	CString confirmMsg;
	confirmMsg.Format(
		_T("即将调用系统默认%s打开以下%s：\n\n%s\n\n小龚PDF阅读器自身保持零联网。请确认该目标地址安全可信，是否继续打开？"),
		isMailto ? _T("邮件客户端") : _T("浏览器"),
		isMailto ? _T("邮件地址") : _T("外部链接"),
		displayUri.GetString());

	if (MessageBox(confirmMsg, _T("打开外部链接确认"),
		MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
	{
		return;
	}

	HINSTANCE hResult = ::ShellExecute(GetSafeHwnd(), _T("open"),
		safeUri, nullptr, nullptr, SW_SHOWNORMAL);
	if (reinterpret_cast<INT_PTR>(hResult) <= 32)
	{
		MessageBox(_T("无法调用系统默认程序打开该链接。"),
			_T("提示"), MB_OK | MB_ICONWARNING);
	}
}

void CXiaoGongPDFDlg::OnMenuRegionCapture()
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		SetStatusBarMessage(_T("请先打开 PDF 文档后再使用区域截图"));
		return;
	}

	if (m_areaCapture.IsActive())
		CancelAreaCaptureMode(true);
	else
		StartAreaCaptureMode();
}

void CXiaoGongPDFDlg::StartAreaCaptureMode()
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return;

	FinishInlineTextAnnot(false);
	ClearSelection();
	ClearHoverLinkFeedback();
	m_areaCapture.Start();

	UpdateSnapshotButtonColors();
	SetStatusBarMessage(_T("区域截图模式：在页面上拖动鼠标框选区域（空格+左键可平移页面，右键或 Esc 取消）"));
	InvalidateSelection();

	if (m_pdfView.GetSafeHwnd())
	{
		SendMessage(WM_SETCURSOR,
			reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
			MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
	}
}

void CXiaoGongPDFDlg::CancelAreaCaptureMode(bool restoreStatusBar)
{
	const bool wasActive = m_areaCapture.Cancel();
	if (wasActive && ::GetCapture() == GetSafeHwnd() &&
		!m_isDragging && !m_isSelecting && !m_isWindowDragging)
	{
		::ReleaseCapture();
	}

	UpdateSnapshotButtonColors();
	if (restoreStatusBar && m_statusBar.GetSafeHwnd())
		UpdateStatusBar();
	if (wasActive)
	{
		InvalidateSelection();
		if (m_pdfView.GetSafeHwnd())
		{
			SendMessage(WM_SETCURSOR,
				reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
				MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
		}
	}
}

void CXiaoGongPDFDlg::ClearActiveCaptureRect()
{
	if (!m_areaCapture.ClearActiveRect())
		return;
	if (m_areaCapture.IsActive())
		SetStatusBarMessage(_T("区域截图模式：在页面上拖动鼠标框选区域（右键或 Esc 取消）"));
	InvalidateSelection();
}

void CXiaoGongPDFDlg::DrawAreaCaptureOverlay(CDC* pDC, const CRect& clientRect)
{
	m_areaCapture.DrawOverlay(
		pDC, clientRect, IsDarkReadingMode(m_readingMode),
		GetActiveDocument(), m_layoutEngine, m_panOffset, m_renderLock);
}

void CXiaoGongPDFDlg::CopyCapturedRegionToClipboard()
{
	if (!m_areaCapture.IsActive() || !m_areaCapture.HasCaptureRect() || !m_pdfView.GetSafeHwnd())
		return;

	CRect viewClient;
	m_pdfView.GetClientRect(&viewClient);

	CString statusMsg;
	CString errorMsg;
	bool fatalClipboardErr = false;
	if (!m_areaCapture.CopyToClipboard(
		GetSafeHwnd(), viewClient, GetActiveDocument(), m_layoutEngine,
		m_panOffset, m_renderLock, statusMsg, errorMsg, fatalClipboardErr))
	{
		MessageBox(errorMsg, fatalClipboardErr ? _T("错误") : _T("提示"),
			MB_OK | (fatalClipboardErr ? MB_ICONERROR : MB_ICONWARNING));
		return;
	}

	UpdateSnapshotButtonColors();
	InvalidateSelection();
	if (m_pdfView.GetSafeHwnd())
	{
		SendMessage(WM_SETCURSOR,
			reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
			MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
	}
	SetStatusBarMessage(statusMsg);
}

void CXiaoGongPDFDlg::SaveCapturedRegionAsPng()
{
	if (!m_areaCapture.IsActive() || !m_areaCapture.HasCaptureRect() || !m_pdfView.GetSafeHwnd())
		return;

	CRect viewClient;
	m_pdfView.GetClientRect(&viewClient);

	CString statusMsg;
	CString errorMsg;
	bool userCancelled = false;
	const bool saved = m_areaCapture.SaveAsPng(
		this, viewClient, GetActiveDocument(), m_layoutEngine,
		m_panOffset, m_renderLock,
		[this](const CString& defaultPath) -> CString
		{
			ScopedFileWatchSuspend suspendWatch(this);
			CFileDialog saveDlg(FALSE, _T("png"), defaultPath,
				OFN_HIDEREADONLY | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST,
				_T("PNG 高清无损图片 (*.png)|*.png||"), this);
			if (saveDlg.DoModal() != IDOK)
				return CString();
			return saveDlg.GetPathName();
		},
		statusMsg, errorMsg, userCancelled);

	if (!saved)
	{
		if (!userCancelled && !errorMsg.IsEmpty())
		{
			MessageBox(errorMsg, _T("保存失败"), MB_OK | MB_ICONERROR);
		}
		return;
	}

	UpdateSnapshotButtonColors();
	InvalidateSelection();
	if (m_pdfView.GetSafeHwnd())
	{
		SendMessage(WM_SETCURSOR,
			reinterpret_cast<WPARAM>(m_pdfView.GetSafeHwnd()),
			MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
	}
	SetStatusBarMessage(statusMsg);
}

bool CXiaoGongPDFDlg::RenderDocumentPageBuffer(int pageNumber, float targetScale,
	double maxPixels, ExportBitmapBuffer& outBuffer)
{
	outBuffer = ExportBitmapBuffer{};
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() ||
		pageNumber < 0 || pageNumber >= pDoc->GetTotalPages() || targetScale <= 0.0f)
	{
		return false;
	}

	fz_rect bounds = {};
	if (!TryGetPageBaseBounds(pageNumber, bounds))
		return false;

	const int rotation = pDoc->GetPageRotation(pageNumber);
	const float origW = bounds.x1 - bounds.x0;
	const float origH = bounds.y1 - bounds.y0;
	const float effW = max(1.0f, (rotation == 90 || rotation == 270) ? origH : origW);
	const float effH = max(1.0f, (rotation == 90 || rotation == 270) ? origW : origH);

	float scale = targetScale;
	const double estPixels = static_cast<double>(effW) * static_cast<double>(effH) * scale * scale;
	if (maxPixels > 0.0 && estPixels > maxPixels)
		scale *= static_cast<float>(std::sqrt(maxPixels / estPixels));

	const int width = ClampRenderDimension(effW * scale);
	const int height = ClampRenderDimension(effH * scale);
	const int stride = width * 4;

	try
	{
		outBuffer.bgra.assign(static_cast<size_t>(stride) * static_cast<size_t>(height), 0xFF);
	}
	catch (...)
	{
		return false;
	}
	outBuffer.width = width;
	outBuffer.height = height;
	outBuffer.stride = stride;

	BYTE* pSamples = outBuffer.bgra.data();
	bool rendered = false;
	fz_var(rendered);

	CSingleLock lock(&m_renderLock, TRUE);
	fz_context* ctx = pDoc->GetContext();
	fz_document* doc = pDoc->GetDocument();
	if (!ctx || !doc)
		return false;

	fz_page* pPage = nullptr;
	fz_pixmap* pPixmap = nullptr;
	fz_device* pDev = nullptr;
	fz_var(pPage);
	fz_var(pPixmap);
	fz_var(pDev);
	fz_try(ctx)
	{
		pPage = fz_load_page(ctx, doc, pageNumber);
		if (!pPage)
			fz_throw(ctx, FZ_ERROR_GENERIC, "Failed to load page for image export");
		pPixmap = fz_new_pixmap_with_data(ctx, fz_device_bgr(ctx),
			width, height, nullptr, 1, stride, pSamples);
		fz_clear_pixmap_with_value(ctx, pPixmap, 0xff);
		const fz_matrix ctm = BuildPageRenderMatrix(bounds, scale, rotation);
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
}

void CXiaoGongPDFDlg::CopyCurrentPageAsImage()
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return;
	CopySpecificPageAsImage(pDoc->GetCurrentPage());
}

void CXiaoGongPDFDlg::OnMenuExportImages()
{
	CPDFDocument* pActiveDoc = GetActiveDocument();
	if (!pActiveDoc || !pActiveDoc->IsOpen() || pActiveDoc->GetTotalPages() <= 0)
	{
		MessageBox(_T("请先打开 PDF 文档"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}

	CancelAreaCaptureMode(false);
	ScopedFileWatchSuspend suspendFileWatch(this);

	const int totalPages = pActiveDoc->GetTotalPages();
	const int curPage = max(0, min(pActiveDoc->GetCurrentPage(), totalPages - 1));
	const CString docPath = pActiveDoc->GetFilePath();

	CString summary;
	const bool exported = RunExportPagesToImages(
		this,
		totalPages,
		curPage,
		docPath,
		[this, pActiveDoc](int pageIndex, float& outWidthPt, float& outHeightPt) -> bool
		{
			if (pActiveDoc && pActiveDoc->GetPageBounds(pageIndex, outWidthPt, outHeightPt))
				return true;
			fz_rect bounds = {};
			if (!TryGetPageBaseBounds(pageIndex, bounds))
				return false;
			outWidthPt = bounds.x1 - bounds.x0;
			outHeightPt = bounds.y1 - bounds.y0;
			const int rot = GetPageRotation(pageIndex);
			if (rot == 90 || rot == 270)
				std::swap(outWidthPt, outHeightPt);
			return true;
		},
		[this](int pageIndex, float scale, double maxPixels, ExportBitmapBuffer& outBuffer) -> bool
		{
			return RenderDocumentPageBuffer(pageIndex, scale, maxPixels, outBuffer);
		},
		&summary);

	if (exported && !summary.IsEmpty())
		SetStatusBarMessage(summary);
}

void CXiaoGongPDFDlg::ClearSelection()
{
	if (m_selectionTextPage && m_selectionTextCtx)
	{
		CSingleLock lock(&m_renderLock, TRUE);
		fz_drop_stext_page(m_selectionTextCtx, m_selectionTextPage);
	}
	m_selectionTextPage = nullptr;
	m_selectionTextCtx = nullptr;
	m_selectionQuads.clear();
	m_selectedText.Empty();
	m_hasSelection = false;
	m_isSelecting = false;
	m_selPageNumber = -1;
	m_selStartView = CPoint(0, 0);
	m_selEndView = CPoint(0, 0);
	m_hoverSelectionAction = SEL_BAR_NONE;
	m_pressedSelectionAction = SEL_BAR_NONE;
	for (auto& rc : m_selectionActionRects)
		rc.SetRectEmpty();
}

void CXiaoGongPDFDlg::InvalidateSelection()
{
	if (m_pdfView.GetSafeHwnd())
		m_pdfView.Invalidate(FALSE);
}

bool CXiaoGongPDFDlg::GetSelectionPageTransform(int pageNumber, fz_rect& bounds,
	float& scale, int& offsetX, int& offsetY)
{
	if (!m_pdfView.GetSafeHwnd())
		return false;
	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	return m_layoutEngine.GetPageTransform(
		GetActiveDocument(), pageNumber, viewRect.Width(), m_panOffset, m_dpi,
		bounds, scale, offsetX, offsetY, &m_renderLock);
}

void CXiaoGongPDFDlg::UpdateSelectedText()
{
	m_selectionQuads.clear();
	m_selectedText.Empty();
	if (!m_selectionTextPage || !m_selectionTextCtx || m_selPageNumber < 0)
		return;

	float startX = 0.0f, startY = 0.0f, endX = 0.0f, endY = 0.0f;
	if (!ScreenPointToPdfCoords(m_selStartView, m_selPageNumber, startX, startY) ||
		!ScreenPointToPdfCoords(m_selEndView, m_selPageNumber, endX, endY))
	{
		return;
	}

	fz_context* ctx = m_selectionTextCtx;
	const fz_point start = { startX, startY };
	const fz_point end = { endX, endY };
	m_selectionQuads.resize(4096);
	int count = 0;
	char* utf8 = nullptr;
	bool succeeded = false;
	fz_var(count);
	fz_var(utf8);
	fz_var(succeeded);

	{
		CSingleLock lock(&m_renderLock, TRUE);
		fz_try(ctx)
		{
			count = fz_highlight_selection(ctx, m_selectionTextPage,
				start, end, m_selectionQuads.data(), static_cast<int>(m_selectionQuads.size()));
			if (!m_isSelecting && count > 0)
				utf8 = fz_copy_selection(ctx, m_selectionTextPage, start, end, 1);
			succeeded = true;
		}
		fz_catch(ctx)
		{
			if (utf8)
			{
				fz_free(ctx, utf8);
				utf8 = nullptr;
			}
			succeeded = false;
		}
	}

	if (!succeeded)
	{
		m_selectionQuads.clear();
		m_selectedText.Empty();
		return;
	}

	m_selectionQuads.resize(max(0, min(count, static_cast<int>(m_selectionQuads.size()))));
	if (utf8)
	{
		m_selectedText = CA2W(utf8, CP_UTF8);
		CSingleLock lock(&m_renderLock, TRUE);
		fz_free(ctx, utf8);
	}
}

void CXiaoGongPDFDlg::UpdateSelectionHighlight(CDC* pDC, int pageNumber)
{
	if ((!m_hasSelection && !m_isSelecting) || pageNumber != m_selPageNumber ||
		m_selectionQuads.empty())
	{
		return;
	}

	fz_rect bounds;
	float scale = 0.0f;
	int offsetX = 0, offsetY = 0;
	if (!GetSelectionPageTransform(pageNumber, bounds, scale, offsetX, offsetY))
		return;

	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	CDC colorDC;
	CBitmap colorBitmap;
	if (!colorDC.CreateCompatibleDC(pDC) || !colorBitmap.CreateCompatibleBitmap(pDC, 1, 1))
		return;
	CBitmap* oldBitmap = colorDC.SelectObject(&colorBitmap);
	colorDC.FillSolidRect(0, 0, 1, 1, RGB(51, 153, 255));
	BLENDFUNCTION blend = { AC_SRC_OVER, 0, 110, 0 };

	const int rotation = GetPageRotation(pageNumber);
	for (const fz_quad& quad : m_selectionQuads)
	{
		CRect rect = TransformQuadToBitmapRect(quad, bounds, rotation, scale);
		rect.OffsetRect(offsetX, offsetY);
		CRect clipped;
		if (clipped.IntersectRect(&rect, &viewRect) && !clipped.IsRectEmpty())
		{
			pDC->AlphaBlend(clipped.left, clipped.top, clipped.Width(), clipped.Height(),
				&colorDC, 0, 0, 1, 1, blend);
		}
	}
	colorDC.SelectObject(oldBitmap);
}

CString CXiaoGongPDFDlg::ExtractSelectedText()
{
	return m_hasSelection ? m_selectedText : CString();
}

bool CXiaoGongPDFDlg::CopyTextToClipboard(const CString& text)
{
	if (text.IsEmpty())
		return false;

	if (!::OpenClipboard(GetSafeHwnd()))
		return false;
	::EmptyClipboard();

	bool copied = false;
	const size_t byteSize = static_cast<size_t>(text.GetLength() + 1) * sizeof(WCHAR);
	HGLOBAL hGlobal = ::GlobalAlloc(GMEM_MOVEABLE, byteSize);
	if (hGlobal)
	{
		void* pData = ::GlobalLock(hGlobal);
		if (pData)
		{
			memcpy(pData, static_cast<LPCTSTR>(text), byteSize);
			::GlobalUnlock(hGlobal);
			if (::SetClipboardData(CF_UNICODETEXT, hGlobal))
			{
				hGlobal = nullptr;
				copied = true;
			}
		}
		if (hGlobal)
			::GlobalFree(hGlobal);
	}
	::CloseClipboard();
	return copied;
}

void CXiaoGongPDFDlg::CopySelectionToClipboard()
{
	CopyTextToClipboard(ExtractSelectedText());
}

// ============================================================================
// PDF 后台加载线程与消息回调实现
// ============================================================================

UINT CXiaoGongPDFDlg::PDFLoadThreadProc(LPVOID pParam)
{
	PDFLoadParams* pParams = static_cast<PDFLoadParams*>(pParam);
	if (!pParams)
		return 1;

	if (!pParams->cancelled.load())
	{
		pParams->openResult = pParams->pDoc->OpenDocument(
			pParams->utf8Path.data(),
			pParams->utf8Password.empty() ? nullptr : pParams->utf8Password.data(),
			&pParams->cancelled);
	}
	pParams->success = (pParams->openResult == PDFOpenResult::Success);
	if (!pParams->success)
		pParams->errorMsg = _T("无法打开PDF文件");

	if (pParams->notifyWnd)
		::PostMessage(pParams->notifyWnd, WM_PDF_LOAD_COMPLETE, 0, reinterpret_cast<LPARAM>(pParams));

	return 0;
}

LRESULT CXiaoGongPDFDlg::OnPDFLoadCancelled(WPARAM wParam, LPARAM)
{
	for (PDFLoadParams* pParams : m_pendingLoads)
	{
		if (pParams->pProgressDlg &&
			pParams->pProgressDlg->GetSafeHwnd() == reinterpret_cast<HWND>(wParam))
		{
			pParams->cancelled.store(true);
			break;
		}
	}
	return 0;
}

LRESULT CXiaoGongPDFDlg::OnPDFLoadComplete(WPARAM, LPARAM lParam)
{
	PDFLoadParams* pParams = reinterpret_cast<PDFLoadParams*>(lParam);
	if (!pParams || std::find(m_pendingLoads.begin(), m_pendingLoads.end(), pParams) == m_pendingLoads.end())
		return 0;

	if (m_closePending)
	{
		CleanupPendingLoad(pParams);
		FinishPendingClose();
		return 0;
	}
	if (pParams->pProgressDlg && static_cast<CProgressDlg*>(pParams->pProgressDlg)->IsCancelled())
		pParams->cancelled.store(true);
	if (pParams->cancelled.load())
	{
		CleanupPendingLoad(pParams);
		UpdateStatusBar();
		OpenNextRestoredTab();
		return 0;
	}

	if (!pParams->success)
	{
		if (pParams->openResult == PDFOpenResult::PasswordRequired ||
			pParams->openResult == PDFOpenResult::InvalidPassword)
		{
			const bool invalidPassword = (pParams->openResult == PDFOpenResult::InvalidPassword);
			ReleaseLoadThread(pParams);
			CloseProgressDialog(pParams);
			if (!pParams->utf8Password.empty())
			{
				SecureZeroMemory(pParams->utf8Password.data(), pParams->utf8Password.size());
				pParams->utf8Password.clear();
			}

			const CString fileName = pParams->filePath.Mid(
				max(pParams->filePath.ReverseFind(_T('\\')),
					pParams->filePath.ReverseFind(_T('/'))) + 1);
			CPasswordDialog passwordDlg(fileName, invalidPassword, this);
			if (passwordDlg.DoModal() != IDOK)
			{
				CleanupPendingLoad(pParams);
				UpdateStatusBar();
				OpenNextRestoredTab();
				return 0;
			}
			if (m_closePending)
			{
				CleanupPendingLoad(pParams);
				FinishPendingClose();
				return 0;
			}

			const CString& password = passwordDlg.GetPassword();
			const int length = WideCharToMultiByte(CP_UTF8, 0, password, -1,
				nullptr, 0, nullptr, nullptr);
			if (length <= 0)
			{
				CleanupPendingLoad(pParams);
				MessageBox(_T("无法读取密码"), _T("错误"), MB_OK | MB_ICONERROR);
				OpenNextRestoredTab();
				return 0;
			}
			pParams->utf8Password.resize(static_cast<size_t>(length));
			if (!WideCharToMultiByte(CP_UTF8, 0, password, -1,
				pParams->utf8Password.data(), length, nullptr, nullptr))
			{
				CleanupPendingLoad(pParams);
				MessageBox(_T("无法读取密码"), _T("错误"), MB_OK | MB_ICONERROR);
				OpenNextRestoredTab();
				return 0;
			}

			CProgressDlg* pProgressDlg = new CProgressDlg(this);
			if (!pProgressDlg->Create(IDD_PROGRESS_DIALOG, this))
			{
				delete pProgressDlg;
				CleanupPendingLoad(pParams);
				MessageBox(_T("无法创建加载窗口"), _T("错误"), MB_OK | MB_ICONERROR);
				OpenNextRestoredTab();
				return 0;
			}
			pParams->pProgressDlg = pProgressDlg;
			pProgressDlg->ShowWindow(SW_SHOW);
			pProgressDlg->UpdateWindow();
			pParams->openResult = PDFOpenResult::Failed;
			pParams->success = false;
			pParams->pThread = AfxBeginThread(PDFLoadThreadProc, pParams,
				THREAD_PRIORITY_NORMAL, 0, CREATE_SUSPENDED);
			if (!pParams->pThread)
			{
				CleanupPendingLoad(pParams);
				MessageBox(_T("无法启动加载线程"), _T("错误"), MB_OK | MB_ICONERROR);
				OpenNextRestoredTab();
				return 0;
			}
			pParams->pThread->m_bAutoDelete = FALSE;
			pParams->pThread->ResumeThread();
			return 0;
		}

		const CString errMsg = pParams->errorMsg;
		CleanupPendingLoad(pParams);

		MessageBox(errMsg, _T("错误"), MB_OK | MB_ICONERROR);
		UpdateStatusBar();
		OpenNextRestoredTab();
		return 0;
	}

	RestoreReadingPosition(pParams->pDoc);

	int newIndex = static_cast<int>(m_documents.size());
	if (pParams->restoringSession)
	{
		auto requested = std::find_if(m_sessionRestorePaths.begin(), m_sessionRestorePaths.end(),
			[pParams](const CString& path)
			{
				return FullPathForComparison(path).CompareNoCase(pParams->filePath) == 0;
			});
		for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
		{
			auto existing = std::find_if(m_sessionRestorePaths.begin(), m_sessionRestorePaths.end(),
				[this, i](const CString& path)
				{
					return FullPathForComparison(path).CompareNoCase(m_documents[i]->GetFilePath()) == 0;
				});
			if (existing > requested)
			{
				newIndex = i;
				break;
			}
		}
	}
	m_documents.insert(m_documents.begin() + newIndex, pParams->pDoc);
	if (m_activeDocIndex >= newIndex)
		++m_activeDocIndex;

	if (m_tabCtrl.GetSafeHwnd())
	{
		if (newIndex == 0 && m_documents.size() == 1)
			m_tabCtrl.ShowWindow(SW_SHOW);

		TCITEM tci = { 0 };
		tci.mask = TCIF_TEXT | TCIF_PARAM;
		tci.lParam = reinterpret_cast<LPARAM>(pParams->pDoc);
		CString tabTitle = pParams->pDoc->GetFileName();

		const int dotPos = tabTitle.ReverseFind(_T('.'));
		if (dotPos != -1)
		{
			CString ext = tabTitle.Mid(dotPos);
			ext.MakeLower();
			if (ext == _T(".pdf"))
				tabTitle = tabTitle.Left(dotPos);
		}

		tci.pszText = const_cast<LPTSTR>(static_cast<LPCTSTR>(tabTitle));
		m_tabCtrl.InsertItem(newIndex, &tci);
		UpdateTabWidth();
		if (!pParams->restoringSession || m_activeDocIndex < 0)
			m_tabCtrl.SetCurSel(newIndex);
		else
			m_tabCtrl.SetCurSel(m_activeDocIndex);

		m_tabCtrl.RedrawWindow(NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ERASE | RDW_ALLCHILDREN);
	}

	if (!pParams->restoringSession || m_activeDocIndex < 0)
	{
		SwitchToDocument(newIndex);
	}
	else
	{
		// 会话恢复期间插入的非当前活动标签页立即保持极低内存状态（仅保留页面尺寸缓存）
		pParams->pDoc->TrimInactiveCaches(true);
	}

	UpdateStatusBar();
	AddRecentFile(pParams->filePath);

	m_fileWatcher.AddWatch(pParams->filePath, GetSafeHwnd());
	if (!m_fileWatcher.IsRunning())
		m_fileWatcher.Start();

	Invalidate(FALSE);
	UpdateWindow();

	pParams->pDoc = nullptr;
	ReleaseLoadThread(pParams);
	CloseProgressDialog(pParams);
	auto pendingIt = std::find(m_pendingLoads.begin(), m_pendingLoads.end(), pParams);
	if (pendingIt != m_pendingLoads.end())
		m_pendingLoads.erase(pendingIt);
	delete pParams;
	OpenNextRestoredTab();

	return 0;
}

// ============================================================================
// 外部文件修改监听与热重载实现
// ============================================================================

void CXiaoGongPDFDlg::FlushDeferredFileChanges()
{
	if (m_deferredFileChanges.empty() || m_closePending || !GetSafeHwnd())
	{
		m_deferredFileChanges.clear();
		return;
	}

	std::vector<CString> pending = std::move(m_deferredFileChanges);
	m_deferredFileChanges.clear();
	for (const CString& path : pending)
	{
		CString* pPath = new CString(path);
		if (!PostMessage(WM_FILE_CHANGED, 0, reinterpret_cast<LPARAM>(pPath)))
			delete pPath;
	}
}

LRESULT CXiaoGongPDFDlg::OnFileChanged(WPARAM, LPARAM lParam)
{
	CString* pPath = reinterpret_cast<CString*>(lParam);
	if (!pPath)
		return 0;

	const CString changedPath = FullPathForComparison(*pPath);
	delete pPath;

	if (m_closePending)
		return 0;

	if (m_fileWatchSuspendCount > 0)
	{
		bool alreadyQueued = false;
		for (const CString& queued : m_deferredFileChanges)
		{
			if (queued.CompareNoCase(changedPath) == 0)
			{
				alreadyQueued = true;
				break;
			}
		}
		if (!alreadyQueued)
			m_deferredFileChanges.push_back(changedPath);
		return 0;
	}

	for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
	{
		CPDFDocument* pDoc = m_documents[i];
		if (!pDoc || pDoc->GetFilePath().IsEmpty())
			continue;

		if (FullPathForComparison(pDoc->GetFilePath()).CompareNoCase(changedPath) == 0 &&
			pDoc->IsFileModified())
		{
			pDoc->UpdateLastWriteTime();

			CString msg;
			msg.Format(_T("文件 \"%s\" 已被外部程序修改，是否重新加载？"),
				pDoc->GetFileName().GetString());
			const int ret = MessageBox(msg, _T("文件已修改"), MB_YESNO | MB_ICONQUESTION);
			if (ret == IDYES)
			{
				if (std::find(m_documents.begin(), m_documents.end(), pDoc) != m_documents.end())
					ReloadDocument(pDoc);
			}
			break;
		}
	}
	return 0;
}

void CXiaoGongPDFDlg::ReloadDocument(CPDFDocument* pDoc)
{
	if (!pDoc || pDoc->GetFilePath().IsEmpty())
		return;

	int docIndex = -1;
	for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
	{
		if (m_documents[i] == pDoc)
		{
			docIndex = i;
			break;
		}
	}
	if (docIndex < 0)
		return;

	const bool isActive = (docIndex == m_activeDocIndex);

	if (isActive || (m_pSearchParams && m_pSearchParams->pDoc == pDoc))
		StopSearch();

	if (isActive)
	{
		FinishInlineTextAnnot(true);
		pDoc->SetPanOffset(CPoint(pDoc->GetHorizontalScrollPosition(), 0));
		pDoc->SaveCurrentPageZoomState();
		ClearSelection();
		CancelAreaCaptureMode(false);
		InvalidateLinkCache();
		m_pdfView.SetDisplayBitmap(NULL);
		SafeDeleteBitmap(m_hContinuousViewBitmap);
		CleanupBitmap();
		m_layoutEngine.Clear();
	}

	int savedPage = pDoc->GetCurrentPage();
	const ZoomMode savedZoomMode = pDoc->GetZoomMode();
	const float savedCustomZoom = pDoc->GetCustomZoom();
	const float savedUniformScale = pDoc->GetUniformScale();
	const int savedScroll = pDoc->GetScrollPosition();
	const int savedScrollH = pDoc->GetHorizontalScrollPosition();
	const CPoint savedPan = pDoc->GetPanOffset();
	const PageLayoutMode savedLayoutMode = pDoc->GetLayoutMode();
	const std::map<int, int> savedRotations = pDoc->GetPageRotations();

	const CString filePath = pDoc->GetFilePath();
	std::vector<char> password = pDoc->GetPassword();
	const char* pwd = password.empty() ? nullptr : password.data();

	const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, filePath, -1, NULL, 0, NULL, NULL);
	std::vector<char> utf8Path(static_cast<size_t>(max(1, utf8Len)), 0);
	WideCharToMultiByte(CP_UTF8, 0, filePath, -1, utf8Path.data(), utf8Len, NULL, NULL);

	pDoc->CloseDocument();
	const PDFOpenResult result = pDoc->OpenDocument(utf8Path.data(), pwd);
	if (!password.empty())
		SecureZeroMemory(password.data(), password.size());

	if (result != PDFOpenResult::Success)
	{
#ifdef _DEBUG
		TRACE(_T("ReloadDocument: 重新打开文档失败\n"));
#endif
		CloseDocument(docIndex, false);
		MessageBox(_T("重新加载PDF文件失败，文件可能已被占用、加密更改或损坏。"),
			_T("重新加载失败"), MB_OK | MB_ICONERROR);
		return;
	}

	const int totalPages = pDoc->GetTotalPages();
	savedPage = max(0, min(savedPage, max(0, totalPages - 1)));

	pDoc->SetCurrentPage(savedPage);
	pDoc->RestoreReadingZoom(savedZoomMode, savedCustomZoom, savedUniformScale);
	pDoc->SetScrollPosition(savedScroll);
	pDoc->SetHorizontalScrollPosition(savedScrollH);
	pDoc->SetPanOffset(savedPan);
	pDoc->SetLayoutMode(savedLayoutMode);
	pDoc->ClearSearchState();

	for (const auto& pair : savedRotations)
	{
		if (pair.first >= 0 && pair.first < totalPages)
			pDoc->SetPageRotation(pair.first, pair.second);
	}

	if (isActive)
	{
		UpdateDocumentDirtyTitle();
		ClearSearchResults();
		if (pDoc->GetUniformScale() > 0.0f)
		{
			CalculatePagePositions(
				savedZoomMode == ZOOM_FIT_WIDTH || savedZoomMode == ZOOM_FIT_PAGE);
		}
		else
		{
			CalculatePagePositions(true);
		}
		UpdateScrollBar();
		RenderVisiblePages();

		m_sidebarSyncedDoc = nullptr;
		SyncSidebarForActiveDocument();
		UpdatePageControls();
		UpdateZoomStatus();
		UpdateStatusBar();
	}
	else
	{
		pDoc->TrimInactiveCaches(true);
	}
}

// ============================================================================
// 文档属性、页面排版、PDF 批注（内联控制器委托）与原文件保存实现
// ============================================================================

void CXiaoGongPDFDlg::OnMenuDocProperties()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		MessageBox(_T("请先打开 PDF 文档"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}

	ScopedFileWatchSuspend suspendWatch(this);
	const int curPage = max(0, min(pDoc->GetCurrentPage(), pDoc->GetTotalPages() - 1));
	CPDFPropertiesDialog dlg(pDoc, curPage, &m_renderLock, this);
	dlg.DoModal();
}

void CXiaoGongPDFDlg::OnMenuPageLayout(UINT nID)
{
	if (nID < ID_MENU_LAYOUT_SINGLE || nID > ID_MENU_LAYOUT_TWO_PAGE)
		return;
	ApplyPageLayoutMode(static_cast<PageLayoutMode>(nID - ID_MENU_LAYOUT_SINGLE));
}

void CXiaoGongPDFDlg::OnBtnPageLayout()
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return;

	const PageLayoutMode nextMode = (pDoc->GetLayoutMode() == LAYOUT_TWO_PAGE_SPREAD) ?
		LAYOUT_SINGLE_CONTINUOUS : LAYOUT_TWO_PAGE_SPREAD;
	ApplyPageLayoutMode(nextMode);
}

void CXiaoGongPDFDlg::OnBtnAnnotate()
{
	CMenu menu;
	if (!menu.CreatePopupMenu())
		return;

	const CPDFDocument* pDoc = GetActiveDocument();
	const bool hasDoc = (pDoc != nullptr && pDoc->IsOpen() && pDoc->GetTotalPages() > 0);
	const UINT docFlag = hasDoc ? 0 : MF_GRAYED;
	const UINT selFlag = (hasDoc && m_hasSelection && !m_selectionQuads.empty()) ? 0 : MF_GRAYED;
	menu.AppendMenu(MF_STRING | selFlag, ID_MENU_ANNOT_HIGHLIGHT, _T("高亮选中文本\tCtrl+H"));
	menu.AppendMenu(MF_STRING | selFlag, ID_MENU_ANNOT_UNDERLINE, _T("下划线选中文本\tCtrl+U"));
	menu.AppendMenu(MF_STRING | selFlag, ID_MENU_ANNOT_STRIKEOUT, _T("删除线选中文本"));
	menu.AppendMenu(MF_SEPARATOR);
	menu.AppendMenu(MF_STRING | docFlag, ID_MENU_ANNOT_TEXT_NOTE, _T("添加文字批注\tCtrl+T"));
	menu.AppendMenu(MF_SEPARATOR);
	menu.AppendMenu(MF_STRING | docFlag, ID_MENU_SAVE_PDF, _T("保存批注与旋转回原 PDF\tCtrl+S"));
	menu.AppendMenu(MF_STRING | docFlag, ID_MENU_SAVE_PDF_AS, _T("另存为新 PDF..."));
	menu.AppendMenu(MF_STRING | docFlag, ID_MENU_SAVE_SELECTED_PDF, _T("选择页面保存为新 PDF..."));

	CRect btnRect;
	m_btnAnnotate.GetWindowRect(&btnRect);
	const UINT cmd = static_cast<UINT>(menu.TrackPopupMenu(
		TPM_RETURNCMD | TPM_NONOTIFY | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
		btnRect.left, btnRect.bottom, this));
	if (cmd != 0)
		PostMessage(WM_COMMAND, MAKEWPARAM(cmd, 0));
}

void CXiaoGongPDFDlg::ApplySelectionMarkupAnnotation(
	enum pdf_annot_type annotType, COLORREF color, LPCTSTR actionName)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		SetStatusBarMessage(_T("请先打开 PDF 文档"));
		return;
	}
	if (!m_hasSelection || m_selectionQuads.empty() ||
		m_selPageNumber < 0 || m_selPageNumber >= pDoc->GetTotalPages())
	{
		CString msg;
		msg.Format(_T("请先在页面上用鼠标拖动选中文本，再执行“%s”"), actionName);
		SetStatusBarMessage(msg);
		return;
	}

	const int pageNumber = m_selPageNumber;
	const std::vector<fz_quad> quads = m_selectionQuads;
	bool ok = false;
	{
		CSingleLock lock(&m_renderLock, TRUE);
		ok = AddQuadMarkupAnnotation(pDoc, pageNumber, annotType, quads, color);
	}
	if (!ok)
	{
		MessageBox(_T("无法在当前文档中写入批注，请确认该文件为可编辑的 PDF 格式。"),
			_T("批注失败"), MB_OK | MB_ICONWARNING);
		return;
	}

	ClearSelection();
	UpdateDocumentDirtyTitle();
	m_thumbnailListWnd.NotifyPageInvalidated(pageNumber);
	RenderVisiblePages();
	RefreshAnnotationsSidebar();

	CString tip;
	tip.Format(_T("已添加%s批注（按 Ctrl+S 保存写回原 PDF，右键点击批注可删除）"), actionName);
	SetStatusBarMessage(tip);
}

void CXiaoGongPDFDlg::OnMenuAnnotHighlight()
{
	ApplySelectionMarkupAnnotation(PDF_ANNOT_HIGHLIGHT, RGB(255, 226, 64), _T("高亮"));
}

void CXiaoGongPDFDlg::OnMenuAnnotUnderline()
{
	ApplySelectionMarkupAnnotation(PDF_ANNOT_UNDERLINE, RGB(26, 115, 232), _T("下划线"));
}

void CXiaoGongPDFDlg::OnMenuAnnotStrikeout()
{
	ApplySelectionMarkupAnnotation(PDF_ANNOT_STRIKE_OUT, RGB(220, 45, 45), _T("删除线"));
}

void CXiaoGongPDFDlg::PromptAddTextNoteAt(int pageNumber, float fitzX, float fitzY,
	const CString& defaultText, bool fromToolbarMenu)
{
	StartInlineTextAnnotAt(pageNumber, fitzX, fitzY, defaultText, fromToolbarMenu);
}

void CXiaoGongPDFDlg::OnMenuAnnotTextNote()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		MessageBox(_T("请先打开 PDF 文档"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}

	const int totalPages = pDoc->GetTotalPages();
	if (m_hasSelection && !m_selectionQuads.empty() &&
		m_selPageNumber >= 0 && m_selPageNumber < totalPages)
	{
		const fz_quad& q = m_selectionQuads.front();
		const int selPage = m_selPageNumber;
		ClearSelection();
		PromptAddTextNoteAt(selPage, q.ul.x, max(4.0f, q.ul.y - 22.0f), CString(), false);
		return;
	}

	int targetPage = max(0, min(pDoc->GetCurrentPage(), totalPages - 1));
	CRect viewRect;
	m_pdfView.GetClientRect(&viewRect);
	const int minInset = DpiScalePx(80);
	CPoint defaultViewPt(max(minInset, viewRect.Width() * 2 / 5), max(minInset, viewRect.Height() / 3));
	const int pageAtPt = GetPageAtViewPoint(defaultViewPt, true);
	if (pageAtPt >= 0 && pageAtPt < totalPages)
		targetPage = pageAtPt;

	float fitzX = 72.0f;
	float fitzY = 72.0f;
	if (!ScreenPointToPdfCoords(defaultViewPt, targetPage, fitzX, fitzY))
	{
		fz_rect bounds = {};
		if (TryGetPageBaseBounds(targetPage, bounds))
		{
			fitzX = bounds.x0 + (bounds.x1 - bounds.x0) * 0.25f;
			fitzY = bounds.y0 + (bounds.y1 - bounds.y0) * 0.22f;
		}
	}
	PromptAddTextNoteAt(targetPage, fitzX, fitzY, CString(), true);
}

void CXiaoGongPDFDlg::OnEnChangeInlineAnnotEdit()
{
	m_inlineAnnotCtrl.OnEditChanged();
}

void CXiaoGongPDFDlg::StartInlineTextAnnotAt(int pageNumber, float fitzX, float fitzY,
	const CString& initialText, bool fromToolbarMenu)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pageNumber < 0 || pageNumber >= pDoc->GetTotalPages())
		return;

	CancelAreaCaptureMode(false);
	ClearSelection();
	m_inlineAnnotCtrl.StartAt(pageNumber, fitzX, fitzY, initialText, fromToolbarMenu, m_layoutEngine);
}

void CXiaoGongPDFDlg::StartInlineTextAnnotFromExisting(int pageNumber, const PageAnnotHitInfo& hitInfo)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pageNumber < 0 || pageNumber >= pDoc->GetTotalPages())
		return;

	CancelAreaCaptureMode(false);
	ClearSelection();
	m_inlineAnnotCtrl.StartFromExisting(pageNumber, hitInfo);
}

void CXiaoGongPDFDlg::FinishInlineTextAnnot(bool discard)
{
	m_inlineAnnotCtrl.Finish(discard);
}

void CXiaoGongPDFDlg::DeleteActiveInlineTextAnnot()
{
	m_inlineAnnotCtrl.DeleteActive();
}

void CXiaoGongPDFDlg::DrawInlineTextAnnotOverlay(CDC* pDC, const CRect& clientRect)
{
	m_inlineAnnotCtrl.DrawOverlay(
		pDC, clientRect, IsDarkReadingMode(m_readingMode), m_panOffset, m_layoutEngine);
}

bool CXiaoGongPDFDlg::HitTestAnnotationAtViewPoint(
	CPoint viewPt, int& outPageNumber, PageAnnotHitInfo& outHit)
{
	outPageNumber = -1;
	outHit = PageAnnotHitInfo{};
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
		return false;

	const int pageNumber = GetPageAtViewPoint(viewPt, false);
	if (pageNumber < 0 || pageNumber >= pDoc->GetTotalPages())
		return false;

	float fitzX = 0.0f;
	float fitzY = 0.0f;
	if (!ScreenPointToPdfCoords(viewPt, pageNumber, fitzX, fitzY))
		return false;

	CSingleLock lock(&m_renderLock, TRUE);
	if (HitTestPageAnnotation(pDoc, pageNumber, fitzX, fitzY, outHit))
	{
		outPageNumber = pageNumber;
		return true;
	}
	return false;
}

int CXiaoGongPDFDlg::HitTestSelectionActionBar(CPoint viewPt) const
{
	if (!IsSelectionActionBarVisible())
		return SEL_BAR_NONE;
	for (int i = 0; i < SEL_BAR_COUNT; ++i)
	{
		if (!m_selectionActionRects[i].IsRectEmpty() && m_selectionActionRects[i].PtInRect(viewPt))
			return i;
	}
	return SEL_BAR_NONE;
}

void CXiaoGongPDFDlg::DrawSelectionActionBar(CDC* pDC, const CRect& clientRect)
{
	for (auto& rc : m_selectionActionRects)
		rc.SetRectEmpty();

	if (!pDC || !IsSelectionActionBarVisible() || clientRect.IsRectEmpty())
		return;

	fz_rect bounds = {};
	float scale = 0.0f;
	int offsetX = 0;
	int offsetY = 0;
	if (!GetSelectionPageTransform(m_selPageNumber, bounds, scale, offsetX, offsetY))
		return;

	const int rotation = GetPageRotation(m_selPageNumber);
	CRect unionRect(0, 0, 0, 0);
	bool hasAny = false;
	for (const fz_quad& quad : m_selectionQuads)
	{
		CRect qr = TransformQuadToBitmapRect(quad, bounds, rotation, scale);
		qr.OffsetRect(offsetX, offsetY);
		if (!qr.IsRectEmpty())
		{
			if (!hasAny)
			{
				unionRect = qr;
				hasAny = true;
			}
			else
			{
				unionRect.UnionRect(&unionRect, &qr);
			}
		}
	}
	CRect visibleCheck;
	if (!hasAny || !visibleCheck.IntersectRect(&unionRect, &clientRect))
		return;

	if (!m_selectionBarFont.GetSafeHandle())
	{
		m_selectionBarFont.CreateFont(-DpiScalePx(13), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, 0,
			DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("微软雅黑"));
	}

	Gdiplus::Graphics graphics(pDC->GetSafeHdc());
	graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

	auto drawPill = [&](const CRect& rc, float radius, Gdiplus::Color fill,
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
			Gdiplus::Pen p(border, max(1.0f, ::DpiScaleF(1.0f, m_dpi)));
			graphics.DrawPath(&p, &path);
		}
	};

	const int barH = DpiScalePx(34);
	const int pad = DpiScalePx(4);
	const int btnGap = DpiScalePx(4);
	const int btnWidths[SEL_BAR_COUNT] = {
		DpiScalePx(54),
		DpiScalePx(58),
		DpiScalePx(66),
		DpiScalePx(54)
	};
	int barW = pad * 2 + btnGap * (SEL_BAR_COUNT - 1);
	for (int w : btnWidths)
		barW += w;

	const int edgeMargin = DpiScalePx(8);
	const int vertMargin = DpiScalePx(6);
	int barX = (unionRect.left + unionRect.right - barW) / 2;
	barX = max(clientRect.left + edgeMargin, min(barX, clientRect.right - barW - edgeMargin));
	int barY = unionRect.bottom + edgeMargin;
	if (barY + barH + vertMargin > clientRect.bottom)
	{
		barY = (unionRect.top >= barH + DpiScalePx(12)) ?
			(unionRect.top - barH - edgeMargin) :
			(clientRect.bottom - barH - edgeMargin);
	}
	barY = max(clientRect.top + vertMargin, min(barY, clientRect.bottom - barH - vertMargin));

	CRect barRect(barX, barY, barX + barW, barY + barH);
	const bool dark = IsDarkReadingMode(m_readingMode);
	drawPill(barRect, ::DpiScaleF(8.0f, m_dpi),
		dark ? Gdiplus::Color(246, 40, 44, 50) : Gdiplus::Color(250, 255, 255, 255),
		dark ? Gdiplus::Color(255, 72, 79, 88) : Gdiplus::Color(255, 206, 218, 235),
		true);

	pDC->SetBkMode(TRANSPARENT);
	CFont* pOldFont = pDC->SelectObject(&m_selectionBarFont);

	const LPCTSTR labels[SEL_BAR_COUNT] = { _T("复制"), _T("高亮"), _T("下划线"), _T("批注") };
	const float btnRadius = ::DpiScaleF(5.0f, m_dpi);
	int curX = barX + pad;
	for (int i = 0; i < SEL_BAR_COUNT; ++i)
	{
		m_selectionActionRects[i].SetRect(curX, barY + pad, curX + btnWidths[i], barY + barH - pad);
		curX += btnWidths[i] + btnGap;

		const bool hovered = (m_hoverSelectionAction == i);
		const bool pressed = (m_pressedSelectionAction == i);
		if (hovered || pressed)
		{
			const Gdiplus::Color fill = dark ?
				(pressed ? Gdiplus::Color(255, 68, 75, 85) : Gdiplus::Color(255, 56, 62, 70)) :
				(pressed ? Gdiplus::Color(255, 216, 230, 248) : Gdiplus::Color(255, 234, 242, 253));
			drawPill(m_selectionActionRects[i], btnRadius, fill, fill, false);
		}
		if (i == SEL_BAR_HIGHLIGHT)
		{
			CRect accent = m_selectionActionRects[i];
			const int insetX = DpiScalePx(12);
			const int barThick = max(2, DpiScalePx(3));
			Gdiplus::SolidBrush hlBrush(Gdiplus::Color(210, 250, 204, 21));
			graphics.FillRectangle(&hlBrush, accent.left + insetX, accent.bottom - barThick - 1,
				max(DpiScalePx(8), accent.Width() - insetX * 2), barThick);
		}
		else if (i == SEL_BAR_UNDERLINE)
		{
			CRect accent = m_selectionActionRects[i];
			const int insetX = DpiScalePx(10);
			const int barThick = max(2, DpiScalePx(2));
			Gdiplus::SolidBrush ulBrush(Gdiplus::Color(220, 29, 124, 243));
			graphics.FillRectangle(&ulBrush, accent.left + insetX, accent.bottom - barThick - 1,
				max(DpiScalePx(8), accent.Width() - insetX * 2), barThick);
		}
		pDC->SetTextColor(dark ? RGB(228, 233, 238) : RGB(36, 44, 54));
		pDC->DrawText(labels[i], &m_selectionActionRects[i], DT_CENTER | DT_VCENTER | DT_SINGLELINE);
	}

	pDC->SelectObject(pOldFont);
}

void CXiaoGongPDFDlg::OnMenuSavePdf()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		SetStatusBarMessage(_T("请先打开 PDF 文档"));
		return;
	}
	SaveDocumentEdits(pDoc, false);
}

void CXiaoGongPDFDlg::OnMenuSavePdfAs()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		MessageBox(_T("请先打开 PDF 文档"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}
	SaveDocumentEdits(pDoc, true);
}

bool CXiaoGongPDFDlg::SaveDocumentEdits(CPDFDocument* pTargetDoc, bool saveAs)
{
	if (!pTargetDoc || !pTargetDoc->IsOpen())
		return false;

	if (pTargetDoc == GetActiveDocument())
	{
		FinishInlineTextAnnot(false);
		pTargetDoc->SetPanOffset(CPoint(pTargetDoc->GetHorizontalScrollPosition(), 0));
		pTargetDoc->SaveCurrentPageZoomState();
	}

	CancelAreaCaptureMode(false);

	CString targetPath = pTargetDoc->GetFilePath();
	ScopedFileWatchSuspend suspendWatch(this);

	if (saveAs || targetPath.IsEmpty())
	{
		CString defaultName = targetPath;
		if (!defaultName.IsEmpty())
		{
			const int dot = defaultName.ReverseFind(_T('.'));
			if (dot > 0)
				defaultName = defaultName.Left(dot) + _T("_已批注.pdf");
		}
		CFileDialog saveDlg(FALSE, _T("pdf"),
			defaultName.IsEmpty() ? _T("已批注文档.pdf") : defaultName.GetString(),
			OFN_HIDEREADONLY | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST,
			_T("PDF 文档 (*.pdf)|*.pdf||"), this);
		if (saveDlg.DoModal() != IDOK)
			return false;
		targetPath = saveDlg.GetPathName();
	}
	else if (!pTargetDoc->HasUnsavedAnnotations() && !pTargetDoc->HasNonZeroPageRotations())
	{
		SetStatusBarMessage(_T("当前文档没有待写回的批注或单页旋转修改"));
		return true;
	}

	CleanupSearches();

	struct LockedSaveDocState
	{
		CPDFDocument* doc = nullptr;
		bool wasActive = false;
		int savedPage = 0;
		ZoomMode savedZoomMode = ZOOM_CUSTOM;
		float savedCustomZoom = 1.0f;
		float savedUniformScale = 0.0f;
		int savedScroll = 0;
		int savedScrollH = 0;
		PageLayoutMode savedLayoutMode = LAYOUT_SINGLE_CONTINUOUS;
		std::map<int, int> savedRotations;
		std::vector<ReadingHistoryEntry> savedBackHistory;
		std::vector<ReadingHistoryEntry> savedForwardHistory;
		bool savedUnsavedAnnots = false;
		CString filePath;
		std::vector<char> password;
	};
	std::vector<LockedSaveDocState> lockedDocs;

	const std::map<int, int> rotationsToWrite = pTargetDoc->GetPageRotations();
	CString errorMsg;

	const bool savedOk = SaveDocumentWithAnnotationsAndRotations(
		pTargetDoc,
		targetPath,
		rotationsToWrite,
		[&](const CString& replacePath)
		{
			lockedDocs.clear();
			const CString normReplace = NormalizeFullFilePath(replacePath);
			if (normReplace.IsEmpty())
				return;

			for (int i = 0; i < static_cast<int>(m_documents.size()); ++i)
			{
				CPDFDocument* openDoc = m_documents[i];
				if (!openDoc || !openDoc->IsOpen())
					continue;
				if (NormalizeFullFilePath(openDoc->GetFilePath()).CompareNoCase(normReplace) != 0)
					continue;

				const bool isActive = (i == m_activeDocIndex);
				if (isActive)
				{
					ClearSelection();
					InvalidateLinkCache();
					CleanupBitmap();
					m_layoutEngine.Clear();
				}

				LockedSaveDocState st;
				st.doc = openDoc;
				st.wasActive = isActive;
				st.savedPage = openDoc->GetCurrentPage();
				st.savedZoomMode = openDoc->GetZoomMode();
				st.savedCustomZoom = openDoc->GetCustomZoom();
				st.savedUniformScale = openDoc->GetUniformScale();
				st.savedScroll = openDoc->GetScrollPosition();
				st.savedScrollH = openDoc->GetHorizontalScrollPosition();
				st.savedLayoutMode = openDoc->GetLayoutMode();
				st.savedRotations = openDoc->GetPageRotations();
				st.savedBackHistory = openDoc->GetBackHistory();
				st.savedForwardHistory = openDoc->GetForwardHistory();
				st.savedUnsavedAnnots = openDoc->HasUnsavedAnnotations();
				st.filePath = openDoc->GetFilePath();
				st.password = openDoc->GetPassword();
				lockedDocs.push_back(std::move(st));

				openDoc->CloseDocument();
			}
		},
		[&](const CString& /*replacePath*/, bool moved)
		{
			for (auto& st : lockedDocs)
			{
				if (!st.doc || st.filePath.IsEmpty())
					continue;

				const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, st.filePath, -1, NULL, 0, NULL, NULL);
				std::vector<char> utf8Path(static_cast<size_t>(max(1, utf8Len)), 0);
				WideCharToMultiByte(CP_UTF8, 0, st.filePath, -1, utf8Path.data(), utf8Len, NULL, NULL);
				const char* pwd = st.password.empty() ? nullptr : st.password.data();

				const bool reopened = (st.doc->OpenDocument(utf8Path.data(), pwd) == PDFOpenResult::Success);
				if (!st.password.empty())
					SecureZeroMemory(st.password.data(), st.password.size());

				if (reopened)
				{
					const int totalPages = st.doc->GetTotalPages();
					const int clampedPage = max(0, min(st.savedPage, max(0, totalPages - 1)));
					st.doc->SetCurrentPage(clampedPage);
					st.doc->RestoreReadingZoom(st.savedZoomMode, st.savedCustomZoom, st.savedUniformScale);
					st.doc->SetScrollPosition(st.savedScroll);
					st.doc->SetHorizontalScrollPosition(st.savedScrollH);
					st.doc->SetLayoutMode(st.savedLayoutMode);
					st.doc->RestoreNavigationHistory(
						std::move(st.savedBackHistory), std::move(st.savedForwardHistory));

					if (moved)
					{
						st.doc->SetUnsavedAnnotations(false);
						CReadingSessionStore::ClearSavedRotations(st.filePath);
						SaveReadingPosition(st.doc);
					}
					else
					{
						st.doc->SetUnsavedAnnotations(st.savedUnsavedAnnots);
						for (const auto& rotPair : st.savedRotations)
						{
							if (rotPair.first >= 0 && rotPair.first < totalPages)
								st.doc->SetPageRotation(rotPair.first, rotPair.second);
						}
					}
				}

				if (st.wasActive && st.doc->IsOpen())
				{
					ClearSearchResults();
					if (st.doc->GetUniformScale() <= 0.0f)
					{
						CalculatePagePositions(true);
					}
					else
					{
						const ZoomMode zm = st.doc->GetZoomMode();
						CalculatePagePositions(zm == ZOOM_FIT_WIDTH || zm == ZOOM_FIT_PAGE);
					}
					UpdateScrollBar();
					RenderVisiblePages();
					m_sidebarSyncedDoc = nullptr;
					SyncSidebarForActiveDocument();
					UpdatePageControls();
					UpdateStatusBar();
				}
				else if (st.doc->IsOpen())
				{
					st.doc->TrimInactiveCaches(true);
				}
			}
			lockedDocs.clear();
		},
		errorMsg);

	if (!savedOk)
	{
		MessageBox(errorMsg.IsEmpty() ? _T("保存 PDF 文件失败。") : errorMsg.GetString(),
			_T("保存失败"), MB_OK | MB_ICONERROR);
		UpdateDocumentDirtyTitle();
		return false;
	}

	const bool savedInPlace = (NormalizeFullFilePath(targetPath).CompareNoCase(
		NormalizeFullFilePath(pTargetDoc->GetFilePath())) == 0);
	if (savedInPlace)
	{
		pTargetDoc->SetUnsavedAnnotations(false);
		UpdateDocumentDirtyTitle();
		SetStatusBarMessage(_T("已将批注与页面旋转成功写回原 PDF 文件"));
	}
	else
	{
		UpdateDocumentDirtyTitle();
		CString msg;
		msg.Format(_T("已另存批注与旋转至：%s"), targetPath.GetString());
		SetStatusBarMessage(msg);
		OpenPDFInNewTab(targetPath);
	}
	return true;
}

bool CXiaoGongPDFDlg::PromptSaveUnsavedAnnotations(CPDFDocument* pDoc)
{
	if (!pDoc || !pDoc->HasUnsavedAnnotations())
		return true;

	CString prompt;
	prompt.Format(_T("文档 \"%s\" 含有未写回文件的 PDF 批注修改。\n\n是否在关闭前将批注（及当前页面旋转）保存回原 PDF 文件？"),
		pDoc->GetFileName().GetString());
	const int choice = MessageBox(prompt, _T("保存批注确认"),
		MB_YESNOCANCEL | MB_ICONQUESTION);
	if (choice == IDCANCEL)
		return false;
	if (choice == IDNO)
	{
		pDoc->SetUnsavedAnnotations(false);
		return true;
	}
	return SaveDocumentEdits(pDoc, false);
}

// ============================================================================
// 侧边栏（目录 / 缩略图 / 批注汇总列表）集成实现
// ============================================================================

void CXiaoGongPDFDlg::SwitchSidebarTab(SidebarTabMode tab, bool saveToDoc)
{
	if (tab < SIDEBAR_TAB_OUTLINE || tab > SIDEBAR_TAB_ANNOTATIONS)
		tab = SIDEBAR_TAB_OUTLINE;

	m_sidebarTab = tab;
	m_sidebarHeader.SetActiveTab(tab);

	CPDFDocument* pDoc = GetActiveDocument();
	if (saveToDoc && pDoc)
		pDoc->SetSidebarTab(tab);

	UpdateSidebarWindowsVisibility(true);

	if (tab == SIDEBAR_TAB_THUMBNAILS &&
		m_thumbnailListWnd.GetSafeHwnd() && m_thumbnailListWnd.IsWindowVisible())
	{
		if (pDoc && pDoc->IsOpen())
			m_thumbnailListWnd.EnsurePageVisible(pDoc->GetCurrentPage());
		m_thumbnailListWnd.Invalidate(FALSE);
		m_thumbnailListWnd.TriggerVisibleRender();
	}
	else if (tab == SIDEBAR_TAB_ANNOTATIONS &&
		m_annotListWnd.GetSafeHwnd() && m_annotListWnd.IsWindowVisible())
	{
		m_annotListWnd.Invalidate(FALSE);
	}
	else if (tab == SIDEBAR_TAB_OUTLINE &&
		m_outlineTree.GetSafeHwnd() && m_outlineTree.IsWindowVisible())
	{
		m_outlineTree.Invalidate(FALSE);
	}
}

void CXiaoGongPDFDlg::UpdateSidebarWindowsVisibility(bool allowVisible)
{
	const CPDFDocument* pDoc = GetActiveDocument();
	const bool hasDoc = (pDoc != nullptr && pDoc->IsOpen());
	const bool showSearchResults = m_searchResultsVisible && hasDoc;
	const bool showNavSidebar = allowVisible && !m_isFullscreen &&
		m_outlineVisible && hasDoc && !showSearchResults;

	if (m_sidebarHeader.GetSafeHwnd())
		m_sidebarHeader.ShowWindow(showNavSidebar ? SW_SHOW : SW_HIDE);

	if (m_outlineTree.GetSafeHwnd())
	{
		m_outlineTree.ShowWindow(
			(showNavSidebar && m_sidebarTab == SIDEBAR_TAB_OUTLINE) ? SW_SHOW : SW_HIDE);
	}

	if (m_thumbnailListWnd.GetSafeHwnd())
	{
		const bool wantShow = showNavSidebar && m_sidebarTab == SIDEBAR_TAB_THUMBNAILS;
		const bool wasVisible = (m_thumbnailListWnd.IsWindowVisible() != FALSE);
		m_thumbnailListWnd.ShowWindow(wantShow ? SW_SHOW : SW_HIDE);
		if (wantShow && !wasVisible)
		{
			m_thumbnailListWnd.EnsurePageVisible(pDoc->GetCurrentPage());
			m_thumbnailListWnd.Invalidate(FALSE);
			m_thumbnailListWnd.TriggerVisibleRender();
		}
	}

	if (m_annotListWnd.GetSafeHwnd())
	{
		m_annotListWnd.ShowWindow(
			(showNavSidebar && m_sidebarTab == SIDEBAR_TAB_ANNOTATIONS) ? SW_SHOW : SW_HIDE);
	}
}

void CXiaoGongPDFDlg::SyncSidebarForActiveDocument()
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		m_sidebarSyncedDoc = nullptr;
		m_currentDocHasOutline = false;
		if (m_outlineTree.GetSafeHwnd())
			m_outlineTree.DeleteAllItems();
		m_thumbnailListWnd.ClearThumbnails();
		m_annotListWnd.ClearAnnotations();
		m_sidebarHeader.SetAnnotationCount(0);
		UpdateSidebarWindowsVisibility(true);
		return;
	}

	if (!m_outlineVisible)
	{
		m_sidebarSyncedDoc = nullptr;
		if (m_outlineTree.GetSafeHwnd())
			m_outlineTree.DeleteAllItems();
		m_thumbnailListWnd.ClearThumbnails();
		m_annotListWnd.ClearAnnotations();
		m_sidebarHeader.SetAnnotationCount(0);
		UpdateSidebarWindowsVisibility(false);
		return;
	}

	UpdateOutlineTree();
	m_thumbnailListWnd.SetDocumentPageCount(pDoc->GetTotalPages(), pDoc->GetCurrentPage());

	m_sidebarSyncedDoc = pDoc;
	RefreshAnnotationsSidebar();

	SidebarTabMode targetTab = pDoc->GetSidebarTab();
	if (targetTab == SIDEBAR_TAB_AUTO)
		targetTab = m_currentDocHasOutline ? SIDEBAR_TAB_OUTLINE : SIDEBAR_TAB_THUMBNAILS;
	SwitchSidebarTab(targetTab, false);
}

void CXiaoGongPDFDlg::RefreshAnnotationsSidebar()
{
	if (!m_outlineVisible)
	{
		m_sidebarSyncedDoc = nullptr;
		return;
	}

	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pDoc->GetTotalPages() <= 0)
	{
		m_annotListWnd.ClearAnnotations();
		m_sidebarHeader.SetAnnotationCount(0);
		return;
	}

	std::vector<DocumentAnnotationItem> items;
	CollectDocumentAnnotations(pDoc, &m_renderLock, items);
	m_sidebarHeader.SetAnnotationCount(static_cast<int>(items.size()));
	m_annotListWnd.SetAnnotations(std::move(items));
}

bool CXiaoGongPDFDlg::QueryOrRenderPageThumbnail(int pageIndex, int maxWidth, int maxHeight,
	HBITMAP& outBitmap, CSize& outPagePxSize, bool renderIfMissing)
{
	outBitmap = nullptr;
	outPagePxSize = CSize(0, 0);

	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pageIndex < 0 || pageIndex >= pDoc->GetTotalPages())
		return false;

	fz_rect bounds = {};
	if (!pDoc->GetPageBaseBounds(pageIndex, bounds) && !TryGetPageBaseBounds(pageIndex, bounds))
		return false;

	const int rotation = pDoc->GetPageRotation(pageIndex);
	float pageW = bounds.x1 - bounds.x0;
	float pageH = bounds.y1 - bounds.y0;
	if (pageW <= 0.0f || pageH <= 0.0f)
		return false;
	if (rotation == 90 || rotation == 270)
		std::swap(pageW, pageH);

	const float fitScale = min(
		static_cast<float>(max(16, maxWidth)) / pageW,
		static_cast<float>(max(16, maxHeight)) / pageH);
	const int thumbW = max(1, min(maxWidth, static_cast<int>(std::round(pageW * fitScale))));
	const int thumbH = max(1, min(maxHeight, static_cast<int>(std::round(pageH * fitScale))));
	outPagePxSize = CSize(thumbW, thumbH);

	const PageRenderTheme theme = CurrentPageRenderTheme();
	const ::PageCacheKey key{
		pageIndex,
		thumbW,
		thumbH,
		rotation,
		static_cast<unsigned char>(theme)
	};

	CSingleLock lock(&m_renderLock, TRUE);
	if (!pDoc->IsOpen() || pDoc != GetActiveDocument())
		return false;

	if (HBITMAP hCached = pDoc->FindCachedThumbnail(key))
	{
		outBitmap = hCached;
		return true;
	}

	if (!renderIfMissing)
		return true;

	fz_context* ctx = pDoc->GetContext();
	fz_document* doc = pDoc->GetDocument();
	if (!ctx || !doc)
		return false;

	BITMAPINFO bmi = {};
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = thumbW;
	bmi.bmiHeader.biHeight = -thumbH;
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 32;
	bmi.bmiHeader.biCompression = BI_RGB;

	BYTE* pBits = nullptr;
	HDC hScreenDC = ::GetDC(nullptr);
	HBITMAP hBitmap = ::CreateDIBSection(hScreenDC, &bmi, DIB_RGB_COLORS,
		reinterpret_cast<void**>(&pBits), nullptr, 0);
	if (hScreenDC)
		::ReleaseDC(nullptr, hScreenDC);

	if (!hBitmap || !pBits)
	{
		if (hBitmap)
			::DeleteObject(hBitmap);
		return false;
	}

	const float renderScale = min(
		static_cast<float>(thumbW) / pageW,
		static_cast<float>(thumbH) / pageH);

	fz_page* pPage = nullptr;
	fz_pixmap* pPixmap = nullptr;
	fz_device* pDev = nullptr;
	bool rendered = false;
	fz_var(pPage);
	fz_var(pPixmap);
	fz_var(pDev);
	fz_var(rendered);

	fz_try(ctx)
	{
		pPage = fz_load_page(ctx, doc, pageIndex);
		pPixmap = fz_new_pixmap_with_data(ctx, fz_device_bgr(ctx),
			thumbW, thumbH, nullptr, 1, thumbW * 4, pBits);
		fz_clear_pixmap_with_value(ctx, pPixmap, 0xff);
		const fz_matrix ctm = BuildPageRenderMatrix(bounds, renderScale, rotation);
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

	if (!rendered)
	{
		::DeleteObject(hBitmap);
		return false;
	}

	ApplyThemeFilterToBitmapBits(theme, pBits, thumbW, thumbH, thumbW * 4);
	const size_t bmpBytes = static_cast<size_t>(thumbW) * static_cast<size_t>(thumbH) * 4u;
	pDoc->PutCachedThumbnail(key, hBitmap, bmpBytes);
	outBitmap = hBitmap;
	return true;
}

void CXiaoGongPDFDlg::RotateSpecificPage(int pageIndex, int degrees)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pageIndex < 0 || pageIndex >= pDoc->GetTotalPages())
		return;

	const int curPage = pDoc->GetCurrentPage();
	if (pageIndex == curPage)
	{
		RotatePage(degrees);
		return;
	}

	FinishInlineTextAnnot(false);
	ClearSelection();
	ClearActiveCaptureRect();
	InvalidateLinkCache();

	float relPageOffset = 0.0f;
	bool hasRelPageOffset = false;
	const auto& rowTopsBefore = m_layoutEngine.GetPageRowTops();
	const auto& rowHeightsBefore = m_layoutEngine.GetPageRowHeights();
	if (curPage >= 0 &&
		curPage < static_cast<int>(rowTopsBefore.size()) &&
		curPage < static_cast<int>(rowHeightsBefore.size()) &&
		rowHeightsBefore[curPage] > 0)
	{
		relPageOffset = static_cast<float>(pDoc->GetScrollPosition() - rowTopsBefore[curPage]) /
			static_cast<float>(rowHeightsBefore[curPage]);
		hasRelPageOffset = true;
	}

	const int currentRotation = pDoc->GetPageRotation(pageIndex);
	const int newRotation = (currentRotation + degrees + 360) % 360;
	{
		CSingleLock lock(&m_renderLock, TRUE);
		pDoc->SetPageRotation(pageIndex, newRotation);
		pDoc->InvalidatePageRenderCache(pageIndex);
	}

	CalculatePagePositions();
	const auto& rowTopsAfter = m_layoutEngine.GetPageRowTops();
	const auto& rowHeightsAfter = m_layoutEngine.GetPageRowHeights();
	if (hasRelPageOffset &&
		curPage >= 0 &&
		curPage < static_cast<int>(rowTopsAfter.size()) &&
		curPage < static_cast<int>(rowHeightsAfter.size()))
	{
		CRect viewRect;
		m_pdfView.GetClientRect(&viewRect);
		const int maxScroll = max(0, m_layoutEngine.GetTotalScrollHeight() - viewRect.Height());
		const int targetY = rowTopsAfter[curPage] +
			static_cast<int>(relPageOffset * rowHeightsAfter[curPage]);
		pDoc->SetScrollPosition(max(0, min(targetY, maxScroll)));
	}
	UpdateScrollBar();
	RenderVisiblePages();
	m_thumbnailListWnd.NotifyPageInvalidated(pageIndex);

	SaveReadingPosition(pDoc);
	UpdateStatusBar();
}

void CXiaoGongPDFDlg::CopySpecificPageAsImage(int pageIndex)
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pageIndex < 0 || pageIndex >= pDoc->GetTotalPages())
		return;

	ExportBitmapBuffer buffer;
	constexpr float SCALE_300_DPI = 300.0f / 72.0f;
	constexpr double MAX_PAGE_PIXELS = 32.0 * 1024.0 * 1024.0;
	if (!RenderDocumentPageBuffer(pageIndex, SCALE_300_DPI, MAX_PAGE_PIXELS, buffer))
	{
		MessageBox(_T("渲染页面图片失败。"), _T("错误"), MB_OK | MB_ICONERROR);
		return;
	}

	if (CopyBgrxBufferToClipboard(GetSafeHwnd(), buffer.bgra.data(),
		buffer.width, buffer.height, buffer.stride))
	{
		CString msg;
		msg.Format(_T("已将第 %d 页高清图片复制到剪贴板 (%d×%d px)"),
			pageIndex + 1, buffer.width, buffer.height);
		SetStatusBarMessage(msg);
	}
	else
	{
		MessageBox(_T("无法将页面图片复制到剪贴板。"), _T("错误"), MB_OK | MB_ICONERROR);
	}
}

void CXiaoGongPDFDlg::ShowThumbnailContextMenu(int pageIndex, CPoint screenPt)
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || pageIndex < 0 || pageIndex >= pDoc->GetTotalPages())
		return;

	enum ThumbCtxCmd : UINT
	{
		CMD_THUMB_GOTO = 43001,
		CMD_THUMB_ROTATE_LEFT,
		CMD_THUMB_ROTATE_RIGHT,
		CMD_THUMB_COPY_IMG
	};

	CMenu popup;
	if (!popup.CreatePopupMenu())
		return;

	CString gotoText;
	gotoText.Format(_T("跳转到第 %d 页"), pageIndex + 1);
	popup.AppendMenu(MF_STRING, CMD_THUMB_GOTO, gotoText);
	popup.AppendMenu(MF_SEPARATOR);
	popup.AppendMenu(MF_STRING, CMD_THUMB_ROTATE_LEFT, _T("向左旋转该页 90°"));
	popup.AppendMenu(MF_STRING, CMD_THUMB_ROTATE_RIGHT, _T("向右旋转该页 90°"));
	popup.AppendMenu(MF_SEPARATOR);
	popup.AppendMenu(MF_STRING, CMD_THUMB_COPY_IMG, _T("复制该页为高清图片"));

	const UINT cmd = static_cast<UINT>(popup.TrackPopupMenu(
		TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
		screenPt.x, screenPt.y, this));

	switch (cmd)
	{
	case CMD_THUMB_GOTO:
		FinishInlineTextAnnot(false);
		GoToPage(pageIndex);
		break;
	case CMD_THUMB_ROTATE_LEFT:
		RotateSpecificPage(pageIndex, -90);
		break;
	case CMD_THUMB_ROTATE_RIGHT:
		RotateSpecificPage(pageIndex, 90);
		break;
	case CMD_THUMB_COPY_IMG:
		CopySpecificPageAsImage(pageIndex);
		break;
	default:
		break;
	}
}

void CXiaoGongPDFDlg::NavigateToSidebarAnnotation(const DocumentAnnotationItem& item)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || item.pageNumber < 0 || item.pageNumber >= pDoc->GetTotalPages())
		return;

	FinishInlineTextAnnot(false);
	ClearActiveCaptureRect();

	ReadingHistoryEntry beforeAnnotEntry;
	const bool hadBeforeAnnot = CaptureCurrentReadingHistoryEntry(beforeAnnotEntry);

	const int pageNum = item.pageNumber;
	pDoc->SetCurrentPage(pageNum);

	const auto& pageYPositions = m_layoutEngine.GetPageYPositions();
	const auto& pageRowTops = m_layoutEngine.GetPageRowTops();
	const float uniformScale = pDoc->GetUniformScale();

	if (!pageYPositions.empty() && pageNum < static_cast<int>(pageYPositions.size()))
	{
		CRect viewRect;
		m_pdfView.GetClientRect(&viewRect);
		const int viewW = max(1, viewRect.Width());
		const int viewH = max(1, viewRect.Height());

		int targetScrollV = (pageNum < static_cast<int>(pageRowTops.size())) ?
			pageRowTops[pageNum] : pageYPositions[pageNum];
		bool hasTargetAnnotRect = false;
		CRect annotRect(0, 0, 0, 0);

		fz_rect bounds = {};
		if (!fz_is_empty_rect(item.fitzBounds) && !fz_is_infinite_rect(item.fitzBounds) &&
			uniformScale > 0.0f && TryGetPageBaseBounds(pageNum, bounds))
		{
			const int rotation = pDoc->GetPageRotation(pageNum);
			annotRect = TransformQuadToBitmapRect(
				fz_quad_from_rect(item.fitzBounds), bounds, rotation, uniformScale);
			hasTargetAnnotRect = true;

			const int annotCenterY = pageYPositions[pageNum] +
				(annotRect.top + annotRect.bottom) / 2;
			targetScrollV = annotCenterY - viewH / 3;
		}

		const int maxScrollV = max(0, m_layoutEngine.GetTotalScrollHeight() - viewH);
		pDoc->SetScrollPosition(max(0, min(targetScrollV, maxScrollV)));

		if (hasTargetAnnotRect)
		{
			const int horizContentWidth = GetVisibleHorizontalContentWidth(viewH);
			if (horizContentWidth > viewW)
			{
				int leftP = pageNum, rightP = -1;
				GetLayoutRowPages(pageNum, leftP, rightP);
				int offsetInRow = 0;
				if (rightP >= 0 && pageNum == rightP)
				{
					float wL = 0.0f, hL = 0.0f;
					if (pDoc->GetPageBounds(leftP, wL, hL))
					{
						offsetInRow = ClampRenderDimension(wL * uniformScale) +
							CPDFLayoutEngine::SpreadGap(m_dpi);
					}
				}
				const int annotCenterX = offsetInRow + (annotRect.left + annotRect.right) / 2;
				const int maxScrollH = max(0, horizContentWidth - viewW);
				pDoc->SetHorizontalScrollPosition(max(0, min(annotCenterX - viewW / 2, maxScrollH)));
			}
		}
		m_panOffset = CPoint(0, 0);

		UpdateScrollBar();
		RenderVisiblePages();
		UpdatePageControls();
	}

	m_thumbnailListWnd.SetCurrentPage(pageNum, true);
	if (hadBeforeAnnot)
		CommitNavigationHistoryIfMoved(beforeAnnotEntry);
}

void CXiaoGongPDFDlg::EditSidebarAnnotation(const DocumentAnnotationItem& item)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || item.pageNumber < 0 || item.pageNumber >= pDoc->GetTotalPages())
		return;

	NavigateToSidebarAnnotation(item);

	pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen())
		return;

	PageAnnotHitInfo hitInfo;
	bool found = false;
	{
		CSingleLock lock(&m_renderLock, TRUE);
		found = GetPageAnnotationInfoAt(pDoc, item.pageNumber, item.annotIndex, hitInfo);
	}
	if (!found)
	{
		RefreshAnnotationsSidebar();
		return;
	}

	if (hitInfo.type == PDF_ANNOT_FREE_TEXT)
	{
		StartInlineTextAnnotFromExisting(item.pageNumber, hitInfo);
		return;
	}

	ScopedFileWatchSuspend suspendWatch(this);
	CPDFAnnotNoteDlg noteDlg(true, hitInfo.contents, this);
	if (noteDlg.DoModal() == IDOK)
	{
		bool updated = false;
		{
			CSingleLock lock(&m_renderLock, TRUE);
			updated = UpdatePageAnnotationContents(pDoc, item.pageNumber,
				hitInfo.annotIndex, noteDlg.m_noteText);
		}
		if (updated)
		{
			UpdateDocumentDirtyTitle();
			m_thumbnailListWnd.NotifyPageInvalidated(item.pageNumber);
			RenderVisiblePages();
			RefreshAnnotationsSidebar();
			SetStatusBarMessage(_T("已更新批注内容（按 Ctrl+S 保存写回原 PDF）"));
		}
	}
}

void CXiaoGongPDFDlg::DeleteSidebarAnnotation(const DocumentAnnotationItem& item)
{
	CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || item.pageNumber < 0 || item.pageNumber >= pDoc->GetTotalPages())
		return;

	FinishInlineTextAnnot(false);

	pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen())
		return;

	bool deleted = false;
	{
		CSingleLock lock(&m_renderLock, TRUE);
		deleted = DeletePageAnnotationAt(pDoc, item.pageNumber, item.annotIndex);
	}
	if (deleted)
	{
		UpdateDocumentDirtyTitle();
		m_thumbnailListWnd.NotifyPageInvalidated(item.pageNumber);
		RenderVisiblePages();
		RefreshAnnotationsSidebar();

		CString tip;
		tip.Format(_T("已删除第 %d 页的%s（按 Ctrl+S 保存写回原 PDF）"),
			item.pageNumber + 1, item.typeLabel.GetString());
		SetStatusBarMessage(tip);
	}
	else
	{
		RefreshAnnotationsSidebar();
	}
}

void CXiaoGongPDFDlg::ShowSidebarAnnotationContextMenu(
	const DocumentAnnotationItem& item, CPoint screenPt)
{
	const CPDFDocument* pDoc = GetActiveDocument();
	if (!pDoc || !pDoc->IsOpen() || item.pageNumber < 0 || item.pageNumber >= pDoc->GetTotalPages())
		return;

	enum AnnotSideCtxCmd : UINT
	{
		CMD_SIDE_ANNOT_GOTO = 43101,
		CMD_SIDE_ANNOT_EDIT,
		CMD_SIDE_ANNOT_COPY,
		CMD_SIDE_ANNOT_DELETE
	};

	CString copyableText = item.contents;
	copyableText.Trim();
	if (copyableText.IsEmpty())
	{
		copyableText = item.quotedText;
		copyableText.Trim();
	}

	CMenu popup;
	if (!popup.CreatePopupMenu())
		return;

	popup.AppendMenu(MF_STRING, CMD_SIDE_ANNOT_GOTO, _T("跳转到批注位置"));
	popup.AppendMenu(MF_STRING, CMD_SIDE_ANNOT_EDIT,
		item.type == PDF_ANNOT_FREE_TEXT ? _T("编辑文字批注...") : _T("编辑批注备注..."));
	popup.AppendMenu(MF_SEPARATOR);
	popup.AppendMenu(MF_STRING | (copyableText.IsEmpty() ? MF_GRAYED : 0),
		CMD_SIDE_ANNOT_COPY, _T("复制批注/标记文本"));
	popup.AppendMenu(MF_SEPARATOR);
	popup.AppendMenu(MF_STRING, CMD_SIDE_ANNOT_DELETE, _T("删除此批注"));

	const UINT cmd = static_cast<UINT>(popup.TrackPopupMenu(
		TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
		screenPt.x, screenPt.y, this));

	switch (cmd)
	{
	case CMD_SIDE_ANNOT_GOTO:
		NavigateToSidebarAnnotation(item);
		break;
	case CMD_SIDE_ANNOT_EDIT:
		EditSidebarAnnotation(item);
		break;
	case CMD_SIDE_ANNOT_COPY:
		if (!copyableText.IsEmpty() && CopyTextToClipboard(copyableText))
			SetStatusBarMessage(_T("已复制批注文本到剪贴板"));
		break;
	case CMD_SIDE_ANNOT_DELETE:
		DeleteSidebarAnnotation(item);
		break;
	default:
		break;
	}
}
