// PDFEditDialog.cpp: PDF页面编辑对话框实现文件

#include "pch.h"
#include "PDFDocument.h"
#include "PDFEditDialog.h"
#include "PDFImageExport.h"
#include "resource.h"
#include <mupdf/pdf.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <objidl.h>
#include <utility>
#include <gdiplus.h>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "ole32.lib")

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{
	class CEditPasswordDialog : public CDialogEx
	{
	public:
		CEditPasswordDialog(const CString& fileName, bool invalid, CWnd* pParent)
			: CDialogEx(IDD_PASSWORD_DIALOG, pParent), m_fileName(fileName), m_invalid(invalid) {}
		~CEditPasswordDialog()
		{
			if (!m_password.IsEmpty())
			{
				SecureZeroMemory(m_password.GetBuffer(), m_password.GetLength() * sizeof(TCHAR));
				m_password.ReleaseBuffer(0);
			}
		}
		const CString& GetPassword() const { return m_password; }
	protected:
		BOOL OnInitDialog() override
		{
			CDialogEx::OnInitDialog();
			SetDlgItemText(IDC_PASSWORD_FILE, m_fileName);
			if (m_invalid)
				SetDlgItemText(IDC_PASSWORD_PROMPT, _T("密码错误，请重新输入"));
			GetDlgItem(IDC_EDIT_PASSWORD)->SetFocus();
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
		bool m_invalid;
	};

	const int THUMBNAIL_WIDTH = 220;
	const int THUMBNAIL_HEIGHT = 280;
	const int THUMBNAIL_ACTION_HEIGHT = 318;
	const CRect PAGE_ACTION_BUTTONS[] = {
		CRect(38, 282, 86, 316), CRect(134, 282, 182, 316)
	};
	const CRect PAGE_CHECKBOX_RECT(THUMBNAIL_WIDTH - 36, 10, THUMBNAIL_WIDTH - 10, 36);
	const CRect PAGE_CHECKBOX_HIT_RECT(THUMBNAIL_WIDTH - 42, 6, THUMBNAIL_WIDTH - 6, 42);
	constexpr UINT WM_EDIT_AUTO_OPEN_SELECT_SAVE = WM_APP + 18;

	void DrawPngResource(Gdiplus::Graphics& graphics, UINT resourceId,
		const Gdiplus::RectF& bounds)
	{
		HINSTANCE module = AfxGetResourceHandle();
		HRSRC resource = ::FindResource(module, MAKEINTRESOURCE(resourceId), RT_RCDATA);
		if (!resource)
			return;
		DWORD size = ::SizeofResource(module, resource);
		const void* data = ::LockResource(::LoadResource(module, resource));
		if (!data || size == 0)
			return;
		HGLOBAL copy = ::GlobalAlloc(GMEM_MOVEABLE, size);
		if (!copy)
			return;
		void* copiedData = ::GlobalLock(copy);
		if (!copiedData)
		{
			::GlobalFree(copy);
			return;
		}
		std::copy_n(static_cast<const BYTE*>(data), size, static_cast<BYTE*>(copiedData));
		::GlobalUnlock(copy);
		IStream* stream = nullptr;
		if (FAILED(::CreateStreamOnHGlobal(copy, TRUE, &stream)))
		{
			::GlobalFree(copy);
			return;
		}
		{
			Gdiplus::Bitmap icon(stream);
			if (icon.GetLastStatus() == Gdiplus::Ok)
				graphics.DrawImage(&icon, bounds);
		}
		stream->Release();
	}

	void DrawPageActionButtons(BYTE* destination, int destinationStride)
	{
		const int actionHeight = THUMBNAIL_ACTION_HEIGHT - THUMBNAIL_HEIGHT;
		Gdiplus::Bitmap buttonBitmap(THUMBNAIL_WIDTH, actionHeight, PixelFormat32bppARGB);
		if (buttonBitmap.GetLastStatus() != Gdiplus::Ok)
			return;
		{
			Gdiplus::Graphics graphics(&buttonBitmap);
			graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
			graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
			graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
			Gdiplus::SolidBrush background(Gdiplus::Color(255, 250, 252, 253));
			Gdiplus::Pen border(Gdiplus::Color(255, 203, 216, 224), 1.0f);
			for (int action = 0; action < 2; ++action)
			{
				const CRect& button = PAGE_ACTION_BUTTONS[action];
				float x = static_cast<float>(button.left) + 0.5f;
				float y = static_cast<float>(button.top - THUMBNAIL_HEIGHT) + 0.5f;
				float width = static_cast<float>(button.Width() - 1);
				float height = static_cast<float>(button.Height() - 1);
				const float radius = 4.0f;
				Gdiplus::GraphicsPath outline;
				outline.AddArc(x, y, radius * 2, radius * 2, 180, 90);
				outline.AddArc(x + width - radius * 2, y, radius * 2, radius * 2, 270, 90);
				outline.AddArc(x + width - radius * 2, y + height - radius * 2,
					radius * 2, radius * 2, 0, 90);
				outline.AddArc(x, y + height - radius * 2, radius * 2, radius * 2, 90, 90);
				outline.CloseFigure();
				graphics.FillPath(&background, &outline);
				graphics.DrawPath(&border, &outline);

				Gdiplus::RectF iconBounds(
					(button.left + button.right - 26) / 2.0f,
					(button.top + button.bottom - 26) / 2.0f - THUMBNAIL_HEIGHT,
					26.0f, 26.0f);
				DrawPngResource(graphics, action == 0 ? IDR_ROTATE_LEFT_PNG : IDR_ROTATE_RIGHT_PNG,
					iconBounds);
			}
		}

		Gdiplus::Rect area(0, 0, THUMBNAIL_WIDTH, actionHeight);
		Gdiplus::BitmapData pixels = { 0 };
		if (buttonBitmap.LockBits(&area, Gdiplus::ImageLockModeRead,
			PixelFormat32bppARGB, &pixels) != Gdiplus::Ok)
			return;
		for (int y = 0; y < actionHeight; ++y)
		{
			const BYTE* source = static_cast<const BYTE*>(pixels.Scan0) + y * pixels.Stride;
			BYTE* target = destination + (THUMBNAIL_HEIGHT + y) * destinationStride;
			for (int x = 0; x < THUMBNAIL_WIDTH; ++x)
			{
				int alpha = source[x * 4 + 3];
				if (alpha == 0)
					continue;
				for (int channel = 0; channel < 3; ++channel)
					target[x * 3 + channel] = static_cast<BYTE>(
						(source[x * 4 + channel] * alpha + target[x * 3 + channel] * (255 - alpha)) / 255);
			}
		}
		buttonBitmap.UnlockBits(&pixels);
	}

	CString NormalizePathForCompare(const CString& path)
	{
		return NormalizeFullFilePath(path);
	}

	bool IsImageFilePath(const CString& filePath)
	{
		int dot = filePath.ReverseFind(_T('.'));
		if (dot < 0)
			return false;
		CString ext = filePath.Mid(dot);
		ext.MakeLower();
		return ext == _T(".jpg") || ext == _T(".jpeg") || ext == _T(".png") || ext == _T(".bmp");
	}

	void InsertImagePageToPdf(fz_context* ctx, pdf_document* targetPdf, int insertIndex,
		const CString& imagePath)
	{
		const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, imagePath, -1, nullptr, 0, nullptr, nullptr);
		char* utf8Path = nullptr;
		fz_image* image = nullptr;
		fz_buffer* contents_buf = nullptr;
		pdf_obj* page_obj = nullptr;
		pdf_obj* image_obj = nullptr;
		pdf_obj* contents = nullptr;
		fz_var(utf8Path);
		fz_var(image);
		fz_var(contents_buf);
		fz_var(page_obj);
		fz_var(image_obj);
		fz_var(contents);

		fz_try(ctx)
		{
			if (utf8Len <= 0)
				fz_throw(ctx, FZ_ERROR_GENERIC, "无效的图片路径");
			utf8Path = static_cast<char*>(fz_malloc(ctx, static_cast<size_t>(utf8Len)));
			if (WideCharToMultiByte(CP_UTF8, 0, imagePath, -1, utf8Path, utf8Len, nullptr, nullptr) <= 0)
				fz_throw(ctx, FZ_ERROR_GENERIC, "无效的图片路径");

			image = fz_new_image_from_file(ctx, utf8Path);
			if (!image || image->w <= 0 || image->h <= 0)
				fz_throw(ctx, FZ_ERROR_GENERIC, "无效的图片尺寸");

			const int imgWidth = image->w;
			const int imgHeight = image->h;

			// 按未旋转的原始宽高比选择 A4 纵向/横向页面；
			// 页面旋转统一由后续 /Rotate 属性完成，避免二次旋转和比例压缩变形。
			const fz_rect mediabox = (imgWidth > imgHeight) ?
				fz_make_rect(0, 0, 842, 595) :
				fz_make_rect(0, 0, 595, 842);

			page_obj = pdf_add_page(ctx, targetPdf, mediabox, 0, nullptr, nullptr);
			pdf_insert_page(ctx, targetPdf, insertIndex, page_obj);

			const float pageWidth = mediabox.x1 - mediabox.x0;
			const float pageHeight = mediabox.y1 - mediabox.y0;
			const float scale = fmin(pageWidth / static_cast<float>(imgWidth),
				pageHeight / static_cast<float>(imgHeight));
			const float w = imgWidth * scale;
			const float h = imgHeight * scale;
			const float x = (pageWidth - w) / 2.0f;
			const float y = (pageHeight - h) / 2.0f;

			image_obj = pdf_add_image(ctx, targetPdf, image);
			pdf_obj* resources = pdf_dict_get(ctx, page_obj, PDF_NAME(Resources));
			if (!resources)
			{
				pdf_obj* newResources = pdf_new_dict(ctx, targetPdf, 1);
				pdf_dict_put_drop(ctx, page_obj, PDF_NAME(Resources), newResources);
				resources = pdf_dict_get(ctx, page_obj, PDF_NAME(Resources));
			}

			pdf_obj* xobj_dict = pdf_dict_get(ctx, resources, PDF_NAME(XObject));
			if (!xobj_dict)
			{
				pdf_obj* newXObj = pdf_new_dict(ctx, targetPdf, 1);
				pdf_dict_put_drop(ctx, resources, PDF_NAME(XObject), newXObj);
				xobj_dict = pdf_dict_get(ctx, resources, PDF_NAME(XObject));
			}

			pdf_dict_puts(ctx, xobj_dict, "Im0", image_obj);

			contents_buf = fz_new_buffer(ctx, 256);
			fz_append_printf(ctx, contents_buf, "q\n%g 0 0 %g %g %g cm\n/Im0 Do\nQ\n",
				w, h, x, y);

			contents = pdf_add_stream(ctx, targetPdf, contents_buf, nullptr, 0);
			pdf_dict_put(ctx, page_obj, PDF_NAME(Contents), contents);
		}
		fz_always(ctx)
		{
			if (contents)
				pdf_drop_obj(ctx, contents);
			if (image_obj)
				pdf_drop_obj(ctx, image_obj);
			if (page_obj)
				pdf_drop_obj(ctx, page_obj);
			if (contents_buf)
				fz_drop_buffer(ctx, contents_buf);
			if (image)
				fz_drop_image(ctx, image);
			if (utf8Path)
				fz_free(ctx, utf8Path);
		}
		fz_catch(ctx)
		{
			fz_rethrow(ctx);
		}
	}

	bool WriteAndValidateTempPdf(fz_context* ctx, pdf_document* pdf, const CString& targetPath,
		int expectedPages, const pdf_write_options& options, CString& outTempPath,
		const std::vector<char>* password = nullptr)
	{
		outTempPath.Empty();
		if (expectedPages < 1 || pdf_count_pages(ctx, pdf) != expectedPages)
			return false;

		CString tempName;
		if (!CreateSiblingTempPdfFile(targetPath, _T("XGP"), tempName))
			return false;

		fz_document* checkDoc = nullptr;
		fz_var(checkDoc);
		volatile bool valid = false;
		CW2A tempPath(tempName, CP_UTF8);
		fz_try(ctx)
		{
			pdf_save_document(ctx, pdf, tempPath, &options);
			checkDoc = fz_open_document(ctx, tempPath);
			if (fz_needs_password(ctx, checkDoc) &&
				(!password || password->empty() ||
				 !fz_authenticate_password(ctx, checkDoc, password->data())))
				fz_throw(ctx, FZ_ERROR_GENERIC, "Cannot authenticate saved PDF");
			valid = fz_count_pages(ctx, checkDoc) == expectedPages;
		}
		fz_always(ctx)
		{
			if (checkDoc)
				fz_drop_document(ctx, checkDoc);
		}
		fz_catch(ctx)
		{
			valid = false;
		}

		if (!valid)
		{
			DeleteTempPdfFile(tempName);
			return false;
		}
		outTempPath = tempName;
		return true;
	}

	bool FinalizeValidatedPdf(const CString& tempPath, const CString& targetPath,
		const std::function<void(const CString&)>& onBeforeReplace,
		const std::function<void(const CString&, bool)>& onAfterReplace)
	{
		if (tempPath.IsEmpty())
			return false;
		if (onBeforeReplace)
			onBeforeReplace(targetPath);
		const bool moved = ReplaceTargetPdfFile(tempPath, targetPath);
		if (!moved)
			DeleteTempPdfFile(tempPath);
		if (onAfterReplace)
			onAfterReplace(targetPath, moved);
		return moved;
	}
}

IMPLEMENT_DYNAMIC(CPDFEditDialog, CDialogEx)

BEGIN_MESSAGE_MAP(CPDFEditDialog, CDialogEx)
	ON_BN_CLICKED(IDC_BTN_EDIT_SAVE, &CPDFEditDialog::OnBnClickedBtnSave)
	ON_BN_CLICKED(IDC_BTN_EDIT_SAVE_SELECTED, &CPDFEditDialog::OnBnClickedBtnSaveSelected)
	ON_BN_CLICKED(IDC_BTN_EDIT_SELECT_ALL, &CPDFEditDialog::OnBnClickedBtnSelectAll)
	ON_BN_CLICKED(IDC_BTN_EDIT_INVERT_SEL, &CPDFEditDialog::OnBnClickedBtnInvertSel)
	ON_BN_CLICKED(IDC_BTN_EDIT_CLEAR_SEL, &CPDFEditDialog::OnBnClickedBtnClearSel)
	ON_BN_CLICKED(IDC_BTN_EDIT_EXPORT_IMG, &CPDFEditDialog::OnBnClickedBtnExportImages)
	ON_BN_CLICKED(IDC_BTN_EDIT_RESET, &CPDFEditDialog::OnBnClickedBtnReset)
	ON_BN_CLICKED(IDC_BTN_EDIT_PREVIEW, &CPDFEditDialog::OnBnClickedBtnPreview)
	ON_BN_CLICKED(IDC_BTN_EDIT_UNDO, &CPDFEditDialog::OnBnClickedBtnUndo)
	ON_BN_CLICKED(IDC_BTN_EDIT_REDO, &CPDFEditDialog::OnBnClickedBtnRedo)
	ON_BN_CLICKED(IDC_BTN_EDIT_ADD_PDF, &CPDFEditDialog::OnBnClickedBtnAddPDF)
	ON_MESSAGE(WM_EDIT_AUTO_OPEN_SELECT_SAVE, &CPDFEditDialog::OnAutoOpenSelectSave)
	ON_NOTIFY(LVN_BEGINDRAG, IDC_EDIT_THUMBNAIL_LIST, &CPDFEditDialog::OnBeginDrag)
	ON_NOTIFY(NM_RCLICK, IDC_EDIT_THUMBNAIL_LIST, &CPDFEditDialog::OnNMRClick)
	ON_NOTIFY(NM_CLICK, IDC_EDIT_THUMBNAIL_LIST, &CPDFEditDialog::OnNMClick)
	ON_NOTIFY(LVN_ITEMCHANGED, IDC_EDIT_THUMBNAIL_LIST, &CPDFEditDialog::OnItemChanged)
	ON_NOTIFY(NM_CUSTOMDRAW, IDC_EDIT_THUMBNAIL_LIST, &CPDFEditDialog::OnCustomDraw)
	ON_WM_MOUSEMOVE()
	ON_WM_LBUTTONUP()
	ON_WM_CAPTURECHANGED()
	ON_WM_CANCELMODE()
	ON_WM_TIMER()
END_MESSAGE_MAP()

CPDFEditDialog::CPDFEditDialog(fz_context* ctx, fz_document* doc, const CString& filePath,
	const std::vector<char>& password, CWnd* pParent)
	: CDialogEx(IDD_PDF_EDIT_DIALOG, pParent)
	, m_ctx(ctx)
	, m_doc(doc)
	, m_filePath(filePath)
	, m_password(password)
	, m_totalPages(0)
	, m_originalTotalPages(0)
	, m_isDragging(false)
	, m_dragIndex(-1)
	, m_dropIndex(-1)
	, m_lastDropIndex(-1)
	, m_pDragImage(nullptr)
	, m_autoScrollSpeed(0)
	, m_draggedPageOriginalPos(-1)
	, m_thumbnailUseTick(0)
{
	if (m_ctx && m_doc)
	{
		int count = 0;
		fz_var(count);
		fz_try(m_ctx)
		{
			count = fz_count_pages(m_ctx, m_doc);
		}
		fz_catch(m_ctx)
		{
			count = 0;
		}
		m_totalPages = count;
		m_originalTotalPages = count;
	}
}

CPDFEditDialog::~CPDFEditDialog()
{
	if (m_pDragImage)
	{
		delete m_pDragImage;
		m_pDragImage = nullptr;
	}
	if (m_draggedPage.hThumbnail)
	{
		::DeleteObject(m_draggedPage.hThumbnail);
		m_draggedPage.hThumbnail = nullptr;
	}
	CleanupThumbnails();
	if (!m_password.empty())
		SecureZeroMemory(m_password.data(), m_password.size());
	for (auto& entry : m_importPasswords)
		if (!entry.second.empty())
			SecureZeroMemory(entry.second.data(), entry.second.size());
}

bool CPDFEditDialog::IsCurrentSourceFile(const CString& sourceFile) const
{
	if (sourceFile.IsEmpty() || m_filePath.IsEmpty())
		return false;
	return NormalizePathForCompare(sourceFile).CompareNoCase(NormalizePathForCompare(m_filePath)) == 0;
}

fz_document* CPDFEditDialog::OpenAuthenticatedSource(const CString& path)
{
	const std::vector<char>* password = &m_password;
	if (!IsCurrentSourceFile(path))
	{
		auto it = m_importPasswords.find(path);
		password = it == m_importPasswords.end() ? nullptr : &it->second;
	}

	const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
	char* utf8Path = nullptr;
	fz_document* source = nullptr;
	fz_var(utf8Path);
	fz_var(source);
	fz_try(m_ctx)
	{
		if (utf8Len <= 0)
			fz_throw(m_ctx, FZ_ERROR_GENERIC, "Invalid PDF path");
		utf8Path = static_cast<char*>(fz_malloc(m_ctx, static_cast<size_t>(utf8Len)));
		if (WideCharToMultiByte(CP_UTF8, 0, path, -1, utf8Path, utf8Len, nullptr, nullptr) <= 0)
			fz_throw(m_ctx, FZ_ERROR_GENERIC, "Invalid PDF path");

		source = fz_open_document(m_ctx, utf8Path);
		if (fz_needs_password(m_ctx, source))
		{
			if (!password || password->empty() ||
				!fz_authenticate_password(m_ctx, source, password->data()))
				fz_throw(m_ctx, FZ_ERROR_GENERIC, "PDF password is required");
		}
	}
	fz_always(m_ctx)
	{
		if (utf8Path)
			fz_free(m_ctx, utf8Path);
	}
	fz_catch(m_ctx)
	{
		if (source)
			fz_drop_document(m_ctx, source);
		fz_rethrow(m_ctx);
	}
	return source;
}

void CPDFEditDialog::DoDataExchange(CDataExchange* pDX)
{
	CDialogEx::DoDataExchange(pDX);
	DDX_Control(pDX, IDC_EDIT_THUMBNAIL_LIST, m_thumbnailList);
	DDX_Control(pDX, IDC_BTN_EDIT_PREVIEW, m_btnPreview);
	DDX_Control(pDX, IDC_BTN_EDIT_RESET, m_btnReset);
	DDX_Control(pDX, IDC_BTN_EDIT_UNDO, m_btnUndo);
	DDX_Control(pDX, IDC_BTN_EDIT_REDO, m_btnRedo);
	DDX_Control(pDX, IDC_BTN_EDIT_ADD_PDF, m_btnAddPDF);
	DDX_Control(pDX, IDC_BTN_EDIT_SELECT_ALL, m_btnSelectAll);
	DDX_Control(pDX, IDC_BTN_EDIT_INVERT_SEL, m_btnInvertSel);
	DDX_Control(pDX, IDC_BTN_EDIT_CLEAR_SEL, m_btnClearSel);
	DDX_Control(pDX, IDC_BTN_EDIT_EXPORT_IMG, m_btnExportImg);
	DDX_Control(pDX, IDC_BTN_EDIT_SAVE_SELECTED, m_btnSaveSelected);
	DDX_Control(pDX, IDC_BTN_EDIT_SAVE, m_btnSave);
	DDX_Control(pDX, IDC_STATIC_EDIT_INFO, m_staticInfo);
}

BOOL CPDFEditDialog::OnInitDialog()
{
	CDialogEx::OnInitDialog();

	// 设置对话框标题
	SetWindowText(_T("PDF编辑工具箱"));

	// 初始化缩略图列表
	InitializeThumbnailList();

	// 建立页面列表，缩略图按需生成。
	LoadAllThumbnails();
	RecordEditState();
	SetTimer(TIMER_VISIBLE_THUMBNAILS, 180, NULL);

	// 更新信息栏与选页按钮状态
	UpdateInfoBar();

	if (m_autoOpenSelectSave)
	{
		PostMessage(WM_EDIT_AUTO_OPEN_SELECT_SAVE, 0, 0);
	}

	return TRUE;
}

BOOL CPDFEditDialog::PreTranslateMessage(MSG* pMsg)
{
	if (!m_isDragging &&
		m_thumbnailList.GetSafeHwnd() &&
		pMsg->hwnd == m_thumbnailList.GetSafeHwnd() &&
		(pMsg->message == WM_LBUTTONDOWN || pMsg->message == WM_LBUTTONDBLCLK))
	{
		CPoint pt(static_cast<short>(LOWORD(pMsg->lParam)),
			static_cast<short>(HIWORD(pMsg->lParam)));
		LVHITTESTINFO hitInfo = { 0 };
		hitInfo.pt = pt;
		const int hitItem = m_thumbnailList.HitTest(&hitInfo);
		if (hitItem >= 0 && HitPageCheckbox(hitItem, pt))
		{
			m_thumbnailList.SetFocus();
			const UINT curState = m_thumbnailList.GetItemState(hitItem, LVIS_SELECTED);
			const UINT newState = (curState & LVIS_SELECTED) ? 0 : LVIS_SELECTED;
			m_thumbnailList.SetItemState(hitItem, newState | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
			CRect itemRect;
			if (m_thumbnailList.GetItemRect(hitItem, &itemRect, LVIR_BOUNDS))
				m_thumbnailList.InvalidateRect(&itemRect, FALSE);
			UpdateInfoBar();
			return TRUE;
		}
	}

	if (pMsg->message == WM_KEYDOWN)
	{
		if (m_isDragging)
		{
			if (pMsg->wParam == VK_ESCAPE)
			{
				CancelDragOperation();
				return TRUE;
			}
			return CDialogEx::PreTranslateMessage(pMsg);
		}
		if (pMsg->wParam == VK_DELETE && m_thumbnailList.GetSelectedCount() > 0)
		{
			DeleteSelectedPages();
			return TRUE;
		}
		if ((GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000))
		{
			if (pMsg->wParam == 'A')
			{
				OnBnClickedBtnSelectAll();
				return TRUE;
			}
			if (pMsg->wParam == 'Z')
			{
				if (GetKeyState(VK_SHIFT) & 0x8000)
					OnBnClickedBtnRedo();
				else
					OnBnClickedBtnUndo();
				return TRUE;
			}
			if (pMsg->wParam == 'Y')
			{
				OnBnClickedBtnRedo();
				return TRUE;
			}
		}
	}
	return CDialogEx::PreTranslateMessage(pMsg);
}

void CPDFEditDialog::UpdateHistoryButtons()
{
	if (m_btnUndo.GetSafeHwnd())
		m_btnUndo.EnableWindow(m_historyIndex > 0);
	if (m_btnRedo.GetSafeHwnd())
		m_btnRedo.EnableWindow(m_historyIndex + 1 < m_history.size());
}

void CPDFEditDialog::RecordEditState()
{
	EditState state;
	state.totalPages = m_totalPages;
	state.pages = m_pages;
	for (auto& page : state.pages)
	{
		page.hThumbnail = nullptr;
		page.isDragging = false;
	}

	if (!m_history.empty())
	{
		const EditState& current = m_history[m_historyIndex];
		bool same = current.totalPages == state.totalPages && current.pages.size() == state.pages.size();
		for (size_t i = 0; same && i < state.pages.size(); ++i)
		{
			const PageInfo& a = current.pages[i];
			const PageInfo& b = state.pages[i];
			same = a.originalIndex == b.originalIndex && a.isDeleted == b.isDeleted &&
				a.sourceFile == b.sourceFile && a.sourcePageIndex == b.sourcePageIndex &&
				a.rotationAngle == b.rotationAngle;
		}
		if (same)
			return;
		m_history.erase(m_history.begin() + m_historyIndex + 1, m_history.end());
	}

	m_history.push_back(std::move(state));
	if (m_history.size() > HISTORY_LIMIT)
		m_history.erase(m_history.begin());
	m_historyIndex = m_history.size() - 1;
	UpdateHistoryButtons();
}

void CPDFEditDialog::RestoreEditState(size_t index)
{
	for (auto& page : m_pages)
	{
		if (page.hThumbnail)
			::DeleteObject(page.hThumbnail);
	}
	m_pages = m_history[index].pages;
	m_totalPages = m_history[index].totalPages;
	m_historyIndex = index;
	RefreshThumbnailList();
	UpdateHistoryButtons();
}

void CPDFEditDialog::OnBnClickedBtnUndo()
{
	if (m_historyIndex > 0)
		RestoreEditState(m_historyIndex - 1);
}

void CPDFEditDialog::OnBnClickedBtnRedo()
{
	if (m_historyIndex + 1 < m_history.size())
		RestoreEditState(m_historyIndex + 1);
}

void CPDFEditDialog::InitializeThumbnailList()
{
	// 设置列表控件样式为大图标，支持多选
	m_thumbnailList.ModifyStyle(LVS_SINGLESEL, LVS_ICON | LVS_SHOWSELALWAYS);

	// 创建页面缩略图列表
	ResetThumbnailImageList();

	// 设置列表背景色为浅灰色，现代化视觉效果
	m_thumbnailList.SetBkColor(RGB(248, 248, 248));
	m_thumbnailList.SetTextBkColor(RGB(248, 248, 248));
	m_thumbnailList.SetTextColor(RGB(50, 50, 50));

	m_thumbnailList.SetIconSpacing(CSize(250, 340));
}

void CPDFEditDialog::LayoutThumbnailItems()
{
	CRect client;
	m_thumbnailList.GetClientRect(&client);
	const int edgeMargin = 8;
	const int minimumGap = 30;
	const int cellWidth = THUMBNAIL_WIDTH + minimumGap;
	int usableWidth = max(cellWidth, client.Width() - GetSystemMetrics(SM_CXVSCROLL));
	int columns = max(1, (usableWidth - edgeMargin * 2 + minimumGap) / cellWidth);
	int spacing = cellWidth;
	if (columns > 1)
		spacing = (usableWidth - edgeMargin * 2 - THUMBNAIL_WIDTH) / (columns - 1);
	for (int item = 0; item < m_thumbnailList.GetItemCount(); ++item)
		m_thumbnailList.SetItemPosition(item,
			CPoint(edgeMargin + (item % columns) * spacing, (item / columns) * 340));
}

void CPDFEditDialog::ResetThumbnailImageList()
{
	if (m_thumbnailList.GetSafeHwnd())
		m_thumbnailList.SetImageList(nullptr, LVSIL_NORMAL);
	if (m_imageList.GetSafeHandle())
		m_imageList.DeleteImageList();
	m_thumbnailSlots.clear();
	m_thumbnailUseTick = 0;

	m_imageList.Create(THUMBNAIL_WIDTH, THUMBNAIL_ACTION_HEIGHT, ILC_COLOR24 | ILC_MASK, 1, 16);
	if (m_thumbnailList.GetSafeHwnd())
		m_thumbnailList.SetImageList(&m_imageList, LVSIL_NORMAL);
	HBITMAP hPlaceholder = CreatePlaceholderBitmap();
	if (hPlaceholder)
	{
		HBITMAP hActionBitmap = CreateActionThumbnail(hPlaceholder, 0, 0);
		if (hActionBitmap)
		{
			CBitmap actionBitmap;
			actionBitmap.Attach(hActionBitmap);
			m_imageList.Add(&actionBitmap, (CBitmap*)nullptr);
			actionBitmap.Detach();
			::DeleteObject(hActionBitmap);
		}
		::DeleteObject(hPlaceholder);
	}
	if (m_imageList.GetImageCount() > 0)
		m_thumbnailSlots.resize(static_cast<size_t>(m_imageList.GetImageCount()));
}

HBITMAP CPDFEditDialog::CreateActionThumbnail(HBITMAP hThumbnail, int currentPos, int originalPos)
{
	::GdiFlush();
	CClientDC dc(this);
	CDC bitmapDC;
	if (!bitmapDC.CreateCompatibleDC(&dc))
		return nullptr;
	BITMAPINFO resultInfo = { 0 };
	resultInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	resultInfo.bmiHeader.biWidth = THUMBNAIL_WIDTH;
	resultInfo.bmiHeader.biHeight = -THUMBNAIL_ACTION_HEIGHT;
	resultInfo.bmiHeader.biPlanes = 1;
	resultInfo.bmiHeader.biBitCount = 24;
	resultInfo.bmiHeader.biCompression = BI_RGB;
	void* resultBits = nullptr;
	HBITMAP hResult = ::CreateDIBSection(dc.GetSafeHdc(), &resultInfo, DIB_RGB_COLORS,
		&resultBits, nullptr, 0);
	if (!hResult || !resultBits)
	{
		if (hResult)
			::DeleteObject(hResult);
		return nullptr;
	}
	HBITMAP hOldBitmap = (HBITMAP)bitmapDC.SelectObject(hResult);
	const int resultStride = (THUMBNAIL_WIDTH * 3 + 3) & ~3;
	std::fill_n(static_cast<BYTE*>(resultBits), resultStride * THUMBNAIL_ACTION_HEIGHT,
		static_cast<BYTE>(248));
	BITMAP sourceInfo = { 0 };
	::GetObject(hThumbnail, sizeof(sourceInfo), &sourceInfo);
	int copyWidth = min(THUMBNAIL_WIDTH, sourceInfo.bmWidth);
	int copyHeight = min(THUMBNAIL_HEIGHT, sourceInfo.bmHeight);
	if (copyWidth > 0 && copyHeight > 0)
	{
		BITMAPINFO sourceFormat = { 0 };
		sourceFormat.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		sourceFormat.bmiHeader.biWidth = sourceInfo.bmWidth;
		sourceFormat.bmiHeader.biHeight = -sourceInfo.bmHeight;
		sourceFormat.bmiHeader.biPlanes = 1;
		sourceFormat.bmiHeader.biBitCount = 24;
		sourceFormat.bmiHeader.biCompression = BI_RGB;
		int sourceStride = (sourceInfo.bmWidth * 3 + 3) & ~3;
		std::vector<BYTE> sourceBits(sourceStride * sourceInfo.bmHeight);
		if (::GetDIBits(dc.GetSafeHdc(), hThumbnail, 0, sourceInfo.bmHeight,
			sourceBits.data(), &sourceFormat, DIB_RGB_COLORS) == sourceInfo.bmHeight)
		{
			int sourceX = (sourceInfo.bmWidth - copyWidth) / 2;
			int sourceY = (sourceInfo.bmHeight - copyHeight) / 2;
			int destX = (THUMBNAIL_WIDTH - copyWidth) / 2;
			int destY = (THUMBNAIL_HEIGHT - copyHeight) / 2;
			for (int y = 0; y < copyHeight; ++y)
			{
				const BYTE* sourceRow = sourceBits.data() + (sourceY + y) * sourceStride + sourceX * 3;
				BYTE* destRow = static_cast<BYTE*>(resultBits) + (destY + y) * resultStride + destX * 3;
				std::copy_n(sourceRow, copyWidth * 3, destRow);
			}
		}
		else
		{
			CDC sourceDC;
			if (sourceDC.CreateCompatibleDC(&dc))
			{
				HBITMAP hOldSource = (HBITMAP)sourceDC.SelectObject(hThumbnail);
				bitmapDC.BitBlt((THUMBNAIL_WIDTH - copyWidth) / 2,
					(THUMBNAIL_HEIGHT - copyHeight) / 2,
					copyWidth, copyHeight, &sourceDC,
					(sourceInfo.bmWidth - copyWidth) / 2,
					(sourceInfo.bmHeight - copyHeight) / 2, SRCCOPY);
				sourceDC.SelectObject(hOldSource);
			}
		}
	}

	if (currentPos > 0)
	{
		CBrush badgeBrush(RGB(33, 150, 243));
		CPen* oldPen = (CPen*)bitmapDC.SelectStockObject(NULL_PEN);
		CBrush* oldBrush = bitmapDC.SelectObject(&badgeBrush);
		bitmapDC.Ellipse(10, 10, 38, 38);
		bitmapDC.SelectObject(oldBrush);
		bitmapDC.SelectObject(oldPen);
		bitmapDC.FillSolidRect(4, THUMBNAIL_HEIGHT - 30,
			THUMBNAIL_WIDTH - 8, 26, RGB(50, 50, 50));
		CFont badgeFont;
		badgeFont.CreateFont(-14, 0, 0, 0, FW_BOLD, FALSE, FALSE, 0,
			DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, _T("Arial"));
		CFont* oldFont = bitmapDC.SelectObject(&badgeFont);
		bitmapDC.SetBkMode(TRANSPARENT);
		bitmapDC.SetTextColor(RGB(255, 255, 255));
		CString pageText;
		pageText.Format(_T("%d"), currentPos);
		CRect badgeRect(10, 10, 38, 38);
		bitmapDC.DrawText(pageText, &badgeRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		pageText.Format(_T("%d"), originalPos);
		CRect footerRect(4, THUMBNAIL_HEIGHT - 30,
			THUMBNAIL_WIDTH - 4, THUMBNAIL_HEIGHT - 4);
		bitmapDC.DrawText(pageText, &footerRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
		bitmapDC.SelectObject(oldFont);
	}

	::GdiFlush();
	DrawPageActionButtons(static_cast<BYTE*>(resultBits), resultStride);
	bitmapDC.SelectObject(hOldBitmap);
	return hResult;
}

int CPDFEditDialog::GetPageIndex(int displayIndex) const
{
	for (size_t i = 0; i < m_pages.size(); ++i)
	{
		if (!m_pages[i].isDeleted && m_pages[i].displayIndex == displayIndex)
			return static_cast<int>(i);
	}
	return -1;
}

int CPDFEditDialog::HitPageAction(int displayIndex, CPoint point)
{
	if (displayIndex < 0)
		return -1;
	CRect icon;
	if (!m_thumbnailList.GetItemRect(displayIndex, &icon, LVIR_ICON))
		return -1;
	int x = point.x - icon.left;
	int y = point.y - icon.top;
	CPoint localPoint(x, y);
	for (int action = 0; action < 2; ++action)
	{
		if (PAGE_ACTION_BUTTONS[action].PtInRect(localPoint))
			return action;
	}
	return -1;
}

bool CPDFEditDialog::HitPageCheckbox(int displayIndex, CPoint point) const
{
	if (displayIndex < 0 || !m_thumbnailList.GetSafeHwnd())
		return false;
	CRect icon;
	if (!m_thumbnailList.GetItemRect(displayIndex, &icon, LVIR_ICON))
		return false;
	const CPoint localPoint(point.x - icon.left, point.y - icon.top);
	return PAGE_CHECKBOX_HIT_RECT.PtInRect(localPoint) != FALSE;
}

std::vector<int> CPDFEditDialog::GetSelectedDisplayIndices() const
{
	std::vector<int> selectedIndices;
	if (!m_thumbnailList.GetSafeHwnd())
		return selectedIndices;
	POSITION pos = m_thumbnailList.GetFirstSelectedItemPosition();
	while (pos)
	{
		selectedIndices.push_back(m_thumbnailList.GetNextSelectedItem(pos));
	}
	std::sort(selectedIndices.begin(), selectedIndices.end());
	return selectedIndices;
}

void CPDFEditDialog::ApplySelectedDisplayIndices(const std::vector<int>& displayIndices)
{
	if (!m_thumbnailList.GetSafeHwnd())
		return;
	const int itemCount = m_thumbnailList.GetItemCount();
	m_batchSelecting = true;
	m_thumbnailList.SetRedraw(FALSE);
	m_thumbnailList.SetItemState(-1, 0, LVIS_SELECTED);
	for (int idx : displayIndices)
	{
		if (idx >= 0 && idx < itemCount)
			m_thumbnailList.SetItemState(idx, LVIS_SELECTED, LVIS_SELECTED);
	}
	m_thumbnailList.SetRedraw(TRUE);
	m_batchSelecting = false;
	m_thumbnailList.Invalidate(FALSE);
	UpdateInfoBar();
}

void CPDFEditDialog::RotatePage(int displayIndex, int angle)
{
	int pageIndex = GetPageIndex(displayIndex);
	if (pageIndex < 0)
		return;
	PageInfo& page = m_pages[pageIndex];
	int newAngle = (page.rotationAngle + angle + 360) % 360;
	if (newAngle == page.rotationAngle)
		return;

	LVITEM item = { 0 };
	item.mask = LVIF_IMAGE;
	item.iItem = displayIndex;
	if (!m_thumbnailList.GetItem(&item))
		return;

	HBITMAP hNewThumbnail = IsCurrentSourceFile(page.sourceFile) ?
		RenderThumbnail(page.sourcePageIndex, displayIndex + 1, page.originalIndex + 1, newAngle) :
		RenderThumbnailFromSource(page.sourceFile, page.sourcePageIndex,
			displayIndex + 1, page.originalIndex + 1, newAngle);
	if (!hNewThumbnail)
		return;
	HBITMAP hActionBitmap = CreateActionThumbnail(hNewThumbnail,
		displayIndex + 1, page.originalIndex + 1);
	if (!hActionBitmap)
	{
		::DeleteObject(hNewThumbnail);
		return;
	}

	CBitmap actionBitmap;
	actionBitmap.Attach(hActionBitmap);
	bool updated = item.iImage > 0 && item.iImage < m_imageList.GetImageCount() &&
		m_imageList.Replace(item.iImage, &actionBitmap, nullptr) != FALSE;
	actionBitmap.Detach();
	if (updated && static_cast<size_t>(item.iImage) < m_thumbnailSlots.size())
	{
		m_thumbnailSlots[item.iImage].displayIndex = displayIndex;
		m_thumbnailSlots[item.iImage].lastUsed = ++m_thumbnailUseTick;
	}
	if (!updated)
	{
		std::vector<PageInfo*> visiblePages;
		visiblePages.reserve(m_pages.size());
		for (auto& p : m_pages)
		{
			if (!p.isDeleted)
				visiblePages.push_back(&p);
		}
		int imageIndex = AcquireThumbnailImageSlot(
			displayIndex, hActionBitmap, displayIndex, displayIndex, visiblePages);
		if (imageIndex > 0)
		{
			item.iImage = imageIndex;
			updated = m_thumbnailList.SetItem(&item) != FALSE;
			if (!updated && static_cast<size_t>(imageIndex) < m_thumbnailSlots.size())
				m_thumbnailSlots[imageIndex].displayIndex = -1;
		}
	}
	::DeleteObject(hActionBitmap);
	if (!updated)
	{
		::DeleteObject(hNewThumbnail);
		return;
	}
	if (page.hThumbnail)
		::DeleteObject(page.hThumbnail);
	page.hThumbnail = hNewThumbnail;
	page.rotationAngle = newAngle;
	CRect icon;
	if (m_thumbnailList.GetItemRect(displayIndex, &icon, LVIR_ICON))
		m_thumbnailList.InvalidateRect(&icon, FALSE);
	RecordEditState();
}

void CPDFEditDialog::LoadAllThumbnails()
{
	if (!m_ctx || !m_doc || m_totalPages <= 0)
		return;

	// 初始化页面数组
	m_pages.clear();
	m_pages.reserve(m_totalPages);

	for (int i = 0; i < m_totalPages; i++)
	{
		PageInfo page(i);
		page.displayIndex = i;
		page.sourceFile = m_filePath;      // 设置源文件路径
		page.sourcePageIndex = i;          // 源文件中的页码

		m_pages.push_back(page);
		m_thumbnailList.InsertItem(i, _T(""), 0);
	}

	// 保存原始状态（用于重置）- 深拷贝HBITMAP以避免内存泄漏
	m_originalPages.clear();
	m_originalPages.reserve(m_pages.size());
	for (const auto& page : m_pages)
	{
		PageInfo originalPage = page;
		// 深拷贝HBITMAP
		if (page.hThumbnail)
		{
			originalPage.hThumbnail = (HBITMAP)::CopyImage(page.hThumbnail, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
		}
		m_originalPages.push_back(originalPage);
	}

	// 保存原始总页数
	m_originalTotalPages = m_totalPages;
	LayoutThumbnailItems();
	RenderVisibleThumbnails();
}

HBITMAP CPDFEditDialog::RenderPageCardBitmap(fz_document* doc, int pageIndex, int rotationAngle)
{
	if (!m_ctx || !doc || pageIndex < 0)
		return nullptr;

	fz_page* page = nullptr;
	fz_pixmap* pixmap = nullptr;
	fz_var(page);
	fz_var(pixmap);

	fz_try(m_ctx)
	{
		const int docPageCount = fz_count_pages(m_ctx, doc);
		if (pageIndex >= docPageCount)
			fz_throw(m_ctx, FZ_ERROR_GENERIC, "页码超出范围");

		page = fz_load_page(m_ctx, doc, pageIndex);
		fz_rect bounds = fz_bound_page(m_ctx, page);

		float pageWidth = bounds.x1 - bounds.x0;
		float pageHeight = bounds.y1 - bounds.y0;
		if (pageWidth <= 0.0f || pageHeight <= 0.0f)
			fz_throw(m_ctx, FZ_ERROR_GENERIC, "无效的页面尺寸");

		const int normalizedAngle = ((rotationAngle % 360) + 360) % 360;
		if (normalizedAngle == 90 || normalizedAngle == 270)
			std::swap(pageWidth, pageHeight);

		const float scale = min(212.0f / pageWidth, 232.0f / pageHeight);
		fz_matrix ctm = fz_pre_rotate(fz_scale(scale, scale), static_cast<float>(normalizedAngle));
		pixmap = fz_new_pixmap_from_page(m_ctx, page, ctm, fz_device_bgr(m_ctx), 0);
	}
	fz_always(m_ctx)
	{
		if (page)
		{
			fz_drop_page(m_ctx, page);
			page = nullptr;
		}
	}
	fz_catch(m_ctx)
	{
		if (pixmap)
		{
			fz_drop_pixmap(m_ctx, pixmap);
			pixmap = nullptr;
		}
		return nullptr;
	}

	if (!pixmap)
		return nullptr;

	const int width = fz_pixmap_width(m_ctx, pixmap);
	const int height = fz_pixmap_height(m_ctx, pixmap);
	const int stride = fz_pixmap_stride(m_ctx, pixmap);
	const int components = fz_pixmap_components(m_ctx, pixmap);
	const unsigned char* samples = fz_pixmap_samples(m_ctx, pixmap);

	const int FIXED_WIDTH = THUMBNAIL_WIDTH;
	const int FIXED_HEIGHT = THUMBNAIL_HEIGHT;
	BITMAPINFO bmi = { 0 };
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = FIXED_WIDTH;
	bmi.bmiHeader.biHeight = -FIXED_HEIGHT;  // 负值表示自顶向下
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 24;
	bmi.bmiHeader.biCompression = BI_RGB;

	HDC hdc = ::GetDC(NULL);
	if (!hdc)
	{
		fz_drop_pixmap(m_ctx, pixmap);
		return nullptr;
	}

	void* pBits = nullptr;
	HBITMAP hBitmap = ::CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &pBits, nullptr, 0);
	if (!hBitmap || !pBits)
	{
		if (hBitmap)
			::DeleteObject(hBitmap);
		::ReleaseDC(NULL, hdc);
		fz_drop_pixmap(m_ctx, pixmap);
		return nullptr;
	}

	unsigned char* dest = static_cast<unsigned char*>(pBits);
	const int destStride = ((FIXED_WIDTH * 3 + 3) & ~3);

	// 第1步：浅灰色背景（匹配列表底色）
	std::fill_n(dest, destStride * FIXED_HEIGHT, static_cast<unsigned char>(248));

	// 第2步：白色卡片背景（留出边距）
	const int cardMargin = 4;
	for (int y = cardMargin; y < FIXED_HEIGHT - cardMargin; ++y)
	{
		unsigned char* row = dest + y * destStride + cardMargin * 3;
		std::fill_n(row, (FIXED_WIDTH - cardMargin * 2) * 3, static_cast<unsigned char>(255));
	}

	// 第3步：将页面内容居中拷贝进卡片（MuPDF 已直接输出 BGR）
	if (samples && width > 0 && height > 0 && components >= 3)
	{
		const int contentAreaWidth = FIXED_WIDTH - cardMargin * 2;
		const int contentAreaHeight = FIXED_HEIGHT - cardMargin * 2;
		const int xOffset = max(cardMargin, cardMargin + (contentAreaWidth - width) / 2);
		const int yOffset = max(cardMargin, cardMargin + (contentAreaHeight - height) / 2);
		const int copyWidth = min(width, FIXED_WIDTH - cardMargin - xOffset);
		const int copyHeight = min(height, FIXED_HEIGHT - cardMargin - yOffset);

		for (int y = 0; y < copyHeight; ++y)
		{
			const unsigned char* src = samples + y * stride;
			unsigned char* destRow = dest + (y + yOffset) * destStride + xOffset * 3;
			if (components == 3)
			{
				std::memcpy(destRow, src, static_cast<size_t>(copyWidth) * 3);
			}
			else
			{
				for (int x = 0; x < copyWidth; ++x)
				{
					destRow[x * 3 + 0] = src[x * components + 0];
					destRow[x * 3 + 1] = src[x * components + 1];
					destRow[x * 3 + 2] = src[x * components + 2];
				}
			}
		}
	}

	fz_drop_pixmap(m_ctx, pixmap);
	pixmap = nullptr;

	// 第4步：绘制卡片边框（限定 Gdiplus::Graphics 作用域，避免在选出位图时仍绑定 HDC）
	HDC memDC = ::CreateCompatibleDC(hdc);
	if (memDC)
	{
		HBITMAP hOldBitmap = static_cast<HBITMAP>(::SelectObject(memDC, hBitmap));
		{
			Gdiplus::Graphics graphics(memDC);
			graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
			Gdiplus::RectF cardRect(
				static_cast<Gdiplus::REAL>(cardMargin),
				static_cast<Gdiplus::REAL>(cardMargin),
				static_cast<Gdiplus::REAL>(FIXED_WIDTH - cardMargin * 2),
				static_cast<Gdiplus::REAL>(FIXED_HEIGHT - cardMargin * 2));
			Gdiplus::Pen borderPen(Gdiplus::Color(255, 220, 220, 220), 2.0f);
			graphics.DrawRectangle(&borderPen, cardRect);
		}
		::SelectObject(memDC, hOldBitmap);
		::DeleteDC(memDC);
	}
	::ReleaseDC(NULL, hdc);

	return hBitmap;
}

HBITMAP CPDFEditDialog::RenderThumbnail(int pageNumber, int currentPos, int originalPos, int rotationAngle)
{
	if (!m_ctx || pageNumber < 0 || pageNumber >= m_originalTotalPages)
		return nullptr;

	if (!m_doc)
	{
		if (m_filePath.IsEmpty())
			return nullptr;
		return RenderThumbnailFromSource(m_filePath, pageNumber, currentPos, originalPos, rotationAngle);
	}

	return RenderPageCardBitmap(m_doc, pageNumber, rotationAngle);
}

// 从源文件渲染缩略图（用于导入的PDF页面和图片页面）
HBITMAP CPDFEditDialog::RenderThumbnailFromSource(const CString& sourceFile, int pageIndex, int currentPos, int originalPos, int rotationAngle)
{
	UNREFERENCED_PARAMETER(currentPos);
	UNREFERENCED_PARAMETER(originalPos);
	if (!m_ctx || sourceFile.IsEmpty() || pageIndex < 0)
		return nullptr;

	if (IsCurrentSourceFile(sourceFile) && m_doc)
		return RenderPageCardBitmap(m_doc, pageIndex, rotationAngle);

	fz_document* sourceDoc = nullptr;
	fz_var(sourceDoc);
	HBITMAP hBitmap = nullptr;

	fz_try(m_ctx)
	{
		sourceDoc = OpenAuthenticatedSource(sourceFile);
		if (!sourceDoc)
			fz_throw(m_ctx, FZ_ERROR_GENERIC, "无法打开源文件");
	}
	fz_catch(m_ctx)
	{
		if (sourceDoc)
			fz_drop_document(m_ctx, sourceDoc);
		return nullptr;
	}

	hBitmap = RenderPageCardBitmap(sourceDoc, pageIndex, rotationAngle);
	fz_drop_document(m_ctx, sourceDoc);
	return hBitmap;
}

// 渲染预览位图（较大尺寸）
HBITMAP CPDFEditDialog::RenderPreviewBitmap(const CString& sourceFile, int pageIndex, int rotationAngle)
{
	if (!m_ctx || sourceFile.IsEmpty() || pageIndex < 0)
		return nullptr;

	const bool useCurrentDoc = IsCurrentSourceFile(sourceFile) && m_doc != nullptr;
	fz_document* sourceDoc = useCurrentDoc ? m_doc : nullptr;
	fz_page* page = nullptr;
	fz_pixmap* pix = nullptr;
	fz_var(sourceDoc);
	fz_var(page);
	fz_var(pix);

	fz_try(m_ctx)
	{
		if (!useCurrentDoc)
		{
			sourceDoc = OpenAuthenticatedSource(sourceFile);
			if (!sourceDoc)
				fz_throw(m_ctx, FZ_ERROR_GENERIC, "无法打开源文件");
		}

		const int pageCount = fz_count_pages(m_ctx, sourceDoc);
		if (pageIndex >= pageCount)
			fz_throw(m_ctx, FZ_ERROR_GENERIC, "页码超出范围");

		page = fz_load_page(m_ctx, sourceDoc, pageIndex);
		fz_rect bounds = fz_bound_page(m_ctx, page);

		float pageWidth = bounds.x1 - bounds.x0;
		float pageHeight = bounds.y1 - bounds.y0;
		if (pageWidth <= 0.0f || pageHeight <= 0.0f)
			fz_throw(m_ctx, FZ_ERROR_GENERIC, "无效的页面尺寸");

		const int normalizedAngle = ((rotationAngle % 360) + 360) % 360;
		if (normalizedAngle == 90 || normalizedAngle == 270)
			std::swap(pageWidth, pageHeight);

		// 同时限制最大宽高，防止细长页面预览触发 OOM
		const float maxWidth = 600.0f;
		const float maxHeight = 900.0f;
		const float scale = min(maxWidth / pageWidth, maxHeight / pageHeight);

		fz_matrix ctm = fz_pre_rotate(fz_scale(scale, scale), static_cast<float>(normalizedAngle));
		pix = fz_new_pixmap_from_page(m_ctx, page, ctm, fz_device_bgr(m_ctx), 0);
	}
	fz_always(m_ctx)
	{
		if (page)
		{
			fz_drop_page(m_ctx, page);
			page = nullptr;
		}
		if (!useCurrentDoc && sourceDoc)
		{
			fz_drop_document(m_ctx, sourceDoc);
			sourceDoc = nullptr;
		}
	}
	fz_catch(m_ctx)
	{
		if (pix)
		{
			fz_drop_pixmap(m_ctx, pix);
			pix = nullptr;
		}
		return nullptr;
	}

	if (!pix)
		return nullptr;

	const int width = fz_pixmap_width(m_ctx, pix);
	const int height = fz_pixmap_height(m_ctx, pix);
	const int stride = fz_pixmap_stride(m_ctx, pix);
	const int components = fz_pixmap_components(m_ctx, pix);
	const unsigned char* samples = fz_pixmap_samples(m_ctx, pix);

	HBITMAP hBitmap = nullptr;
	HDC hdc = ::GetDC(NULL);
	if (hdc && width > 0 && height > 0 && samples && components >= 3)
	{
		BITMAPINFO bmi = { 0 };
		bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
		bmi.bmiHeader.biWidth = width;
		bmi.bmiHeader.biHeight = -height;  // 负值表示从上到下
		bmi.bmiHeader.biPlanes = 1;
		bmi.bmiHeader.biBitCount = 24;
		bmi.bmiHeader.biCompression = BI_RGB;

		void* pBits = nullptr;
		hBitmap = ::CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &pBits, NULL, 0);
		if (hBitmap && pBits)
		{
			unsigned char* dest = static_cast<unsigned char*>(pBits);
			const int destStride = (width * 3 + 3) & ~3;
			for (int y = 0; y < height; ++y)
			{
				const unsigned char* src = samples + y * stride;
				unsigned char* destPixel = dest + y * destStride;
				if (components == 3)
				{
					std::memcpy(destPixel, src, static_cast<size_t>(width) * 3);
				}
				else
				{
					for (int x = 0; x < width; ++x)
					{
						destPixel[0] = src[x * components + 0];
						destPixel[1] = src[x * components + 1];
						destPixel[2] = src[x * components + 2];
						destPixel += 3;
					}
				}
			}
		}
		else if (hBitmap)
		{
			::DeleteObject(hBitmap);
			hBitmap = nullptr;
		}
	}
	if (hdc)
		::ReleaseDC(NULL, hdc);

	fz_drop_pixmap(m_ctx, pix);
	return hBitmap;
}

void CPDFEditDialog::RefreshThumbnailList()
{
	if (!m_thumbnailList.GetSafeHwnd())
		return;

	// LVS_ICON 模式下 GetTopIndex() 恒返回 0，需通过垂直滚动条像素位置保存与恢复视口
	const int savedScrollY = m_thumbnailList.GetScrollPos(SB_VERT);
	std::vector<int> selected;
	POSITION pos = m_thumbnailList.GetFirstSelectedItemPosition();
	while (pos)
		selected.push_back(m_thumbnailList.GetNextSelectedItem(pos));

	m_thumbnailList.SetRedraw(FALSE);
	m_thumbnailList.DeleteAllItems();
	ResetThumbnailImageList();
	int displayIndex = 0;
	for (auto& page : m_pages)
	{
		if (page.hThumbnail)
		{
			::DeleteObject(page.hThumbnail);
			page.hThumbnail = nullptr;
		}
		if (page.isDeleted)
			continue;
		page.displayIndex = displayIndex;
		m_thumbnailList.InsertItem(displayIndex++, _T(""), 0);
	}
	LayoutThumbnailItems();
	for (int index : selected)
		if (index < displayIndex)
			m_thumbnailList.SetItemState(index, LVIS_SELECTED, LVIS_SELECTED);

	if (savedScrollY > 0 && displayIndex > 0)
	{
		CRect clientRect;
		m_thumbnailList.GetClientRect(&clientRect);
		CRect lastItemRect;
		int maxScrollY = savedScrollY;
		if (m_thumbnailList.GetItemRect(displayIndex - 1, &lastItemRect, LVIR_BOUNDS))
			maxScrollY = max(0, lastItemRect.bottom - clientRect.Height());
		const int targetScrollY = min(savedScrollY, maxScrollY);
		if (targetScrollY > 0)
			m_thumbnailList.Scroll(CSize(0, targetScrollY));
	}

	m_thumbnailList.SetRedraw(TRUE);
	m_thumbnailList.Invalidate(FALSE);
	RenderVisibleThumbnails();
	UpdateInfoBar();
}

int CPDFEditDialog::AcquireThumbnailImageSlot(int displayIndex, HBITMAP hActionBitmap,
	int firstVisible, int lastVisible, std::vector<PageInfo*>& visiblePages)
{
	if (!hActionBitmap || !m_imageList.GetSafeHandle())
		return -1;

	CBitmap actionBitmap;
	actionBitmap.Attach(hActionBitmap);

	int chosenSlot = -1;
	const int imageCount = m_imageList.GetImageCount();
	if (static_cast<int>(m_thumbnailSlots.size()) < imageCount)
		m_thumbnailSlots.resize(static_cast<size_t>(imageCount));

	// 1. 优先复用空闲槽位（槽位 0 固定为占位图）
	for (int slot = 1; slot < imageCount; ++slot)
	{
		if (m_thumbnailSlots[slot].displayIndex < 0)
		{
			if (m_imageList.Replace(slot, &actionBitmap, nullptr) != FALSE)
				chosenSlot = slot;
			break;
		}
	}

	// 2. 未达槽位上限时直接追加
	if (chosenSlot < 0 && imageCount <= THUMBNAIL_SLOT_LIMIT)
	{
		chosenSlot = m_imageList.Add(&actionBitmap, (CBitmap*)nullptr);
		if (chosenSlot >= 0 && static_cast<size_t>(chosenSlot) >= m_thumbnailSlots.size())
			m_thumbnailSlots.resize(static_cast<size_t>(chosenSlot) + 1);
	}

	// 3. 达到上限时 LRU 淘汰最久未用的屏幕外槽位，避免全量重建列表跳回首页
	if (chosenSlot < 0)
	{
		int evictSlot = -1;
		unsigned long long oldestTick = ULLONG_MAX;
		for (int slot = 1; slot < imageCount; ++slot)
		{
			const int ownerItem = m_thumbnailSlots[slot].displayIndex;
			if (ownerItem >= firstVisible && ownerItem <= lastVisible)
				continue;
			if (m_thumbnailSlots[slot].lastUsed < oldestTick)
			{
				oldestTick = m_thumbnailSlots[slot].lastUsed;
				evictSlot = slot;
			}
		}

		if (evictSlot > 0)
		{
			const int oldItem = m_thumbnailSlots[evictSlot].displayIndex;
			if (oldItem >= 0 && oldItem < m_thumbnailList.GetItemCount())
			{
				LVITEM oldState = { 0 };
				oldState.mask = LVIF_IMAGE;
				oldState.iItem = oldItem;
				if (m_thumbnailList.GetItem(&oldState) && oldState.iImage == evictSlot)
				{
					oldState.iImage = 0;
					m_thumbnailList.SetItem(&oldState);
				}
			}
			if (oldItem >= 0 && oldItem < static_cast<int>(visiblePages.size()))
			{
				PageInfo* oldPage = visiblePages[oldItem];
				if (oldPage && !oldPage->isDragging && oldPage->hThumbnail)
				{
					::DeleteObject(oldPage->hThumbnail);
					oldPage->hThumbnail = nullptr;
				}
			}
			m_thumbnailSlots[evictSlot].displayIndex = -1;
			if (m_imageList.Replace(evictSlot, &actionBitmap, nullptr) != FALSE)
				chosenSlot = evictSlot;
		}
	}

	// 4. 兜底：若屏幕极大导致同时可见超过上限，允许临时扩容
	if (chosenSlot < 0)
	{
		chosenSlot = m_imageList.Add(&actionBitmap, (CBitmap*)nullptr);
		if (chosenSlot >= 0 && static_cast<size_t>(chosenSlot) >= m_thumbnailSlots.size())
			m_thumbnailSlots.resize(static_cast<size_t>(chosenSlot) + 1);
	}

	actionBitmap.Detach();

	if (chosenSlot > 0 && static_cast<size_t>(chosenSlot) < m_thumbnailSlots.size())
	{
		m_thumbnailSlots[chosenSlot].displayIndex = displayIndex;
		m_thumbnailSlots[chosenSlot].lastUsed = ++m_thumbnailUseTick;
	}
	return chosenSlot;
}

void CPDFEditDialog::RenderVisibleThumbnails()
{
	if (!m_thumbnailList.GetSafeHwnd())
		return;

	std::vector<PageInfo*> visiblePages;
	visiblePages.reserve(m_pages.size());
	for (auto& page : m_pages)
		if (!page.isDeleted)
			visiblePages.push_back(&page);

	CRect clientRect;
	m_thumbnailList.GetClientRect(&clientRect);
	const int listItemCount = m_thumbnailList.GetItemCount();
	const int pageCount = static_cast<int>(visiblePages.size());
	const int itemCount = listItemCount < pageCount ? listItemCount : pageCount;
	if (itemCount <= 0)
		return;

	int firstVisible = 0;
	int end = itemCount;
	while (firstVisible < end)
	{
		const int middle = firstVisible + (end - firstVisible) / 2;
		CRect itemRect;
		if (!m_thumbnailList.GetItemRect(middle, &itemRect, LVIR_BOUNDS))
			return;
		if (itemRect.bottom <= clientRect.top)
			firstVisible = middle + 1;
		else
			end = middle;
	}

	// 先计算当前可见区间 [firstVisible, lastVisible]，确保 LRU 淘汰不会踢出可见页
	int lastVisible = firstVisible - 1;
	for (int item = firstVisible; item < itemCount; ++item)
	{
		CRect itemRect;
		if (!m_thumbnailList.GetItemRect(item, &itemRect, LVIR_BOUNDS))
			continue;
		if (itemRect.top >= clientRect.bottom)
			break;
		lastVisible = item;
	}

	for (int item = firstVisible; item <= lastVisible; ++item)
	{
		CRect itemRect;
		if (!m_thumbnailList.GetItemRect(item, &itemRect, LVIR_BOUNDS))
			continue;
		if (itemRect.right <= clientRect.left || itemRect.left >= clientRect.right ||
			itemRect.bottom <= clientRect.top)
			continue;

		LVITEM state = { 0 };
		state.mask = LVIF_IMAGE;
		state.iItem = item;
		if (!m_thumbnailList.GetItem(&state))
			continue;

		if (state.iImage > 0)
		{
			if (static_cast<size_t>(state.iImage) < m_thumbnailSlots.size())
				m_thumbnailSlots[state.iImage].lastUsed = ++m_thumbnailUseTick;
			continue;
		}

		PageInfo* page = visiblePages[item];
		if (page->isDragging)
			continue;
		if (!page->hThumbnail)
		{
			const int originalPos = page->originalIndex + 1;
			const int currentPos = item + 1;
			page->hThumbnail = IsCurrentSourceFile(page->sourceFile) ?
				RenderThumbnail(page->sourcePageIndex, currentPos, originalPos, page->rotationAngle) :
				RenderThumbnailFromSource(page->sourceFile, page->sourcePageIndex,
					currentPos, originalPos, page->rotationAngle);
		}
		if (page->hThumbnail)
		{
			HBITMAP hActionBitmap = CreateActionThumbnail(page->hThumbnail, item + 1,
				page->originalIndex + 1);
			if (hActionBitmap)
			{
				const int imageIndex = AcquireThumbnailImageSlot(item, hActionBitmap,
					firstVisible, lastVisible, visiblePages);
				::DeleteObject(hActionBitmap);
				if (imageIndex > 0)
				{
					state.iImage = imageIndex;
					m_thumbnailList.SetItem(&state);
				}
			}
		}
	}
}

void CPDFEditDialog::UpdateSelectionButtons()
{
	const int itemCount = m_thumbnailList.GetSafeHwnd() ? m_thumbnailList.GetItemCount() : 0;
	const UINT selectedCount = m_thumbnailList.GetSafeHwnd() ? m_thumbnailList.GetSelectedCount() : 0;

	if (m_btnSelectAll.GetSafeHwnd())
		m_btnSelectAll.EnableWindow(itemCount > 0 && selectedCount < static_cast<UINT>(itemCount));
	if (m_btnInvertSel.GetSafeHwnd())
		m_btnInvertSel.EnableWindow(itemCount > 0);
	if (m_btnClearSel.GetSafeHwnd())
		m_btnClearSel.EnableWindow(selectedCount > 0);
	if (m_btnSaveSelected.GetSafeHwnd())
	{
		m_btnSaveSelected.EnableWindow(itemCount > 0);
		CString btnText;
		if (selectedCount > 0)
			btnText.Format(_T("选择页面保存为新PDF (%u)"), selectedCount);
		else
			btnText = _T("选择页面保存为新PDF");
		CString curText;
		m_btnSaveSelected.GetWindowText(curText);
		if (curText != btnText)
			m_btnSaveSelected.SetWindowText(btnText);
	}
}

void CPDFEditDialog::UpdateInfoBar()
{
	// 计算未删除的页面数
	int activePages = 0;
	for (const auto& page : m_pages)
	{
		if (!page.isDeleted)
			activePages++;
	}

	const UINT selectedCount = m_thumbnailList.GetSafeHwnd() ? m_thumbnailList.GetSelectedCount() : 0;
	CString info;
	if (selectedCount > 0)
	{
		info.Format(_T("总页数: %d  当前页数: %d  已删除: %d  已勾选: %u 页（可点击下方“选择页面保存为新PDF”）"),
			m_totalPages, activePages, m_totalPages - activePages, selectedCount);
	}
	else
	{
		info.Format(_T("总页数: %d  当前页数: %d  已删除: %d  提示: 点击缩略图右上角方框可直接勾选多页"),
			m_totalPages, activePages, m_totalPages - activePages);
	}
	if (m_staticInfo.GetSafeHwnd())
		m_staticInfo.SetWindowText(info);
	UpdateSelectionButtons();
}

void CPDFEditDialog::OnBnClickedBtnSelectAll()
{
	if (!m_thumbnailList.GetSafeHwnd() || m_thumbnailList.GetItemCount() <= 0)
		return;
	m_batchSelecting = true;
	m_thumbnailList.SetRedraw(FALSE);
	m_thumbnailList.SetItemState(-1, LVIS_SELECTED, LVIS_SELECTED);
	m_thumbnailList.SetRedraw(TRUE);
	m_batchSelecting = false;
	m_thumbnailList.Invalidate(FALSE);
	UpdateInfoBar();
}

void CPDFEditDialog::OnBnClickedBtnInvertSel()
{
	if (!m_thumbnailList.GetSafeHwnd())
		return;
	const int itemCount = m_thumbnailList.GetItemCount();
	if (itemCount <= 0)
		return;
	m_batchSelecting = true;
	m_thumbnailList.SetRedraw(FALSE);
	for (int i = 0; i < itemCount; ++i)
	{
		const UINT state = m_thumbnailList.GetItemState(i, LVIS_SELECTED);
		m_thumbnailList.SetItemState(i, (state & LVIS_SELECTED) ? 0 : LVIS_SELECTED, LVIS_SELECTED);
	}
	m_thumbnailList.SetRedraw(TRUE);
	m_batchSelecting = false;
	m_thumbnailList.Invalidate(FALSE);
	UpdateInfoBar();
}

void CPDFEditDialog::OnBnClickedBtnClearSel()
{
	if (!m_thumbnailList.GetSafeHwnd() || m_thumbnailList.GetSelectedCount() == 0)
		return;
	m_batchSelecting = true;
	m_thumbnailList.SetRedraw(FALSE);
	m_thumbnailList.SetItemState(-1, 0, LVIS_SELECTED);
	m_thumbnailList.SetRedraw(TRUE);
	m_batchSelecting = false;
	m_thumbnailList.Invalidate(FALSE);
	UpdateInfoBar();
}

// ========== 拖拽辅助函数 ==========

// 计算插入索引（根据鼠标位置）
int CPDFEditDialog::CalculateInsertIndex(CPoint point)
{
	// 将屏幕坐标转换为ListView客户区坐标
	m_thumbnailList.ScreenToClient(&point);

	const int itemCount = m_thumbnailList.GetItemCount();
	if (itemCount <= 0)
		return 0;

	// 命中测试
	LVHITTESTINFO hitTest = { 0 };
	hitTest.pt = point;
	const int hitIndex = m_thumbnailList.HitTest(&hitTest);

	// 列表仍保留原位占位项，而 EndDragOperation 跳过 isDragging 后按剩余页计槽位，
	// 因此无论向前拖还是向后拖，让被拖页占据 hitIndex 位置对应的槽位恒等于 hitIndex。
	if (hitIndex >= 0)
		return hitIndex;

	CRect firstRect;
	if (m_thumbnailList.GetItemRect(0, &firstRect, LVIR_BOUNDS) &&
		(point.y < firstRect.top || (point.y <= firstRect.bottom && point.x < firstRect.left)))
	{
		return 0;
	}

	CRect lastRect;
	if (m_thumbnailList.GetItemRect(itemCount - 1, &lastRect, LVIR_BOUNDS) &&
		(point.y > lastRect.bottom || (point.y >= lastRect.top && point.x > lastRect.right)))
	{
		return itemCount - 1;
	}

	// 鼠标位于卡片间隙时保持上次有效落点，避免在间隙抖动跳到末尾
	if (m_lastDropIndex >= 0 && m_lastDropIndex < itemCount)
		return m_lastDropIndex;
	return (m_dragIndex >= 0 && m_dragIndex < itemCount) ? m_dragIndex : (itemCount - 1);
}

// 更新插入索引并刷新落点指示线
void CPDFEditDialog::UpdateInsertIndex(CPoint point)
{
	int newIndex = CalculateInsertIndex(point);

	int activeCount = 0;
	for (const auto& page : m_pages) {
		if (!page.isDeleted) activeCount++;
	}
	const int maxDropIndex = max(0, activeCount - 1);
	newIndex = max(0, min(newIndex, maxDropIndex));

	// 只在索引变化时更新，并局部重绘旧/新落点指示条
	if (newIndex != m_lastDropIndex) {
		const int oldDropIndex = m_dropIndex;
		m_dropIndex = newIndex;
		m_lastDropIndex = newIndex;

		CRect rect;
		if (oldDropIndex >= 0 && oldDropIndex < m_thumbnailList.GetItemCount() &&
			m_thumbnailList.GetItemRect(oldDropIndex, &rect, LVIR_BOUNDS))
		{
			m_thumbnailList.InvalidateRect(&rect, FALSE);
		}
		if (newIndex >= 0 && newIndex < m_thumbnailList.GetItemCount() &&
			m_thumbnailList.GetItemRect(newIndex, &rect, LVIR_BOUNDS))
		{
			m_thumbnailList.InvalidateRect(&rect, FALSE);
		}
		m_thumbnailList.UpdateWindow();
	}
}

// 处理自动滚动
void CPDFEditDialog::HandleAutoScroll(CPoint point)
{
	CRect clientRect;
	m_thumbnailList.GetClientRect(&clientRect);
	m_thumbnailList.ClientToScreen(&clientRect);

	int scrollSpeed = 0;

	// 上边缘
	if (point.y < clientRect.top + AUTO_SCROLL_ZONE) {
		scrollSpeed = -(AUTO_SCROLL_ZONE - (point.y - clientRect.top)) / 2;
	}
	// 下边缘
	else if (point.y > clientRect.bottom - AUTO_SCROLL_ZONE) {
		scrollSpeed = ((point.y - (clientRect.bottom - AUTO_SCROLL_ZONE))) / 2;
	}

	m_autoScrollSpeed = scrollSpeed;

	if (scrollSpeed != 0) {
		SetTimer(TIMER_AUTO_SCROLL, 50, NULL);
	}
	else {
		KillTimer(TIMER_AUTO_SCROLL);
	}
}

// 创建占位虚影位图
HBITMAP CPDFEditDialog::CreatePlaceholderBitmap()
{
	const int FIXED_WIDTH = THUMBNAIL_WIDTH;
	const int FIXED_HEIGHT = THUMBNAIL_HEIGHT;
	const int cardMargin = 4;

	BITMAPINFO bmi = { 0 };
	bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bmi.bmiHeader.biWidth = FIXED_WIDTH;
	bmi.bmiHeader.biHeight = -FIXED_HEIGHT;
	bmi.bmiHeader.biPlanes = 1;
	bmi.bmiHeader.biBitCount = 24;
	bmi.bmiHeader.biCompression = BI_RGB;

	CClientDC dc(this);
	void* pBits = nullptr;
	HBITMAP hBitmap = CreateDIBSection(dc.GetSafeHdc(), &bmi, DIB_RGB_COLORS, &pBits, nullptr, 0);

	if (hBitmap && pBits) {
		unsigned char* dest = (unsigned char*)pBits;
		int destStride = ((FIXED_WIDTH * 3 + 3) & ~3);

		// 填充浅灰色背景
		for (int y = 0; y < FIXED_HEIGHT; y++) {
			for (int x = 0; x < FIXED_WIDTH; x++) {
				dest[y * destStride + x * 3 + 0] = 248;  // B
				dest[y * destStride + x * 3 + 1] = 248;  // G
				dest[y * destStride + x * 3 + 2] = 248;  // R
			}
		}

		// 绘制半透明灰色卡片
		for (int y = cardMargin; y < FIXED_HEIGHT - cardMargin; y++) {
			for (int x = cardMargin; x < FIXED_WIDTH - cardMargin; x++) {
				dest[y * destStride + x * 3 + 0] = 220;  // B
				dest[y * destStride + x * 3 + 1] = 220;  // G
				dest[y * destStride + x * 3 + 2] = 220;  // R
			}
		}

		// 使用GDI+绘制虚线边框
		CDC memDC;
		memDC.CreateCompatibleDC(&dc);
		HBITMAP hOldBitmap = (HBITMAP)memDC.SelectObject(hBitmap);

		Gdiplus::Graphics graphics(memDC.GetSafeHdc());
		graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

		// 绘制虚线边框
		Gdiplus::RectF borderRect(
			(Gdiplus::REAL)cardMargin,
			(Gdiplus::REAL)cardMargin,
			(Gdiplus::REAL)(FIXED_WIDTH - cardMargin * 2),
			(Gdiplus::REAL)(FIXED_HEIGHT - cardMargin * 2)
		);
		Gdiplus::Pen dashedPen(Gdiplus::Color(255, 150, 150, 150), 2.0f);
		dashedPen.SetDashStyle(Gdiplus::DashStyleDash);
		graphics.DrawRectangle(&dashedPen, borderRect);

		memDC.SelectObject(hOldBitmap);
	}

	return hBitmap;
}

// 取消拖拽操作（失去鼠标捕获、按 Esc 或关闭对话框时恢复原状）
void CPDFEditDialog::CancelDragOperation()
{
	const int oldDropIndex = m_dropIndex;
	const int oldDragIndex = m_dragIndex;
	const int origPos = m_draggedPageOriginalPos;

	m_isDragging = false;
	m_dragIndex = -1;
	m_dropIndex = -1;
	m_lastDropIndex = -1;
	m_draggedPageOriginalPos = -1;
	m_autoScrollSpeed = 0;

	if (GetSafeHwnd() && ::GetCapture() == GetSafeHwnd())
		ReleaseCapture();

	if (m_pDragImage)
	{
		m_pDragImage->DragLeave(GetDesktopWindow());
		m_pDragImage->EndDrag();
		delete m_pDragImage;
		m_pDragImage = nullptr;
	}

	if (GetSafeHwnd())
	{
		KillTimer(TIMER_AUTO_SCROLL);
	}

	if (m_draggedPage.hThumbnail)
	{
		::DeleteObject(m_draggedPage.hThumbnail);
		m_draggedPage.hThumbnail = nullptr;
	}

	if (origPos >= 0 && origPos < static_cast<int>(m_pages.size()))
		m_pages[origPos].isDragging = false;

	if (m_thumbnailList.GetSafeHwnd())
	{
		CRect rect;
		if (oldDropIndex >= 0 && oldDropIndex < m_thumbnailList.GetItemCount() &&
			m_thumbnailList.GetItemRect(oldDropIndex, &rect, LVIR_BOUNDS))
		{
			m_thumbnailList.InvalidateRect(&rect, FALSE);
		}
		if (oldDragIndex >= 0 && oldDragIndex < m_thumbnailList.GetItemCount() &&
			m_thumbnailList.GetItemRect(oldDragIndex, &rect, LVIR_BOUNDS))
		{
			m_thumbnailList.InvalidateRect(&rect, FALSE);
		}
		RenderVisibleThumbnails();
	}
}

void CPDFEditDialog::OnCaptureChanged(CWnd* pWnd)
{
	if (m_isDragging && pWnd != this)
		CancelDragOperation();
	CDialogEx::OnCaptureChanged(pWnd);
}

void CPDFEditDialog::OnCancelMode()
{
	if (m_isDragging)
		CancelDragOperation();
	CDialogEx::OnCancelMode();
}

// 结束拖拽操作
void CPDFEditDialog::EndDragOperation()
{
	if (!m_isDragging) return;

	const int oldDropIndex = m_dropIndex;
	const int oldDragIndex = m_dragIndex;

	m_isDragging = false;
	if (::GetCapture() == GetSafeHwnd())
		ReleaseCapture();

	if (m_pDragImage) {
		m_pDragImage->DragLeave(GetDesktopWindow());
		m_pDragImage->EndDrag();
		delete m_pDragImage;
		m_pDragImage = nullptr;
	}

	// 停止定时器
	KillTimer(TIMER_AUTO_SCROLL);
	m_autoScrollSpeed = 0;

	if (m_draggedPageOriginalPos < 0 || m_draggedPageOriginalPos >= (int)m_pages.size()) {
		if (m_draggedPage.hThumbnail)
		{
			::DeleteObject(m_draggedPage.hThumbnail);
			m_draggedPage.hThumbnail = nullptr;
		}
		m_dragIndex = -1;
		m_dropIndex = -1;
		m_lastDropIndex = -1;
		m_draggedPageOriginalPos = -1;
		return;
	}

	// 放回原位：直接恢复原项显示，不触发全量刷新也不写入冗余撤销记录
	if (oldDropIndex < 0 || oldDropIndex == oldDragIndex)
	{
		if (m_draggedPage.hThumbnail)
		{
			::DeleteObject(m_draggedPage.hThumbnail);
			m_draggedPage.hThumbnail = nullptr;
		}
		m_pages[m_draggedPageOriginalPos].isDragging = false;
		m_dragIndex = -1;
		m_dropIndex = -1;
		m_lastDropIndex = -1;
		m_draggedPageOriginalPos = -1;

		CRect rect;
		if (oldDragIndex >= 0 && oldDragIndex < m_thumbnailList.GetItemCount() &&
			m_thumbnailList.GetItemRect(oldDragIndex, &rect, LVIR_BOUNDS))
		{
			m_thumbnailList.InvalidateRect(&rect, FALSE);
		}
		RenderVisibleThumbnails();
		return;
	}

	// 先计算插入位置（此时isDragging仍为true，会被正确跳过）
	// 然后再取消isDragging标记
	int insertActualPos = 0;
	int displayIdx = 0;

	if (oldDropIndex == 0) {
		// 插入到最前面
		for (size_t i = 0; i < m_pages.size(); i++) {
			if (!m_pages[i].isDeleted && !m_pages[i].isDragging) {
				insertActualPos = static_cast<int>(i);
				break;
			}
		}
	} else {
		// 插入到第oldDropIndex个位置
		for (size_t i = 0; i < m_pages.size(); i++) {
			if (m_pages[i].isDeleted || m_pages[i].isDragging)
				continue;

			displayIdx++;
			if (displayIdx == oldDropIndex) {
				insertActualPos = static_cast<int>(i) + 1;
				break;
			}
		}
		// 如果到达末尾
		if (displayIdx < oldDropIndex) {
			insertActualPos = static_cast<int>(m_pages.size());
		}
	}

	// 调整插入位置：如果插入位置在原位置之后，需要减1（因为要先删除原位置）
	int finalInsertPos = insertActualPos;
	if (insertActualPos > m_draggedPageOriginalPos) {
		finalInsertPos = insertActualPos - 1;
	}

	// 现在取消isDragging标记
	m_pages[m_draggedPageOriginalPos].isDragging = false;

	// 删除原位置的HBITMAP（不是m_draggedPage的，是m_pages中的）
	if (m_pages[m_draggedPageOriginalPos].hThumbnail) {
		::DeleteObject(m_pages[m_draggedPageOriginalPos].hThumbnail);
		m_pages[m_draggedPageOriginalPos].hThumbnail = nullptr;
	}

	// 从原位置删除
	m_pages.erase(m_pages.begin() + m_draggedPageOriginalPos);

	// 插入到新位置并转移 m_draggedPage.hThumbnail 所有权，避免悬空句柄
	m_pages.insert(m_pages.begin() + finalInsertPos, m_draggedPage);
	m_draggedPage.hThumbnail = nullptr;

	// 先清理拖拽状态，再刷新列表显示最终结果
	m_dragIndex = -1;
	m_dropIndex = -1;
	m_lastDropIndex = -1;
	m_draggedPageOriginalPos = -1;

	RefreshThumbnailList();
	UpdateInfoBar();
	RecordEditState();
}

// ========== 消息处理函数 ==========

// 定时器处理
void CPDFEditDialog::OnTimer(UINT_PTR nIDEvent)
{
	switch (nIDEvent) {
	case TIMER_AUTO_SCROLL:
		if (m_isDragging && m_autoScrollSpeed != 0) {
			// 先隐藏拖拽图像再滚动和刷新插入指示线，避免屏幕残影
			if (m_pDragImage)
				m_pDragImage->DragShowNolock(FALSE);

			m_thumbnailList.Scroll(CSize(0, m_autoScrollSpeed));
			UpdateInsertIndex(m_lastMousePoint);

			if (m_pDragImage) {
				m_pDragImage->DragMove(m_lastMousePoint);
				m_pDragImage->DragShowNolock(TRUE);
			}
		}
		break;
	case TIMER_VISIBLE_THUMBNAILS:
		// 拖拽期间暂停按需缩略图重绘，防止 ListView 刷新冲掉拖拽浮动图像产生残影
		if (!m_isDragging)
			RenderVisibleThumbnails();
		break;
	}

	CDialogEx::OnTimer(nIDEvent);
}

// 拖拽开始（ListView通知）
void CPDFEditDialog::OnBeginDrag(NMHDR* pNMHDR, LRESULT* pResult)
{
	NM_LISTVIEW* pNMListView = (NM_LISTVIEW*)pNMHDR;
	*pResult = 0;
	if (m_isDragging)
		return;
	if (HitPageAction(pNMListView->iItem, pNMListView->ptAction) >= 0 ||
		HitPageCheckbox(pNMListView->iItem, pNMListView->ptAction))
		return;

	m_dragIndex = pNMListView->iItem;
	if (m_dragIndex < 0)
		return;

	// 找到被拖拽页面在m_pages中的实际索引（只计算未删除的页面）
	m_draggedPageOriginalPos = -1;
	int currentDisplayIndex = 0;
	for (size_t i = 0; i < m_pages.size(); i++) {
		if (m_pages[i].isDeleted)
			continue;

		if (currentDisplayIndex == m_dragIndex) {
			m_draggedPageOriginalPos = static_cast<int>(i);
			break;
		}
		currentDisplayIndex++;
	}

	if (m_draggedPageOriginalPos < 0)
	{
		m_dragIndex = -1;
		return;
	}

	// 若尚未按需渲染缩略图，立即补渲一次，避免刚滚到新区域起拖失败
	PageInfo& targetPage = m_pages[m_draggedPageOriginalPos];
	if (!targetPage.hThumbnail)
	{
		targetPage.hThumbnail = IsCurrentSourceFile(targetPage.sourceFile) ?
			RenderThumbnail(targetPage.sourcePageIndex, m_dragIndex + 1,
				targetPage.originalIndex + 1, targetPage.rotationAngle) :
			RenderThumbnailFromSource(targetPage.sourceFile, targetPage.sourcePageIndex,
				m_dragIndex + 1, targetPage.originalIndex + 1, targetPage.rotationAngle);
	}

	// 清理可能残留的旧拖拽位图，再深拷贝当前页缩略图
	if (m_draggedPage.hThumbnail)
	{
		::DeleteObject(m_draggedPage.hThumbnail);
		m_draggedPage.hThumbnail = nullptr;
	}
	m_draggedPage = targetPage;
	if (targetPage.hThumbnail)
	{
		m_draggedPage.hThumbnail = (HBITMAP)::CopyImage(
			targetPage.hThumbnail, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
	}
	else
	{
		m_draggedPage.hThumbnail = CreatePlaceholderBitmap();
	}

	// 仅把当前被拖拽项切换为占位图（槽位 0），不触发全量 RefreshThumbnailList，避免闪烁与滚回首页
	targetPage.isDragging = true;
	LVITEM itemState = { 0 };
	itemState.mask = LVIF_IMAGE;
	itemState.iItem = m_dragIndex;
	if (m_thumbnailList.GetItem(&itemState) && itemState.iImage > 0)
	{
		if (static_cast<size_t>(itemState.iImage) < m_thumbnailSlots.size())
			m_thumbnailSlots[itemState.iImage].displayIndex = -1;
		itemState.iImage = 0;
		m_thumbnailList.SetItem(&itemState);
		CRect itemRect;
		if (m_thumbnailList.GetItemRect(m_dragIndex, &itemRect, LVIR_BOUNDS))
			m_thumbnailList.InvalidateRect(&itemRect, FALSE);
	}

	// 创建拖拽图像（RenderPageCardBitmap 已统一产出 THUMBNAIL_WIDTH x THUMBNAIL_HEIGHT）
	if (m_draggedPage.hThumbnail) {
		m_pDragImage = new CImageList();
		if (m_pDragImage->Create(THUMBNAIL_WIDTH, THUMBNAIL_HEIGHT, ILC_COLOR24, 1, 0)) {
			CBitmap bmp;
			bmp.Attach(m_draggedPage.hThumbnail);
			m_pDragImage->Add(&bmp, (CBitmap*)nullptr);
			bmp.Detach();
		}
	}

	if (!m_pDragImage || m_pDragImage->GetImageCount() == 0) {
		if (m_pDragImage) {
			delete m_pDragImage;
			m_pDragImage = nullptr;
		}
		if (m_draggedPage.hThumbnail) {
			::DeleteObject(m_draggedPage.hThumbnail);
			m_draggedPage.hThumbnail = nullptr;
		}
		targetPage.isDragging = false;
		m_dragIndex = -1;
		m_draggedPageOriginalPos = -1;
		RenderVisibleThumbnails();
		return;
	}

	// 初始化drop索引为当前拖拽位置
	m_dropIndex = m_dragIndex;
	m_lastDropIndex = m_dragIndex;

	// 开始拖拽图像（ptAction 为 ListView 客户区坐标，应由 m_thumbnailList 转换为屏幕坐标）
	m_pDragImage->BeginDrag(0, CPoint(THUMBNAIL_WIDTH / 2, THUMBNAIL_HEIGHT / 2));

	CPoint pt = pNMListView->ptAction;
	m_thumbnailList.ClientToScreen(&pt);
	m_lastMousePoint = pt;
	m_pDragImage->DragEnter(GetDesktopWindow(), pt);
	m_pDragImage->DragShowNolock(TRUE);

	m_isDragging = true;
	SetCapture();
	SetCursor(LoadCursor(nullptr, IDC_SIZEALL));
}

void CPDFEditDialog::OnMouseMove(UINT nFlags, CPoint point)
{
	if (m_isDragging && m_pDragImage)
	{
		// 转换为屏幕坐标
		CPoint screenPt = point;
		ClientToScreen(&screenPt);
		m_lastMousePoint = screenPt;

		// 更新拖拽图像位置
		m_pDragImage->DragMove(screenPt);

		// 检测是否在ListView区域内
		CRect listRect;
		m_thumbnailList.GetWindowRect(&listRect);

		if (listRect.PtInRect(screenPt))
		{
			// 暂停拖拽图像以进行重绘
			m_pDragImage->DragShowNolock(FALSE);

			// 更新插入索引并触发重排
			UpdateInsertIndex(screenPt);

			// 恢复拖拽图像
			m_pDragImage->DragShowNolock(TRUE);
		}

		// 处理自动滚动
		HandleAutoScroll(screenPt);
	}

	CDialogEx::OnMouseMove(nFlags, point);
}

void CPDFEditDialog::OnLButtonUp(UINT nFlags, CPoint point)
{
	if (m_isDragging) {
		EndDragOperation();
	}

	CDialogEx::OnLButtonUp(nFlags, point);
}

// ========== 右键删除功能 ==========

// 删除选中的页面
void CPDFEditDialog::DeleteSelectedPages()
{
	// 获取所有选中项的索引
	std::vector<int> selectedIndices;
	POSITION pos = m_thumbnailList.GetFirstSelectedItemPosition();
	while (pos) {
		int nItem = m_thumbnailList.GetNextSelectedItem(pos);
		selectedIndices.push_back(nItem);
	}

	// 如果没有选中项
	if (selectedIndices.empty()) {
		MessageBox(_T("请先选择要删除的页面！"), _T("提示"), MB_OK | MB_ICONWARNING);
		return;
	}

	// 计算当前未删除的页面数
	int activePages = 0;
	for (const auto& page : m_pages) {
		if (!page.isDeleted)
			activePages++;
	}

	// 检查删除后是否至少保留一页
	if (selectedIndices.size() >= static_cast<size_t>(activePages)) {
		MessageBox(_T("至少需要保留一页，无法删除所有页面！"), _T("提示"), MB_OK | MB_ICONWARNING);
		return;
	}

	// 确认删除
	CString confirmMsg;
	if (selectedIndices.size() == 1) {
		confirmMsg = _T("确定要删除选中的 1 页吗？");
	} else {
		confirmMsg.Format(_T("确定要删除选中的 %d 页吗？"), static_cast<int>(selectedIndices.size()));
	}

	if (MessageBox(confirmMsg, _T("确认删除"), MB_YESNO | MB_ICONQUESTION) != IDYES)
		return;

	// 先一次性将所有 displayIndex 映射为 m_pages 实际索引，再统一标记删除，
	// 避免边删边计数导致后续索引前移错删或漏删末尾页。
	std::vector<int> actualIndices;
	actualIndices.reserve(selectedIndices.size());
	for (int displayIndex : selectedIndices) {
		int actualIndex = -1;
		int currentDisplayIndex = 0;

		for (size_t i = 0; i < m_pages.size(); i++) {
			if (m_pages[i].isDeleted)
				continue;

			if (currentDisplayIndex == displayIndex) {
				actualIndex = static_cast<int>(i);
				break;
			}

			currentDisplayIndex++;
		}

		if (actualIndex >= 0 && actualIndex < static_cast<int>(m_pages.size())) {
			actualIndices.push_back(actualIndex);
		}
	}

	for (int actualIndex : actualIndices) {
		m_pages[actualIndex].isDeleted = true;
	}

	// 刷新列表
	RefreshThumbnailList();

	// 更新信息栏
	UpdateInfoBar();
	RecordEditState();
}

// ========== 选择页面保存为新PDF功能 ==========

namespace
{
	CString FormatZeroBasedPagesAsSpec(const std::vector<int>& pagesZeroBased)
	{
		CString result;
		size_t i = 0;
		while (i < pagesZeroBased.size())
		{
			const int startPage = pagesZeroBased[i] + 1;
			int endPage = startPage;
			while (i + 1 < pagesZeroBased.size() && pagesZeroBased[i + 1] + 1 == endPage + 1)
			{
				++endPage;
				++i;
			}
			CString part;
			if (startPage == endPage)
				part.Format(_T("%d"), startPage);
			else
				part.Format(_T("%d-%d"), startPage, endPage);
			if (!result.IsEmpty())
				result += _T(", ");
			result += part;
			++i;
		}
		return result;
	}

	bool ParsePositivePageToken(const CString& token, int& outPageOneBased)
	{
		if (token.IsEmpty() || token.GetLength() > 7)
			return false;
		for (int i = 0; i < token.GetLength(); ++i)
		{
			const TCHAR ch = token[i];
			if (ch < _T('0') || ch > _T('9'))
				return false;
		}
		const int val = _ttoi(token);
		if (val <= 0)
			return false;
		outPageOneBased = val;
		return true;
	}

	bool ParseCustomPageSpec(const CString& rawSpec, int totalPages,
		std::vector<int>& outZeroBased, CString& outError)
	{
		outZeroBased.clear();
		outError.Empty();
		if (totalPages <= 0)
		{
			outError = _T("当前没有可保存的页面");
			return false;
		}

		CString norm;
		norm.Preallocate(rawSpec.GetLength());
		for (int i = 0; i < rawSpec.GetLength(); ++i)
		{
			const TCHAR ch = rawSpec[i];
			if (ch >= static_cast<TCHAR>(0xFF10) && ch <= static_cast<TCHAR>(0xFF19))
			{
				norm.AppendChar(static_cast<TCHAR>(_T('0') + (ch - static_cast<TCHAR>(0xFF10))));
			}
			else if (ch == _T(',') || ch == static_cast<TCHAR>(0xFF0C) ||
				ch == _T(';') || ch == static_cast<TCHAR>(0xFF1B) ||
				ch == static_cast<TCHAR>(0x3001) ||
				ch == _T('\r') || ch == _T('\n') || ch == _T('\t'))
			{
				norm.AppendChar(_T(','));
			}
			else if (ch == _T('-') || ch == _T('~') ||
				ch == static_cast<TCHAR>(0xFF5E) || ch == static_cast<TCHAR>(0x2014) ||
				ch == static_cast<TCHAR>(0x2013) || ch == static_cast<TCHAR>(0xFF0D) ||
				ch == static_cast<TCHAR>(0x81F3) || ch == static_cast<TCHAR>(0x5230))
			{
				norm.AppendChar(_T('-'));
			}
			else if (ch == static_cast<TCHAR>(0x3000))
			{
				norm.AppendChar(_T(' '));
			}
			else
			{
				norm.AppendChar(ch);
			}
		}

		std::vector<bool> seen(static_cast<size_t>(totalPages), false);
		auto addOneBasedPage = [&](int pageOneBased) -> bool
		{
			if (pageOneBased < 1 || pageOneBased > totalPages)
			{
				outError.Format(_T("页码 %d 超出有效范围（当前共 %d 页）"), pageOneBased, totalPages);
				return false;
			}
			const int idx = pageOneBased - 1;
			if (!seen[static_cast<size_t>(idx)])
			{
				seen[static_cast<size_t>(idx)] = true;
				outZeroBased.push_back(idx);
			}
			return true;
		};

		int tokenPos = 0;
		while (tokenPos >= 0 && tokenPos < norm.GetLength())
		{
			int commaPos = norm.Find(_T(','), tokenPos);
			CString seg = (commaPos >= 0) ? norm.Mid(tokenPos, commaPos - tokenPos) : norm.Mid(tokenPos);
			tokenPos = (commaPos >= 0) ? (commaPos + 1) : -1;

			seg.Trim();
			if (seg.IsEmpty())
				continue;

			const int dashPos = seg.Find(_T('-'));
			if (dashPos >= 0)
			{
				if (seg.Find(_T('-'), dashPos + 1) >= 0)
				{
					outError.Format(_T("页码范围“%s”格式无效（示例：1-5）"), seg.GetString());
					return false;
				}
				CString leftStr = seg.Left(dashPos);
				CString rightStr = seg.Mid(dashPos + 1);
				leftStr.Trim();
				rightStr.Trim();
				int fromPage = 0;
				int toPage = 0;
				if (!ParsePositivePageToken(leftStr, fromPage) ||
					!ParsePositivePageToken(rightStr, toPage))
				{
					outError.Format(_T("请输入完整的起止页码（例如：1-%d）"), min(5, totalPages));
					return false;
				}
				if (fromPage > totalPages || toPage > totalPages)
				{
					outError.Format(_T("页码范围 %d-%d 超出总页数（当前共 %d 页）"),
						fromPage, toPage, totalPages);
					return false;
				}
				if (fromPage > toPage)
				{
					outError.Format(_T("页码范围 %d-%d 无效（起始页不能大于结束页）"),
						fromPage, toPage);
					return false;
				}
				for (int p = fromPage; p <= toPage; ++p)
				{
					if (!addOneBasedPage(p))
						return false;
				}
			}
			else
			{
				int spacePos = 0;
				while (spacePos >= 0 && spacePos < seg.GetLength())
				{
					int nextSpace = seg.Find(_T(' '), spacePos);
					CString part = (nextSpace >= 0) ?
						seg.Mid(spacePos, nextSpace - spacePos) : seg.Mid(spacePos);
					spacePos = (nextSpace >= 0) ? (nextSpace + 1) : -1;
					part.Trim();
					if (part.IsEmpty())
						continue;
					int pageNum = 0;
					if (!ParsePositivePageToken(part, pageNum))
					{
						outError.Format(_T("无法识别页码“%s”，请输入数字或范围（如 1-5, 8）"),
							part.GetString());
						return false;
					}
					if (!addOneBasedPage(pageNum))
						return false;
				}
			}
		}

		if (outZeroBased.empty())
		{
			outError = _T("请输入要保存的页码（例如：1-5, 8）");
			return false;
		}
		return true;
	}
}

class CPDFSelectPagesSaveDlg : public CDialogEx
{
public:
	CPDFSelectPagesSaveDlg(int totalPages, const std::vector<int>& checkedPagesZeroBased,
		int initialCurrentPageZeroBased, CWnd* pParent)
		: CDialogEx(IDD_SELECT_PAGES_PDF_DIALOG, pParent)
		, m_totalPages(max(1, totalPages))
		, m_checkedPages(checkedPagesZeroBased)
		, m_initialPage(max(0, min(initialCurrentPageZeroBased, max(0, totalPages - 1))))
	{
	}

	const std::vector<int>& GetSelectedPagesZeroBased() const { return m_resultPages; }

protected:
	void DoDataExchange(CDataExchange* pDX) override
	{
		CDialogEx::DoDataExchange(pDX);
		DDX_Control(pDX, IDC_SELPAGES_SCOPE_CHECKED, m_radioChecked);
		DDX_Control(pDX, IDC_SELPAGES_SCOPE_RANGE, m_radioRange);
		DDX_Control(pDX, IDC_SELPAGES_SCOPE_CUSTOM, m_radioCustom);
		DDX_Control(pDX, IDC_SELPAGES_SCOPE_ALL, m_radioAll);
		DDX_Control(pDX, IDC_SELPAGES_FROM, m_editFrom);
		DDX_Control(pDX, IDC_SELPAGES_TO, m_editTo);
		DDX_Control(pDX, IDC_SELPAGES_CUSTOM_EDIT, m_editCustom);
		DDX_Control(pDX, IDC_SELPAGES_SUBSET_COMBO, m_comboSubset);
		DDX_Control(pDX, IDC_SELPAGES_REVERSE, m_checkReverse);
		DDX_Control(pDX, IDC_SELPAGES_PREVIEW, m_staticPreview);
	}

	BOOL OnInitDialog() override
	{
		CDialogEx::OnInitDialog();
		m_initializing = true;

		const bool hasChecked = !m_checkedPages.empty();
		if (hasChecked)
		{
			CString spec = FormatZeroBasedPagesAsSpec(m_checkedPages);
			CString shortSpec = spec.GetLength() > 26 ? (spec.Left(26) + _T("...")) : spec;
			CString checkedLabel;
			checkedLabel.Format(_T("当前已勾选的页面 (共 %d 页: 第 %s 页)"),
				static_cast<int>(m_checkedPages.size()), shortSpec.GetString());
			m_radioChecked.SetWindowText(checkedLabel);
			m_radioChecked.EnableWindow(TRUE);
			m_editCustom.SetWindowText(spec);
		}
		else
		{
			m_radioChecked.SetWindowText(_T("当前已勾选的页面 (当前尚未在缩略图中勾选页面)"));
			m_radioChecked.EnableWindow(FALSE);
		}

		CString allLabel;
		allLabel.Format(_T("全部页面 (共 %d 页)"), m_totalPages);
		m_radioAll.SetWindowText(allLabel);

		const int defaultFrom = hasChecked ? (m_checkedPages.front() + 1) : 1;
		const int defaultTo = hasChecked ? (m_checkedPages.back() + 1) : m_totalPages;
		CString strNum;
		strNum.Format(_T("%d"), defaultFrom);
		m_editFrom.SetWindowText(strNum);
		strNum.Format(_T("%d"), defaultTo);
		m_editTo.SetWindowText(strNum);
		CString cueText;
		cueText.Format(_T("例如: 1-5, 8, 11-13（当前阅读第 %d 页）"), m_initialPage + 1);
		m_editCustom.SetCueBanner(cueText);

		CheckRadioButton(IDC_SELPAGES_SCOPE_CHECKED, IDC_SELPAGES_SCOPE_ALL,
			hasChecked ? IDC_SELPAGES_SCOPE_CHECKED : IDC_SELPAGES_SCOPE_RANGE);

		m_comboSubset.AddString(_T("全部所选页面（奇偶不限）"));
		m_comboSubset.AddString(_T("仅保留奇数页 (1, 3, 5...)"));
		m_comboSubset.AddString(_T("仅保留偶数页 (2, 4, 6...)"));
		m_comboSubset.SetCurSel(0);
		m_checkReverse.SetCheck(BST_UNCHECKED);

		m_initializing = false;
		UpdatePreview();
		return TRUE;
	}

	bool ResolveSelectedPages(std::vector<int>& outPages, CString& outError) const
	{
		outPages.clear();
		outError.Empty();

		const int checkedRadio = GetCheckedRadioButton(
			IDC_SELPAGES_SCOPE_CHECKED, IDC_SELPAGES_SCOPE_ALL);
		if (checkedRadio == IDC_SELPAGES_SCOPE_CHECKED)
		{
			if (m_checkedPages.empty())
			{
				outError = _T("当前尚未勾选任何页面，请选择页码范围或自定义页码");
				return false;
			}
			outPages = m_checkedPages;
		}
		else if (checkedRadio == IDC_SELPAGES_SCOPE_RANGE)
		{
			CString strFrom;
			CString strTo;
			m_editFrom.GetWindowText(strFrom);
			m_editTo.GetWindowText(strTo);
			strFrom.Trim();
			strTo.Trim();
			int fromPage = 0;
			int toPage = 0;
			if (!ParsePositivePageToken(strFrom, fromPage) ||
				!ParsePositivePageToken(strTo, toPage) ||
				fromPage < 1 || toPage < 1 ||
				fromPage > m_totalPages || toPage > m_totalPages ||
				fromPage > toPage)
			{
				outError.Format(_T("请输入 1 到 %d 之间的有效起止页码"), m_totalPages);
				return false;
			}
			outPages.reserve(static_cast<size_t>(toPage - fromPage + 1));
			for (int p = fromPage; p <= toPage; ++p)
				outPages.push_back(p - 1);
		}
		else if (checkedRadio == IDC_SELPAGES_SCOPE_CUSTOM)
		{
			CString customText;
			m_editCustom.GetWindowText(customText);
			if (!ParseCustomPageSpec(customText, m_totalPages, outPages, outError))
				return false;
		}
		else
		{
			outPages.reserve(static_cast<size_t>(m_totalPages));
			for (int i = 0; i < m_totalPages; ++i)
				outPages.push_back(i);
		}

		const int subset = m_comboSubset.GetSafeHwnd() ? m_comboSubset.GetCurSel() : 0;
		if (subset == 1 || subset == 2)
		{
			std::vector<int> filtered;
			filtered.reserve(outPages.size());
			for (int idx : outPages)
			{
				const int pageOneBased = idx + 1;
				if (subset == 1 && (pageOneBased % 2) == 0)
					continue;
				if (subset == 2 && (pageOneBased % 2) != 0)
					continue;
				filtered.push_back(idx);
			}
			outPages = std::move(filtered);
			if (outPages.empty())
			{
				outError = (subset == 1) ?
					_T("当前所选范围内没有奇数页，请调整页码或筛选条件") :
					_T("当前所选范围内没有偶数页，请调整页码或筛选条件");
				return false;
			}
		}

		if (m_checkReverse.GetSafeHwnd() &&
			m_checkReverse.GetCheck() == BST_CHECKED &&
			outPages.size() > 1)
		{
			std::reverse(outPages.begin(), outPages.end());
		}

		return !outPages.empty();
	}

	void UpdatePreview()
	{
		if (m_initializing || !m_staticPreview.GetSafeHwnd())
			return;

		std::vector<int> pages;
		CString errorMsg;
		if (!ResolveSelectedPages(pages, errorMsg))
		{
			m_staticPreview.SetWindowText(_T("提示：") + errorMsg);
			return;
		}

		CString preview;
		if (pages.size() == 1)
		{
			preview.Format(_T("共将保存 1 页为新PDF（第 %d 页）"), pages.front() + 1);
		}
		else if (pages.size() <= 6)
		{
			CString seq;
			for (size_t i = 0; i < pages.size(); ++i)
			{
				CString item;
				item.Format(i == 0 ? _T("%d") : _T(", %d"), pages[i] + 1);
				seq += item;
			}
			preview.Format(_T("共将保存 %d 页为新PDF（页面顺序：第 %s 页）"),
				static_cast<int>(pages.size()), seq.GetString());
		}
		else
		{
			preview.Format(_T("共将保存 %d 页为新PDF（页面顺序：第 %d, %d, %d ... %d 页）"),
				static_cast<int>(pages.size()),
				pages[0] + 1, pages[1] + 1, pages[2] + 1, pages.back() + 1);
		}
		m_staticPreview.SetWindowText(preview);
	}

	void OnOK() override
	{
		std::vector<int> pages;
		CString errorMsg;
		if (!ResolveSelectedPages(pages, errorMsg))
		{
			MessageBox(errorMsg, _T("提示"), MB_OK | MB_ICONWARNING);
			return;
		}
		m_resultPages = std::move(pages);
		CDialogEx::OnOK();
	}

	afx_msg void OnOptionChanged()
	{
		UpdatePreview();
	}

	afx_msg void OnFocusRangeEdit()
	{
		if (m_initializing)
			return;
		if (GetCheckedRadioButton(IDC_SELPAGES_SCOPE_CHECKED, IDC_SELPAGES_SCOPE_ALL) !=
			IDC_SELPAGES_SCOPE_RANGE)
		{
			CheckRadioButton(IDC_SELPAGES_SCOPE_CHECKED, IDC_SELPAGES_SCOPE_ALL,
				IDC_SELPAGES_SCOPE_RANGE);
			UpdatePreview();
		}
	}

	afx_msg void OnFocusCustomEdit()
	{
		if (m_initializing)
			return;
		if (GetCheckedRadioButton(IDC_SELPAGES_SCOPE_CHECKED, IDC_SELPAGES_SCOPE_ALL) !=
			IDC_SELPAGES_SCOPE_CUSTOM)
		{
			CheckRadioButton(IDC_SELPAGES_SCOPE_CHECKED, IDC_SELPAGES_SCOPE_ALL,
				IDC_SELPAGES_SCOPE_CUSTOM);
			UpdatePreview();
		}
	}

	DECLARE_MESSAGE_MAP()

private:
	int m_totalPages;
	std::vector<int> m_checkedPages;
	int m_initialPage;
	bool m_initializing = false;
	std::vector<int> m_resultPages;

	CButton m_radioChecked;
	CButton m_radioRange;
	CButton m_radioCustom;
	CButton m_radioAll;
	CEdit m_editFrom;
	CEdit m_editTo;
	CEdit m_editCustom;
	CComboBox m_comboSubset;
	CButton m_checkReverse;
	CStatic m_staticPreview;
};

BEGIN_MESSAGE_MAP(CPDFSelectPagesSaveDlg, CDialogEx)
	ON_BN_CLICKED(IDC_SELPAGES_SCOPE_CHECKED, &CPDFSelectPagesSaveDlg::OnOptionChanged)
	ON_BN_CLICKED(IDC_SELPAGES_SCOPE_RANGE, &CPDFSelectPagesSaveDlg::OnOptionChanged)
	ON_BN_CLICKED(IDC_SELPAGES_SCOPE_CUSTOM, &CPDFSelectPagesSaveDlg::OnOptionChanged)
	ON_BN_CLICKED(IDC_SELPAGES_SCOPE_ALL, &CPDFSelectPagesSaveDlg::OnOptionChanged)
	ON_EN_CHANGE(IDC_SELPAGES_FROM, &CPDFSelectPagesSaveDlg::OnOptionChanged)
	ON_EN_CHANGE(IDC_SELPAGES_TO, &CPDFSelectPagesSaveDlg::OnOptionChanged)
	ON_EN_CHANGE(IDC_SELPAGES_CUSTOM_EDIT, &CPDFSelectPagesSaveDlg::OnOptionChanged)
	ON_EN_SETFOCUS(IDC_SELPAGES_FROM, &CPDFSelectPagesSaveDlg::OnFocusRangeEdit)
	ON_EN_SETFOCUS(IDC_SELPAGES_TO, &CPDFSelectPagesSaveDlg::OnFocusRangeEdit)
	ON_EN_SETFOCUS(IDC_SELPAGES_CUSTOM_EDIT, &CPDFSelectPagesSaveDlg::OnFocusCustomEdit)
	ON_CBN_SELCHANGE(IDC_SELPAGES_SUBSET_COMBO, &CPDFSelectPagesSaveDlg::OnOptionChanged)
	ON_BN_CLICKED(IDC_SELPAGES_REVERSE, &CPDFSelectPagesSaveDlg::OnOptionChanged)
END_MESSAGE_MAP()

LRESULT CPDFEditDialog::OnAutoOpenSelectSave(WPARAM /*wParam*/, LPARAM /*lParam*/)
{
	m_autoOpenSelectSave = false;
	OnBnClickedBtnSaveSelected();
	return 0;
}

CString CPDFEditDialog::BuildDefaultSelectedPdfPath(const std::vector<int>& displayIndices) const
{
	CString dir;
	CString baseName = _T("PDF文档");
	if (!m_filePath.IsEmpty())
	{
		const int slash = max(m_filePath.ReverseFind(_T('\\')), m_filePath.ReverseFind(_T('/')));
		if (slash >= 0)
		{
			dir = m_filePath.Left(slash + 1);
			baseName = m_filePath.Mid(slash + 1);
		}
		else
		{
			baseName = m_filePath;
		}
		const int dot = baseName.ReverseFind(_T('.'));
		if (dot > 0)
			baseName = baseName.Left(dot);
		if (baseName.IsEmpty())
			baseName = _T("PDF文档");
	}

	CString suffix;
	if (displayIndices.size() == 1)
	{
		suffix.Format(_T("_第%d页.pdf"), displayIndices.front() + 1);
	}
	else if (!displayIndices.empty())
	{
		bool isContiguousAscending = true;
		for (size_t i = 1; i < displayIndices.size(); ++i)
		{
			if (displayIndices[i] != displayIndices[i - 1] + 1)
			{
				isContiguousAscending = false;
				break;
			}
		}
		if (isContiguousAscending)
		{
			suffix.Format(_T("_第%d-%d页.pdf"),
				displayIndices.front() + 1, displayIndices.back() + 1);
		}
		else
		{
			suffix.Format(_T("_选页(共%d页).pdf"), static_cast<int>(displayIndices.size()));
		}
	}
	else
	{
		suffix = _T("_选页.pdf");
	}

	return dir + baseName + suffix;
}

bool CPDFEditDialog::SavePagesToNewPdfFile(const std::vector<PageInfo>& pagesToExtract,
	const CString& outputPath, CString& outErrorMsg)
{
	outErrorMsg.Empty();
	if (!m_ctx || pagesToExtract.empty() || outputPath.IsEmpty())
		return false;

	pdf_write_options opts = pdf_default_write_options;
	opts.do_garbage = 3;

	volatile bool tempReady = false;
	CString tempFilePath;
	CString failedImagePath;
	pdf_document* newPdf = nullptr;
	fz_var(newPdf);
	std::map<CString, fz_document*> openDocs;
	std::map<pdf_document*, pdf_graft_map*> graftMaps;

	fz_try(m_ctx)
	{
		newPdf = pdf_create_document(m_ctx);

		for (const auto& pageInfo : pagesToExtract)
		{
			if (IsImageFilePath(pageInfo.sourceFile))
			{
				failedImagePath = pageInfo.sourceFile;
				InsertImagePageToPdf(m_ctx, newPdf, -1, pageInfo.sourceFile);
				failedImagePath.Empty();
			}
			else
			{
				fz_document* sourceDoc = nullptr;
				auto it = openDocs.find(pageInfo.sourceFile);
				if (it != openDocs.end())
				{
					sourceDoc = it->second;
				}
				else
				{
					sourceDoc = OpenAuthenticatedSource(pageInfo.sourceFile);
					openDocs[pageInfo.sourceFile] = sourceDoc;
				}

				if (!sourceDoc)
					fz_throw(m_ctx, FZ_ERROR_GENERIC, "无法打开源PDF文档");

				pdf_document* sourcePdf = pdf_document_from_fz_document(m_ctx, sourceDoc);
				if (!sourcePdf)
					fz_throw(m_ctx, FZ_ERROR_GENERIC, "源文档不是有效的PDF格式");

				// 每个源文档复用同一个 pdf_graft_map，避免重复拷贝中文字体与共享图像导致体积膨胀
				pdf_graft_map* graftMap = nullptr;
				auto mapIt = graftMaps.find(sourcePdf);
				if (mapIt != graftMaps.end())
				{
					graftMap = mapIt->second;
				}
				else
				{
					graftMap = pdf_new_graft_map(m_ctx, newPdf);
					graftMaps[sourcePdf] = graftMap;
				}
				pdf_graft_mapped_page(m_ctx, graftMap, -1, sourcePdf, pageInfo.sourcePageIndex);
			}

			// 应用旋转（支持继承自父级 /Pages 节点的 /Rotate 与负角度归一化）
			if (pageInfo.rotationAngle != 0)
			{
				const int newPageIndex = pdf_count_pages(m_ctx, newPdf) - 1;
				pdf_obj* pageObj = pdf_lookup_page_obj(m_ctx, newPdf, newPageIndex);
				if (pageObj)
				{
					pdf_obj* rotObj = pdf_dict_get_inheritable(m_ctx, pageObj, PDF_NAME(Rotate));
					const int originalRotate = rotObj ? pdf_to_int(m_ctx, rotObj) : 0;
					const int newRotate = ((originalRotate + pageInfo.rotationAngle) % 360 + 360) % 360;
					pdf_dict_put_int(m_ctx, pageObj, PDF_NAME(Rotate), newRotate);
				}
			}
		}

		// 先验证页数并写入临时文件；待 fz_always 释放源文件句柄后再替换目标文件
		tempReady = WriteAndValidateTempPdf(m_ctx, newPdf, outputPath,
			static_cast<int>(pagesToExtract.size()), opts, tempFilePath);
		if (!tempReady)
			outErrorMsg = _T("页面数量校验未通过，或无法写入临时PDF文件。");
	}
	fz_always(m_ctx)
	{
		for (auto& pair : graftMaps)
		{
			if (pair.second)
				pdf_drop_graft_map(m_ctx, pair.second);
		}
		graftMaps.clear();

		for (auto& pair : openDocs)
		{
			if (pair.second)
				fz_drop_document(m_ctx, pair.second);
		}
		openDocs.clear();

		if (newPdf)
		{
			pdf_drop_document(m_ctx, newPdf);
			newPdf = nullptr;
		}
	}
	fz_catch(m_ctx)
	{
		const char* errMsg = fz_caught_message(m_ctx);
		const CString errText = errMsg ? CString(CA2W(errMsg, CP_UTF8)) : _T("未知错误");
		if (!failedImagePath.IsEmpty())
		{
			outErrorMsg.Format(_T("无法处理图片页面：%s\nMuPDF错误：%s"),
				static_cast<LPCTSTR>(failedImagePath), static_cast<LPCTSTR>(errText));
		}
		else
		{
			outErrorMsg.Format(_T("MuPDF错误：%s"), static_cast<LPCTSTR>(errText));
		}
#ifdef _DEBUG
		TRACE(_T("SavePagesToNewPdfFile failed: %s\n"), static_cast<LPCTSTR>(outErrorMsg));
#endif
		tempReady = false;
	}

	if (!tempReady)
		return false;

	const bool moved = FinalizeValidatedPdf(
		tempFilePath, outputPath, m_onBeforeReplaceTarget, m_onAfterReplaceTarget);
	if (!moved && outErrorMsg.IsEmpty())
	{
		outErrorMsg = _T("目标文件正在被其他程序占用或无写入权限，无法保存。");
	}
	return moved;
}

bool CPDFEditDialog::PromptAndSavePagesAsNewPdf(const std::vector<int>& displayIndices)
{
	if (displayIndices.empty())
	{
		MessageBox(_T("请先选择至少 1 页再保存为新PDF！"), _T("提示"), MB_OK | MB_ICONWARNING);
		return false;
	}

	std::vector<const PageInfo*> activePages;
	activePages.reserve(m_pages.size());
	for (const auto& page : m_pages)
	{
		if (!page.isDeleted)
			activePages.push_back(&page);
	}

	std::vector<PageInfo> pagesToExtract;
	pagesToExtract.reserve(displayIndices.size());
	for (int displayIdx : displayIndices)
	{
		if (displayIdx >= 0 && displayIdx < static_cast<int>(activePages.size()))
			pagesToExtract.push_back(*activePages[static_cast<size_t>(displayIdx)]);
	}
	if (pagesToExtract.empty())
	{
		MessageBox(_T("所选页码无效，请重新选择页面。"), _T("提示"), MB_OK | MB_ICONWARNING);
		return false;
	}

	CString defaultPath = BuildDefaultSelectedPdfPath(displayIndices);
	CString outputPath;
	for (;;)
	{
		CFileDialog saveDlg(FALSE, _T("pdf"), defaultPath,
			OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST,
			_T("PDF文件 (*.pdf)|*.pdf||"), this);

		if (saveDlg.DoModal() != IDOK)
			return false;

		outputPath = saveDlg.GetPathName();
		const CString normalizedOutput = NormalizePathForCompare(outputPath);

		if (!m_filePath.IsEmpty() &&
			normalizedOutput.CompareNoCase(NormalizePathForCompare(m_filePath)) == 0)
		{
			MessageBox(_T("“选择页面保存为新PDF”不能直接覆盖当前正在编辑的原文件。\n请指定一个新的PDF文件名保存，以保护原文档完整。"),
				_T("提示"), MB_OK | MB_ICONWARNING);
			defaultPath = BuildDefaultSelectedPdfPath(displayIndices);
			continue;
		}

		bool conflictsWithSource = false;
		for (const auto& page : m_pages)
		{
			if (!page.isDeleted && !page.sourceFile.IsEmpty() &&
				normalizedOutput.CompareNoCase(NormalizePathForCompare(page.sourceFile)) == 0)
			{
				conflictsWithSource = true;
				break;
			}
		}
		if (conflictsWithSource)
		{
			MessageBox(_T("不能直接覆盖当前编辑列表正在引用的已导入源文件。\n请选择其他文件名保存为新PDF。"),
				_T("提示"), MB_OK | MB_ICONWARNING);
			defaultPath = BuildDefaultSelectedPdfPath(displayIndices);
			continue;
		}
		break;
	}

	CString errorMsg;
	if (SavePagesToNewPdfFile(pagesToExtract, outputPath, errorMsg))
	{
		m_savedFilePath = outputPath;
		MessageBox(_T("所选页面已成功保存为新的PDF！"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		KillTimer(TIMER_VISIBLE_THUMBNAILS);
		EndDialog(IDOK);
		return true;
	}

	CString fullMsg = _T("保存为新PDF失败！");
	if (!errorMsg.IsEmpty())
		fullMsg += _T("\n\n详细原因：\n") + errorMsg;
	MessageBox(fullMsg, _T("错误"), MB_OK | MB_ICONERROR);
	return false;
}

void CPDFEditDialog::OnBnClickedBtnSaveSelected()
{
	int activeCount = 0;
	for (const auto& page : m_pages)
	{
		if (!page.isDeleted)
			++activeCount;
	}
	if (activeCount <= 0)
	{
		MessageBox(_T("当前没有可保存的页面。"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}

	const std::vector<int> checkedIndices = GetSelectedDisplayIndices();
	const int initialPage = !checkedIndices.empty() ?
		checkedIndices.front() :
		max(0, min(m_initialCurrentPage, activeCount - 1));

	CPDFSelectPagesSaveDlg selDlg(activeCount, checkedIndices, initialPage, this);
	if (selDlg.DoModal() != IDOK)
		return;

	const std::vector<int>& finalPages = selDlg.GetSelectedPagesZeroBased();
	std::vector<int> uniqueSortedForHighlight = finalPages;
	std::sort(uniqueSortedForHighlight.begin(), uniqueSortedForHighlight.end());
	uniqueSortedForHighlight.erase(
		std::unique(uniqueSortedForHighlight.begin(), uniqueSortedForHighlight.end()),
		uniqueSortedForHighlight.end());
	ApplySelectedDisplayIndices(uniqueSortedForHighlight);

	PromptAndSavePagesAsNewPdf(finalPages);
}

void CPDFEditDialog::ExtractSelectedPages()
{
	const std::vector<int> selectedIndices = GetSelectedDisplayIndices();
	if (selectedIndices.empty())
	{
		MessageBox(_T("请先勾选至少 1 页进行保存！"), _T("提示"), MB_OK | MB_ICONWARNING);
		return;
	}
	PromptAndSavePagesAsNewPdf(selectedIndices);
}

// ========== 交换功能 ==========

void CPDFEditDialog::SwapSelectedPages()
{
	// 获取所有选中项的索引
	std::vector<int> selectedIndices;
	POSITION pos = m_thumbnailList.GetFirstSelectedItemPosition();
	while (pos) {
		int nItem = m_thumbnailList.GetNextSelectedItem(pos);
		selectedIndices.push_back(nItem);
	}

	// 必须选中正好2页
	if (selectedIndices.size() != 2) {
		MessageBox(_T("请选中正好2页进行交换！"), _T("提示"), MB_OK | MB_ICONWARNING);
		return;
	}

	// 将displayIndex转换为实际的页面索引
	int actualIndex1 = -1, actualIndex2 = -1;
	int currentDisplayIndex = 0;

	for (size_t i = 0; i < m_pages.size(); i++) {
		if (m_pages[i].isDeleted)
			continue;

		if (currentDisplayIndex == selectedIndices[0]) {
			actualIndex1 = static_cast<int>(i);
		}
		if (currentDisplayIndex == selectedIndices[1]) {
			actualIndex2 = static_cast<int>(i);
		}

		currentDisplayIndex++;
	}

	// 验证索引有效性
	if (actualIndex1 < 0 || actualIndex1 >= (int)m_pages.size() ||
		actualIndex2 < 0 || actualIndex2 >= (int)m_pages.size()) {
		MessageBox(_T("页面索引无效！"), _T("错误"), MB_OK | MB_ICONERROR);
		return;
	}

	// 交换两个页面
	std::swap(m_pages[actualIndex1], m_pages[actualIndex2]);

	// 刷新列表
	RefreshThumbnailList();

	// 重新选中这两页（交换后的位置）
	m_thumbnailList.SetItemState(selectedIndices[0], LVIS_SELECTED, LVIS_SELECTED);
	m_thumbnailList.SetItemState(selectedIndices[1], LVIS_SELECTED, LVIS_SELECTED);
	RecordEditState();
}

// ========== 旋转功能 ==========

// 旋转选中的页面
void CPDFEditDialog::RotateSelectedPages(int angle)
{
	// 获取所有选中项的索引
	std::vector<int> selectedIndices;
	POSITION pos = m_thumbnailList.GetFirstSelectedItemPosition();
	while (pos) {
		int nItem = m_thumbnailList.GetNextSelectedItem(pos);
		selectedIndices.push_back(nItem);
	}

	// 如果没有选中项
	if (selectedIndices.empty()) {
		MessageBox(_T("请先选择要旋转的页面！"), _T("提示"), MB_OK | MB_ICONWARNING);
		return;
	}

	// 旋转每个选中的页面
	for (int displayIndex : selectedIndices) {
		// 找到实际的页面索引
		int actualIndex = -1;
		int currentDisplayIndex = 0;

		for (size_t i = 0; i < m_pages.size(); i++) {
			if (m_pages[i].isDeleted)
				continue;

			if (currentDisplayIndex == displayIndex) {
				actualIndex = static_cast<int>(i);
				break;
			}

			currentDisplayIndex++;
		}

		if (actualIndex >= 0 && actualIndex < (int)m_pages.size()) {
			// 更新旋转角度并清理旧缩略图，交由 RefreshThumbnailList 按需渲染可见页（避免先渲染又立即销毁）
			m_pages[actualIndex].rotationAngle = ((m_pages[actualIndex].rotationAngle + angle) % 360 + 360) % 360;
			if (m_pages[actualIndex].hThumbnail) {
				::DeleteObject(m_pages[actualIndex].hThumbnail);
				m_pages[actualIndex].hThumbnail = nullptr;
			}
		}
	}

	// 刷新列表显示
	RefreshThumbnailList();
	RecordEditState();
}

// 右键菜单
void CPDFEditDialog::OnNMRClick(NMHDR* pNMHDR, LRESULT* pResult)
{
	NM_LISTVIEW* pNMListView = (NM_LISTVIEW*)pNMHDR;
	*pResult = 0;

	if (pNMListView->iItem >= 0) {
		// 检查右键点击的项是否已经被选中
		UINT state = m_thumbnailList.GetItemState(pNMListView->iItem, LVIS_SELECTED);
		bool isAlreadySelected = (state & LVIS_SELECTED) != 0;

		// 如果右键点击的项未被选中，则清除其他选中项，只选中当前项
		if (!isAlreadySelected) {
			// 清除所有选中
			POSITION pos = m_thumbnailList.GetFirstSelectedItemPosition();
			while (pos) {
				int nItem = m_thumbnailList.GetNextSelectedItem(pos);
				m_thumbnailList.SetItemState(nItem, 0, LVIS_SELECTED);
			}
			// 选中当前项
			m_thumbnailList.SetItemState(pNMListView->iItem, LVIS_SELECTED, LVIS_SELECTED);
		}

		// 统计选中的项数
		int selectedCount = m_thumbnailList.GetSelectedCount();

		// 创建右键菜单
		CMenu menu;
		menu.CreatePopupMenu();

		// 旋转子菜单
		CMenu rotateMenu;
		rotateMenu.CreatePopupMenu();
		rotateMenu.AppendMenu(MF_STRING, 2, _T("向右旋转 90°"));
		rotateMenu.AppendMenu(MF_STRING, 3, _T("向右旋转 180°"));
		rotateMenu.AppendMenu(MF_STRING, 4, _T("向右旋转 270°"));

		// 添加主菜单项
		menu.AppendMenu(MF_POPUP, (UINT_PTR)rotateMenu.m_hMenu, _T("旋转"));

		// 如果选中2页，添加交换位置菜单项
		if (selectedCount == 2) {
			menu.AppendMenu(MF_STRING, 5, _T("交换这两页的位置"));
		}

		// 添加选页保存为新PDF菜单项
		CString extractText;
		if (selectedCount > 1) {
			extractText.Format(_T("将选中的 %d 页保存为新PDF..."), selectedCount);
		} else {
			extractText = _T("将此页保存为新PDF...");
		}
		menu.AppendMenu(MF_STRING, 6, extractText);
		menu.AppendMenu(MF_STRING, 7, _T("导出为图片 / 长图..."));

		// 添加删除菜单项
		CString menuText;
		if (selectedCount > 1) {
			menuText.Format(_T("删除选中的 %d 页"), selectedCount);
		} else {
			menuText = _T("删除此页");
		}
		menu.AppendMenu(MF_STRING, 1, menuText);

		// 显示菜单
		CPoint pt = pNMListView->ptAction;
		m_thumbnailList.ClientToScreen(&pt);

		int cmd = menu.TrackPopupMenu(TPM_LEFTALIGN | TPM_RETURNCMD, pt.x, pt.y, this);

		// 处理菜单命令
		if (cmd == 1) {
			DeleteSelectedPages();
		}
		else if (cmd == 2) {
			RotateSelectedPages(90);
		}
		else if (cmd == 3) {
			RotateSelectedPages(180);
		}
		else if (cmd == 4) {
			RotateSelectedPages(270);
		}
		else if (cmd == 5) {
			SwapSelectedPages();
		}
		else if (cmd == 6) {
			ExtractSelectedPages();
		}
		else if (cmd == 7) {
			ExportEditedPagesToImages(true);
		}

		// 确保子菜单不被销毁前保持有效
		rotateMenu.Detach();
	}
}

// 重置
void CPDFEditDialog::OnBnClickedBtnExportImages()
{
	ExportEditedPagesToImages(false);
}

void CPDFEditDialog::ExportEditedPagesToImages(bool preferSelectedRange)
{
	if (!m_ctx)
		return;

	std::vector<const PageInfo*> activePages;
	activePages.reserve(m_pages.size());
	for (const PageInfo& page : m_pages)
	{
		if (!page.isDeleted)
			activePages.push_back(&page);
	}
	if (activePages.empty())
	{
		MessageBox(_T("当前没有可导出的页面。"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}

	int currentLogical = 0;
	int presetFrom = -1;
	int presetTo = -1;
	std::vector<int> selItems;
	POSITION pos = m_thumbnailList.GetFirstSelectedItemPosition();
	while (pos)
		selItems.push_back(m_thumbnailList.GetNextSelectedItem(pos));
	if (!selItems.empty())
	{
		std::sort(selItems.begin(), selItems.end());
		currentLogical = max(0, min(selItems.front(), static_cast<int>(activePages.size()) - 1));
		if (preferSelectedRange && selItems.size() > 1)
		{
			presetFrom = selItems.front() + 1;
			presetTo = min(static_cast<int>(activePages.size()), selItems.back() + 1);
		}
	}

	auto buildRotatedMatrix = [](const fz_rect& bounds, float scale, int rotation) -> fz_matrix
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
	};

	RunExportPagesToImages(
		this,
		static_cast<int>(activePages.size()),
		currentLogical,
		m_filePath,
		[this, &activePages](int idx, float& outW, float& outH) -> bool
		{
			if (idx < 0 || idx >= static_cast<int>(activePages.size()))
				return false;
			const PageInfo* pInfo = activePages[idx];
			const bool useCur = IsCurrentSourceFile(pInfo->sourceFile) && m_doc != nullptr;
			fz_document* pDoc = useCur ? m_doc : nullptr;
			fz_page* pPage = nullptr;
			bool ok = false;
			fz_var(pDoc);
			fz_var(pPage);
			fz_var(ok);
			fz_try(m_ctx)
			{
				if (!useCur)
					pDoc = OpenAuthenticatedSource(pInfo->sourceFile);
				if (!pDoc)
					fz_throw(m_ctx, FZ_ERROR_GENERIC, "Cannot open source");
				pPage = fz_load_page(m_ctx, pDoc, pInfo->sourcePageIndex);
				const fz_rect b = fz_bound_page(m_ctx, pPage);
				outW = b.x1 - b.x0;
				outH = b.y1 - b.y0;
				const int rot = ((pInfo->rotationAngle % 360) + 360) % 360;
				if (rot == 90 || rot == 270)
					std::swap(outW, outH);
				ok = (outW > 0.0f && outH > 0.0f);
			}
			fz_always(m_ctx)
			{
				if (pPage)
					fz_drop_page(m_ctx, pPage);
				if (!useCur && pDoc)
					fz_drop_document(m_ctx, pDoc);
			}
			fz_catch(m_ctx)
			{
				ok = false;
			}
			return ok;
		},
		[this, &activePages, &buildRotatedMatrix](int idx, float targetScale, double maxPixels,
			ExportBitmapBuffer& outBuffer) -> bool
		{
			outBuffer = ExportBitmapBuffer{};
			if (idx < 0 || idx >= static_cast<int>(activePages.size()) || targetScale <= 0.0f)
				return false;
			const PageInfo* pInfo = activePages[idx];
			const int normRot = ((pInfo->rotationAngle % 360) + 360) % 360;
			const bool useCur = IsCurrentSourceFile(pInfo->sourceFile) && m_doc != nullptr;

			fz_rect bounds = {};
			bool gotBounds = false;
			{
				fz_document* pDoc = useCur ? m_doc : nullptr;
				fz_page* pPage = nullptr;
				fz_var(pDoc);
				fz_var(pPage);
				fz_var(gotBounds);
				fz_try(m_ctx)
				{
					if (!useCur)
						pDoc = OpenAuthenticatedSource(pInfo->sourceFile);
					if (!pDoc)
						fz_throw(m_ctx, FZ_ERROR_GENERIC, "Cannot open source");
					pPage = fz_load_page(m_ctx, pDoc, pInfo->sourcePageIndex);
					bounds = fz_bound_page(m_ctx, pPage);
					gotBounds = true;
				}
				fz_always(m_ctx)
				{
					if (pPage)
						fz_drop_page(m_ctx, pPage);
					if (!useCur && pDoc)
						fz_drop_document(m_ctx, pDoc);
				}
				fz_catch(m_ctx)
				{
					gotBounds = false;
				}
			}
			if (!gotBounds)
				return false;

			const float origW = bounds.x1 - bounds.x0;
			const float origH = bounds.y1 - bounds.y0;
			const float effW = max(1.0f, (normRot == 90 || normRot == 270) ? origH : origW);
			const float effH = max(1.0f, (normRot == 90 || normRot == 270) ? origW : origH);

			float scale = targetScale;
			const double estPixels = static_cast<double>(effW) * effH * scale * scale;
			if (maxPixels > 0.0 && estPixels > maxPixels)
				scale *= static_cast<float>(std::sqrt(maxPixels / estPixels));

			const int width = max(1, static_cast<int>(effW * scale));
			const int height = max(1, static_cast<int>(effH * scale));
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
			fz_document* pDoc = useCur ? m_doc : nullptr;
			fz_page* pPage = nullptr;
			fz_pixmap* pPix = nullptr;
			fz_device* pDev = nullptr;
			fz_var(pDoc);
			fz_var(pPage);
			fz_var(pPix);
			fz_var(pDev);
			fz_var(rendered);
			fz_try(m_ctx)
			{
				if (!useCur)
					pDoc = OpenAuthenticatedSource(pInfo->sourceFile);
				if (!pDoc)
					fz_throw(m_ctx, FZ_ERROR_GENERIC, "Cannot open source");
				pPage = fz_load_page(m_ctx, pDoc, pInfo->sourcePageIndex);
				pPix = fz_new_pixmap_with_data(m_ctx, fz_device_bgr(m_ctx),
					width, height, nullptr, 1, stride, pSamples);
				fz_clear_pixmap_with_value(m_ctx, pPix, 0xff);
				const fz_matrix ctm = buildRotatedMatrix(bounds, scale, normRot);
				pDev = fz_new_draw_device(m_ctx, ctm, pPix);
				fz_run_page(m_ctx, pPage, pDev, fz_identity, nullptr);
				fz_close_device(m_ctx, pDev);
				rendered = true;
			}
			fz_always(m_ctx)
			{
				if (pDev)
					fz_drop_device(m_ctx, pDev);
				if (pPix)
					fz_drop_pixmap(m_ctx, pPix);
				if (pPage)
					fz_drop_page(m_ctx, pPage);
				if (!useCur && pDoc)
					fz_drop_document(m_ctx, pDoc);
			}
			fz_catch(m_ctx)
			{
				rendered = false;
			}
			return rendered;
		},
		nullptr,
		presetFrom,
		presetTo);
}

void CPDFEditDialog::OnBnClickedBtnReset()
{
	if (MessageBox(_T("确定要重置所有修改吗？"), _T("确认"), MB_YESNO | MB_ICONQUESTION) != IDYES)
		return;

	// 清理当前m_pages中的HBITMAP
	for (auto& page : m_pages)
	{
		if (page.hThumbnail)
		{
			::DeleteObject(page.hThumbnail);
			page.hThumbnail = nullptr;
		}
	}

	// 恢复到原始状态 - 深拷贝HBITMAP
	m_pages.clear();
	m_pages.reserve(m_originalPages.size());
	for (const auto& page : m_originalPages)
	{
		PageInfo restoredPage = page;
		// 深拷贝HBITMAP
		if (page.hThumbnail)
		{
			restoredPage.hThumbnail = (HBITMAP)::CopyImage(page.hThumbnail, IMAGE_BITMAP, 0, 0, LR_CREATEDIBSECTION);
		}
		m_pages.push_back(restoredPage);
	}

	// 恢复原始总页数
	m_totalPages = m_originalTotalPages;

	// 刷新列表
	RefreshThumbnailList();
	RecordEditState();
}

// 保存
void CPDFEditDialog::OnBnClickedBtnSave()
{
	// 弹出文件保存对话框（默认定位到当前文件路径，支持直接覆盖保存或另存为）
	LPCTSTR defaultPath = m_filePath.IsEmpty() ? _T("edited.pdf") : static_cast<LPCTSTR>(m_filePath);
	CFileDialog saveDlg(FALSE, _T("pdf"), defaultPath,
		OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST,
		_T("PDF文件 (*.pdf)|*.pdf||"), this);

	if (saveDlg.DoModal() != IDOK)
		return;

	m_savedFilePath = saveDlg.GetPathName();

	// 保存文件
	if (SaveToNewFile(m_savedFilePath))
	{
		MessageBox(_T("保存成功！"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		KillTimer(TIMER_VISIBLE_THUMBNAILS);
		EndDialog(IDOK);
	}
	else
	{
		m_savedFilePath.Empty();
	}
}

bool CPDFEditDialog::SaveToNewFile(const CString& newFilePath)
{
	if (!m_ctx)
		return false;

	pdf_write_options opts = pdf_default_write_options;
	opts.do_garbage = 3;

	volatile bool tempReady = false;
	CString tempFilePath;
	pdf_document* newPdf = nullptr;
	pdf_obj* catalogMetadata = nullptr;
	fz_var(newPdf);
	fz_var(catalogMetadata);
	std::map<CString, fz_document*> openDocs;
	std::map<pdf_document*, pdf_graft_map*> graftMaps;
	CString errorMsg;
	CString failedImagePath;

	// 在 fz_try 外部准备原文档保留页列表：
	// 同一原始页首次出现时通过 pdf_rearrange_pages 保留（保留目录/元数据）；
	// 再次导入自身产生的重复页通过 pdf_graft_mapped_page 独立拷贝，避免共享同一页面字典导致旋转互相影响。
	std::vector<int> originalPages;
	std::vector<bool> keepViaRearrange(m_pages.size(), false);
	std::set<int> seenOriginalPages;
	for (size_t i = 0; i < m_pages.size(); ++i)
	{
		const PageInfo& page = m_pages[i];
		if (!page.isDeleted && IsCurrentSourceFile(page.sourceFile) &&
			seenOriginalPages.insert(page.sourcePageIndex).second)
		{
			keepViaRearrange[i] = true;
			originalPages.push_back(page.sourcePageIndex);
		}
	}
	const bool hasOriginalPages = !originalPages.empty();

	fz_try(m_ctx)
	{
		if (hasOriginalPages)
		{
			fz_document* baseDoc = OpenAuthenticatedSource(m_filePath);
			if (!baseDoc)
				fz_throw(m_ctx, FZ_ERROR_GENERIC, "无法打开源PDF文档");
			newPdf = pdf_document_from_fz_document(m_ctx, baseDoc);
			if (!newPdf)
			{
				fz_drop_document(m_ctx, baseDoc);
				fz_throw(m_ctx, FZ_ERROR_GENERIC, "源文档不是有效的PDF格式");
			}
			pdf_obj* oldRoot = pdf_dict_get(m_ctx, pdf_trailer(m_ctx, newPdf), PDF_NAME(Root));
			catalogMetadata = pdf_keep_obj(m_ctx, pdf_dict_get(m_ctx, oldRoot, PDF_NAME(Metadata)));
			pdf_rearrange_pages(m_ctx, newPdf, static_cast<int>(originalPages.size()),
				originalPages.data());
			if (catalogMetadata)
			{
				pdf_obj* newRoot = pdf_dict_get(m_ctx, pdf_trailer(m_ctx, newPdf), PDF_NAME(Root));
				pdf_dict_put(m_ctx, newRoot, PDF_NAME(Metadata), catalogMetadata);
			}
		}
		else
		{
			// 原文档所有页均已删除时创建全新文档，避免继承原文件的加密/密码或受原路径失效影响
			newPdf = pdf_create_document(m_ctx);
		}

		// 复制未删除的页面（按当前顺序）
		int pageCount = 0;
		for (size_t i = 0; i < m_pages.size(); ++i)
		{
			const PageInfo& page = m_pages[i];
			if (page.isDeleted)
				continue;

			const int insertIndex = pageCount;
			pageCount++;
			if (keepViaRearrange[i])
				continue;

			if (IsImageFilePath(page.sourceFile))
			{
				failedImagePath = page.sourceFile;
				InsertImagePageToPdf(m_ctx, newPdf, insertIndex, page.sourceFile);
				failedImagePath.Empty();
			}
			else
			{
				fz_document* sourceDoc = nullptr;

				auto it = openDocs.find(page.sourceFile);
				if (it != openDocs.end()) {
					sourceDoc = it->second;
				}
				else {
					sourceDoc = OpenAuthenticatedSource(page.sourceFile);
					openDocs[page.sourceFile] = sourceDoc;
				}

				if (!sourceDoc)
					fz_throw(m_ctx, FZ_ERROR_GENERIC, "无法打开导入的源PDF文档");

				pdf_document* sourcePdf = pdf_document_from_fz_document(m_ctx, sourceDoc);
				if (!sourcePdf)
					fz_throw(m_ctx, FZ_ERROR_GENERIC, "导入的源文档不是有效的PDF格式");

				pdf_graft_map* graftMap = nullptr;
				auto mapIt = graftMaps.find(sourcePdf);
				if (mapIt != graftMaps.end())
				{
					graftMap = mapIt->second;
				}
				else
				{
					graftMap = pdf_new_graft_map(m_ctx, newPdf);
					graftMaps[sourcePdf] = graftMap;
				}
				pdf_graft_mapped_page(m_ctx, graftMap, insertIndex, sourcePdf, page.sourcePageIndex);
			}
		}
		int outputIndex = 0;
		for (const auto& page : m_pages)
		{
			if (page.isDeleted)
				continue;
			if (page.rotationAngle != 0)
			{
				pdf_obj* pageObj = pdf_lookup_page_obj(m_ctx, newPdf, outputIndex);
				if (pageObj)
				{
					pdf_obj* rotObj = pdf_dict_get_inheritable(m_ctx, pageObj, PDF_NAME(Rotate));
					int originalRotate = rotObj ? pdf_to_int(m_ctx, rotObj) : 0;
					pdf_dict_put_int(m_ctx, pageObj, PDF_NAME(Rotate),
						((originalRotate + page.rotationAngle) % 360 + 360) % 360);
				}
			}
			++outputIndex;
		}

		// 先写入临时文件并校验页数；待 fz_always 关闭所有源文件句柄后再执行覆盖替换。
		tempReady = WriteAndValidateTempPdf(m_ctx, newPdf, newFilePath, pageCount, opts,
			tempFilePath, hasOriginalPages ? &m_password : nullptr);
		if (!tempReady)
			errorMsg = _T("页面数量不符，或无法完成临时文件写入与验证。\n");
	}
	fz_always(m_ctx)
	{
		if (catalogMetadata)
			pdf_drop_obj(m_ctx, catalogMetadata);
		for (auto& pair : graftMaps) {
			if (pair.second) {
				pdf_drop_graft_map(m_ctx, pair.second);
			}
		}
		graftMaps.clear();
		// 清理：关闭所有打开的源文档（包括当前被覆盖的源文档句柄）
		for (auto& pair : openDocs) {
			if (pair.second) {
				fz_drop_document(m_ctx, pair.second);
			}
		}
		openDocs.clear();

		// 清理新文档（同时释放 OpenAuthenticatedSource(m_filePath) 持有的文件流）
		if (newPdf) {
			pdf_drop_document(m_ctx, newPdf);
			newPdf = nullptr;
		}
	}
	fz_catch(m_ctx)
	{
		const char* errMsg = fz_caught_message(m_ctx);
		CString errText = errMsg ? CString(CA2W(errMsg, CP_UTF8)) : _T("未知错误");
		CString caughtMsg;
		if (!failedImagePath.IsEmpty())
		{
			caughtMsg.Format(_T("  错误：无法处理图片页面 %s\n  MuPDF错误: %s\n"),
				static_cast<LPCTSTR>(failedImagePath), static_cast<LPCTSTR>(errText));
		}
		else
		{
			caughtMsg.Format(_T("MuPDF错误: %s\n"), static_cast<LPCTSTR>(errText));
		}
#ifdef _DEBUG
		TRACE(_T("%s"), static_cast<LPCTSTR>(caughtMsg));
#endif
		errorMsg += caughtMsg;

		tempReady = false;
	}

	bool success = false;
	if (tempReady)
	{
		success = FinalizeValidatedPdf(
			tempFilePath, newFilePath, m_onBeforeReplaceTarget, m_onAfterReplaceTarget);
		if (!success && errorMsg.IsEmpty())
			errorMsg = _T("目标文件正在被其他程序占用或无写入权限，无法覆盖保存。\n");
	}

	// 如果失败且有错误信息，显示给用户
	if (!success) {
		if (errorMsg.IsEmpty())
			errorMsg = _T("请检查源文件、页面数量及保存位置。\n");
		CString fullMsg = _T("保存失败！\n\n详细错误：\n") + errorMsg;
		MessageBox(fullMsg, _T("错误"), MB_OK | MB_ICONERROR);
	}

	return success;
}

// ========== 添加PDF功能 ==========

// 导入PDF文件
bool CPDFEditDialog::ImportPDF(const CString& pdfPath)
{
	if (!m_ctx)
		return false;

	fz_document* newDoc = nullptr;
	fz_var(newDoc);
	std::vector<char> password;
	volatile int pageCount = 0;
	bool promptForPassword = false;
	bool invalidPassword = false;
	for (;;)
	{
		if (promptForPassword)
		{
			CEditPasswordDialog dialog(pdfPath.Mid(pdfPath.ReverseFind(_T('\\')) + 1),
				invalidPassword, this);
			if (dialog.DoModal() != IDOK)
				return false;
			CW2A utf8Password(dialog.GetPassword(), CP_UTF8);
			const char* pUtf8Password = utf8Password;
			password.assign(pUtf8Password, pUtf8Password + std::strlen(pUtf8Password) + 1);
		}
		volatile bool failed = false;
		volatile bool needsPassword = false;
		CW2A utf8Path(pdfPath, CP_UTF8);
		fz_try(m_ctx)
		{
			newDoc = fz_open_document(m_ctx, utf8Path);
			if (!pdf_document_from_fz_document(m_ctx, newDoc))
				fz_throw(m_ctx, FZ_ERROR_GENERIC, "不是有效的PDF文档");
			if (fz_needs_password(m_ctx, newDoc))
			{
				const std::vector<char>* activePwd = !password.empty() ? &password :
					(IsCurrentSourceFile(pdfPath) && !m_password.empty() ? &m_password : nullptr);
				needsPassword = !activePwd || activePwd->empty() ||
					!fz_authenticate_password(m_ctx, newDoc, activePwd->data());
			}
			if (!needsPassword)
				pageCount = fz_count_pages(m_ctx, newDoc);
		}
		fz_catch(m_ctx)
		{
			failed = true;
		}
		if (needsPassword || failed)
		{
			if (newDoc)
				fz_drop_document(m_ctx, newDoc);
			newDoc = nullptr;
		}
		if (failed)
		{
			if (!password.empty())
				SecureZeroMemory(password.data(), password.size());
			MessageBox(_T("无法打开PDF文件！"), _T("错误"), MB_OK | MB_ICONERROR);
			return false;
		}
		if (!needsPassword)
			break;
		invalidPassword = promptForPassword;
		promptForPassword = true;
		if (!password.empty())
			SecureZeroMemory(password.data(), password.size());
		password.clear();
	}

	int newPageCount = static_cast<int>(pageCount);
	if (newPageCount <= 0) {
		fz_drop_document(m_ctx, newDoc);
		if (!password.empty())
			SecureZeroMemory(password.data(), password.size());
		MessageBox(_T("PDF文件为空！"), _T("错误"), MB_OK | MB_ICONERROR);
		return false;
	}
	if (!password.empty())
	{
		auto existing = m_importPasswords.find(pdfPath);
		if (existing != m_importPasswords.end() && !existing->second.empty())
			SecureZeroMemory(existing->second.data(), existing->second.size());
		m_importPasswords[pdfPath] = password;
		SecureZeroMemory(password.data(), password.size());
	}

	// 计算起始索引（添加到现有页面后面）
	int startIndex = m_totalPages;

	// 导入所有页面
	for (int i = 0; i < newPageCount; i++) {
		PageInfo newPage;
		newPage.originalIndex = startIndex + i;
		newPage.isDeleted = false;
		newPage.displayIndex = static_cast<int>(m_pages.size());
		newPage.sourceFile = pdfPath;       // 设置源文件路径
		newPage.sourcePageIndex = i;        // 在源文件中的页码

		newPage.hThumbnail = nullptr;
		m_pages.push_back(newPage);
	}

	// 更新总页数
	m_totalPages += newPageCount;

	// 关闭新文档
	fz_drop_document(m_ctx, newDoc);

	// 刷新列表
	RefreshThumbnailList();

	// 更新信息栏
	UpdateInfoBar();
	RecordEditState();

	return true;
}

// ========== 导入文件功能 ==========

// 导入文件（根据扩展名路由到PDF或图片导入）
bool CPDFEditDialog::ImportFile(const CString& filePath)
{
	CString ext = filePath.Right(4);
	ext.MakeLower();

	if (ext == _T(".pdf")) {
		return ImportPDF(filePath);
	}
	if (IsImageFilePath(filePath)) {
		return ImportImage(filePath);
	}

	MessageBox(_T("不支持的文件格式！"), _T("错误"), MB_OK | MB_ICONERROR);
	return false;
}

// 导入图片文件
bool CPDFEditDialog::ImportImage(const CString& imagePath)
{
	if (!m_ctx) return false;

	CW2A imagePathA(imagePath, CP_UTF8);
	fz_image* image = nullptr;
	fz_pixmap* tempPixmap = nullptr;
	fz_var(image);
	fz_var(tempPixmap);

	// 校验图片可被 MuPDF 正常解码；实际缩略图交由 RefreshThumbnailList -> RenderVisibleThumbnails 按需统一渲染为 220x280 卡片。
	fz_try(m_ctx)
	{
		image = fz_new_image_from_file(m_ctx, imagePathA);
		if (!image || image->w <= 0 || image->h <= 0)
			fz_throw(m_ctx, FZ_ERROR_GENERIC, "无法加载图片文件或图片尺寸无效");

		tempPixmap = fz_get_pixmap_from_image(m_ctx, image, NULL, NULL, NULL, NULL);
		if (!tempPixmap)
			fz_throw(m_ctx, FZ_ERROR_GENERIC, "无法从图片创建pixmap");
	}
	fz_always(m_ctx)
	{
		if (tempPixmap)
		{
			fz_drop_pixmap(m_ctx, tempPixmap);
			tempPixmap = nullptr;
		}
		if (image)
		{
			fz_drop_image(m_ctx, image);
			image = nullptr;
		}
	}
	fz_catch(m_ctx)
	{
		const char* errMsg = fz_caught_message(m_ctx);
		CString errText = errMsg ? CString(CA2W(errMsg, CP_UTF8)) : _T("未知错误");
		int errCode = fz_caught(m_ctx);
		CString errorDetails;
		errorDetails.Format(_T("导入图片失败！\n\n文件路径：%s\n\nMuPDF错误代码：%d\nMuPDF错误：%s\n\n建议：\n1. 该PNG图片可能使用了特殊的编码格式\n2. 尝试用画图工具重新保存图片\n3. 或转换为JPG格式"),
			static_cast<LPCTSTR>(imagePath), errCode, static_cast<LPCTSTR>(errText));
#ifdef _DEBUG
		TRACE(_T("%s\n"), static_cast<LPCTSTR>(errorDetails));
#endif
		MessageBox(errorDetails, _T("错误"), MB_OK | MB_ICONERROR);
		return false;
	}

	// 创建新的PageInfo
	PageInfo newPage;
	newPage.originalIndex = m_totalPages;
	newPage.isDeleted = false;
	newPage.displayIndex = static_cast<int>(m_pages.size());
	newPage.sourceFile = imagePath;
	newPage.sourcePageIndex = 0;  // 图片只有一页
	newPage.hThumbnail = nullptr;

	m_pages.push_back(newPage);
	m_totalPages++;

	// 刷新列表
	RefreshThumbnailList();
	UpdateInfoBar();
	RecordEditState();

	return true;
}

// 添加按钮点击
void CPDFEditDialog::OnBnClickedBtnAddPDF()
{
	// 弹出文件选择对话框，支持PDF和图片
	CFileDialog openDlg(TRUE, nullptr, nullptr,
		OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST,
		_T("所有支持的文件|*.pdf;*.jpg;*.jpeg;*.png;*.bmp|PDF文件 (*.pdf)|*.pdf|图片文件 (*.jpg;*.jpeg;*.png;*.bmp)|*.jpg;*.jpeg;*.png;*.bmp||"));

	if (openDlg.DoModal() != IDOK)
		return;

	CString filePath = openDlg.GetPathName();

	// 导入文件
	if (ImportFile(filePath)) {
		CString msg;
		msg.Format(_T("成功导入文件！\n当前总页数：%d"), m_totalPages);
		MessageBox(msg, _T("提示"), MB_OK | MB_ICONINFORMATION);
	}
}

class CEditedPreviewCanvas : public CWnd
{
public:
	void SetBitmap(HBITMAP hBitmap)
	{
		m_hBitmap = hBitmap;
		Invalidate(FALSE);
	}

private:
	afx_msg void OnPaint()
	{
		CPaintDC dc(this);
		CRect client;
		GetClientRect(&client);
		dc.FillSolidRect(&client, RGB(232, 235, 238));
		if (!m_hBitmap)
			return;
		BITMAP bitmap = { 0 };
		::GetObject(m_hBitmap, sizeof(bitmap), &bitmap);
		if (bitmap.bmWidth <= 0 || bitmap.bmHeight <= 0)
			return;
		float scale = min(static_cast<float>(client.Width() - 24) / bitmap.bmWidth,
			static_cast<float>(client.Height() - 24) / bitmap.bmHeight);
		if (scale <= 0)
			return;
		int width = static_cast<int>(bitmap.bmWidth * scale);
		int height = static_cast<int>(bitmap.bmHeight * scale);
		int x = (client.Width() - width) / 2;
		int y = (client.Height() - height) / 2;
		CDC sourceDC;
		sourceDC.CreateCompatibleDC(&dc);
		HBITMAP hOldBitmap = (HBITMAP)sourceDC.SelectObject(m_hBitmap);
		dc.SetStretchBltMode(HALFTONE);
		dc.StretchBlt(x, y, width, height, &sourceDC, 0, 0,
			bitmap.bmWidth, bitmap.bmHeight, SRCCOPY);
		sourceDC.SelectObject(hOldBitmap);
		dc.Draw3dRect(x - 1, y - 1, width + 2, height + 2,
			RGB(190, 195, 200), RGB(190, 195, 200));
	}

	DECLARE_MESSAGE_MAP()
	HBITMAP m_hBitmap = nullptr;
};

BEGIN_MESSAGE_MAP(CEditedPreviewCanvas, CWnd)
	ON_WM_PAINT()
END_MESSAGE_MAP()

class CEditedPDFPreviewDlg : public CDialogEx
{
public:
	CEditedPDFPreviewDlg(int pageCount, std::function<HBITMAP(int)> renderPage, CWnd* pParent)
		: CDialogEx(IDD_PROGRESS_DIALOG, pParent), m_pageCount(pageCount),
		m_renderPage(std::move(renderPage))
	{
	}

	~CEditedPDFPreviewDlg()
	{
		if (m_hBitmap)
			::DeleteObject(m_hBitmap);
	}

protected:
	BOOL OnInitDialog() override
	{
		CDialogEx::OnInitDialog();
		SetWindowText(_T("编辑结果预览"));
		ModifyStyle(0, WS_SYSMENU, SWP_FRAMECHANGED);
		for (int id : { IDC_PROGRESS_STATUS, IDC_PROGRESS_BAR, IDCANCEL })
		{
			CWnd* control = GetDlgItem(id);
			if (control && control->GetSafeHwnd())
				control->ShowWindow(SW_HIDE);
		}
		int width = min(850, GetSystemMetrics(SM_CXSCREEN) - 60);
		int height = min(700, GetSystemMetrics(SM_CYSCREEN) - 80);
		SetWindowPos(nullptr, 0, 0, width, height, SWP_NOMOVE | SWP_NOZORDER);
		CenterWindow();
		CRect client;
		GetClientRect(&client);
		CString canvasClass = AfxRegisterWndClass(CS_HREDRAW | CS_VREDRAW,
			::LoadCursor(nullptr, IDC_ARROW), (HBRUSH)(COLOR_WINDOW + 1));
		m_canvas.CreateEx(0, canvasClass, _T(""), WS_CHILD | WS_VISIBLE,
			CRect(12, 12, client.right - 12, client.bottom - 56), this, 2001);
		int center = client.Width() / 2;
		int footerTop = client.bottom - 40;
		m_btnPrev.Create(_T("上一页"), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
			CRect(center - 145, footerTop, center - 75, footerTop + 26), this, 2002);
		m_pageLabel.Create(_T(""), WS_CHILD | WS_VISIBLE | SS_CENTER,
			CRect(center - 70, footerTop + 5, center + 70, footerTop + 23), this);
		m_btnNext.Create(_T("下一页"), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
			CRect(center + 75, footerTop, center + 145, footerTop + 26), this, 2003);
		m_btnClose.Create(_T("关闭"), WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
			CRect(client.right - 82, footerTop, client.right - 12, footerTop + 26), this, 2004);
		CFont* font = GetFont();
		m_btnPrev.SetFont(font);
		m_btnNext.SetFont(font);
		m_btnClose.SetFont(font);
		m_pageLabel.SetFont(font);
		if (!ShowPage(0))
			EndDialog(IDCANCEL);
		return TRUE;
	}

	bool ShowPage(int index)
	{
		if (index < 0 || index >= m_pageCount)
			return false;
		HBITMAP hBitmap = m_renderPage(index);
		if (!hBitmap)
		{
			MessageBox(_T("无法渲染预览页面。"), _T("错误"), MB_OK | MB_ICONERROR);
			return false;
		}
		m_canvas.SetBitmap(hBitmap);
		if (m_hBitmap)
			::DeleteObject(m_hBitmap);
		m_hBitmap = hBitmap;
		m_currentPage = index;
		CString pageText;
		pageText.Format(_T("%d / %d"), index + 1, m_pageCount);
		m_pageLabel.SetWindowText(pageText);
		m_btnPrev.EnableWindow(index > 0);
		m_btnNext.EnableWindow(index + 1 < m_pageCount);
		return true;
	}

	void HandleWheel(short delta)
	{
		m_wheelRemainder += delta;
		while (m_wheelRemainder >= WHEEL_DELTA)
		{
			ShowPage(m_currentPage - 1);
			m_wheelRemainder -= WHEEL_DELTA;
		}
		while (m_wheelRemainder <= -WHEEL_DELTA)
		{
			ShowPage(m_currentPage + 1);
			m_wheelRemainder += WHEEL_DELTA;
		}
	}

	BOOL PreTranslateMessage(MSG* pMsg) override
	{
		if (pMsg->message == WM_MOUSEWHEEL)
		{
			HandleWheel(GET_WHEEL_DELTA_WPARAM(pMsg->wParam));
			return TRUE;
		}
		return CDialogEx::PreTranslateMessage(pMsg);
	}

	afx_msg BOOL OnMouseWheel(UINT, short zDelta, CPoint)
	{
		HandleWheel(zDelta);
		return TRUE;
	}

	afx_msg void OnPrev() { ShowPage(m_currentPage - 1); }
	afx_msg void OnNext() { ShowPage(m_currentPage + 1); }
	afx_msg void OnClosePreview() { EndDialog(IDCANCEL); }
	DECLARE_MESSAGE_MAP()

private:
	int m_pageCount;
	int m_currentPage = 0;
	int m_wheelRemainder = 0;
	HBITMAP m_hBitmap = nullptr;
	std::function<HBITMAP(int)> m_renderPage;
	CEditedPreviewCanvas m_canvas;
	CButton m_btnPrev;
	CButton m_btnNext;
	CButton m_btnClose;
	CStatic m_pageLabel;
};

BEGIN_MESSAGE_MAP(CEditedPDFPreviewDlg, CDialogEx)
	ON_WM_MOUSEWHEEL()
	ON_BN_CLICKED(2002, &CEditedPDFPreviewDlg::OnPrev)
	ON_BN_CLICKED(2003, &CEditedPDFPreviewDlg::OnNext)
	ON_BN_CLICKED(2004, &CEditedPDFPreviewDlg::OnClosePreview)
END_MESSAGE_MAP()

void CPDFEditDialog::OnBnClickedBtnPreview()
{
	std::vector<int> pageIndexes;
	for (size_t i = 0; i < m_pages.size(); ++i)
	{
		if (!m_pages[i].isDeleted)
			pageIndexes.push_back(static_cast<int>(i));
	}
	if (pageIndexes.empty())
	{
		MessageBox(_T("没有可预览的页面。"), _T("提示"), MB_OK | MB_ICONINFORMATION);
		return;
	}
	CEditedPDFPreviewDlg previewDlg(static_cast<int>(pageIndexes.size()),
		[this, pageIndexes](int index)
		{
			const PageInfo& page = m_pages[pageIndexes[index]];
			return RenderPreviewBitmap(page.sourceFile, page.sourcePageIndex, page.rotationAngle);
		}, this);
	previewDlg.DoModal();
}

void CPDFEditDialog::OnNMClick(NMHDR* pNMHDR, LRESULT* pResult)
{
	NM_LISTVIEW* pNMListView = (NM_LISTVIEW*)pNMHDR;
	*pResult = 0;
	int displayIndex = pNMListView->iItem;
	int action = HitPageAction(displayIndex, pNMListView->ptAction);
	switch (action)
	{
	case 0: RotatePage(displayIndex, -90); break;
	case 1: RotatePage(displayIndex, 90); break;
	}
}

// 列表选择变化
void CPDFEditDialog::OnItemChanged(NMHDR* pNMHDR, LRESULT* pResult)
{
	*pResult = 0;
	if (m_batchSelecting)
		return;
	NMLISTVIEW* pNMLV = reinterpret_cast<NMLISTVIEW*>(pNMHDR);
	if (pNMLV && (pNMLV->uChanged & LVIF_STATE) &&
		((pNMLV->uOldState ^ pNMLV->uNewState) & LVIS_SELECTED))
	{
		UpdateInfoBar();
	}
}

// 自定义绘制缩略图项：清晰呈现多选高亮边框、右上角可视化勾选框与拖拽落点指示线
void CPDFEditDialog::OnCustomDraw(NMHDR* pNMHDR, LRESULT* pResult)
{
	NMLVCUSTOMDRAW* pDraw = reinterpret_cast<NMLVCUSTOMDRAW*>(pNMHDR);
	if (pDraw->nmcd.dwDrawStage == CDDS_PREPAINT)
	{
		*pResult = CDRF_NOTIFYITEMDRAW;
		return;
	}
	if (pDraw->nmcd.dwDrawStage != CDDS_ITEMPREPAINT)
	{
		*pResult = CDRF_DODEFAULT;
		return;
	}

	int item = static_cast<int>(pDraw->nmcd.dwItemSpec);
	CRect bounds;
	CRect icon;
	if (item < 0 || item >= m_thumbnailList.GetItemCount() ||
		!m_thumbnailList.GetItemRect(item, &bounds, LVIR_BOUNDS) ||
		!m_thumbnailList.GetItemRect(item, &icon, LVIR_ICON))
	{
		*pResult = CDRF_SKIPDEFAULT;
		return;
	}

	CDC dc;
	dc.Attach(pDraw->nmcd.hdc);
	dc.FillSolidRect(&bounds, RGB(248, 248, 248));
	LVITEM state = { 0 };
	state.mask = LVIF_IMAGE;
	state.iItem = item;
	if (m_imageList.GetSafeHandle() && m_thumbnailList.GetItem(&state))
		m_imageList.Draw(&dc, state.iImage, icon.TopLeft(), ILD_NORMAL);

	// 绘制多选高亮边框（仅在非拖拽态且选中时，避免用户盲选删错页）
	const bool isSelected = !m_isDragging &&
		(m_thumbnailList.GetItemState(item, LVIS_SELECTED) & LVIS_SELECTED) != 0;
	if (isSelected)
	{
		CRect cardRect(icon.left + 2, icon.top + 2,
			icon.left + THUMBNAIL_WIDTH - 2, icon.top + THUMBNAIL_HEIGHT - 2);
		CPen selPen(PS_SOLID, 3, RGB(33, 150, 243));
		CPen* oldPen = dc.SelectObject(&selPen);
		CBrush* oldBrush = static_cast<CBrush*>(dc.SelectStockObject(NULL_BRUSH));
		dc.Rectangle(&cardRect);
		dc.SelectObject(oldBrush);
		dc.SelectObject(oldPen);
	}

	// 在卡片右上角绘制可视化勾选框（无需按住 Ctrl，单点即可勾选/取消多页）
	if (!m_isDragging)
	{
		Gdiplus::Graphics graphics(dc.GetSafeHdc());
		graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

		const float boxX = static_cast<float>(icon.left + PAGE_CHECKBOX_RECT.left) + 0.5f;
		const float boxY = static_cast<float>(icon.top + PAGE_CHECKBOX_RECT.top) + 0.5f;
		const float boxW = static_cast<float>(PAGE_CHECKBOX_RECT.Width() - 1);
		const float boxH = static_cast<float>(PAGE_CHECKBOX_RECT.Height() - 1);
		const float radius = 5.0f;

		Gdiplus::GraphicsPath boxPath;
		boxPath.AddArc(boxX, boxY, radius * 2, radius * 2, 180, 90);
		boxPath.AddArc(boxX + boxW - radius * 2, boxY, radius * 2, radius * 2, 270, 90);
		boxPath.AddArc(boxX + boxW - radius * 2, boxY + boxH - radius * 2, radius * 2, radius * 2, 0, 90);
		boxPath.AddArc(boxX, boxY + boxH - radius * 2, radius * 2, radius * 2, 90, 90);
		boxPath.CloseFigure();

		if (isSelected)
		{
			Gdiplus::SolidBrush fillBrush(Gdiplus::Color(255, 33, 150, 243));
			Gdiplus::Pen borderPen(Gdiplus::Color(255, 25, 118, 210), 1.5f);
			graphics.FillPath(&fillBrush, &boxPath);
			graphics.DrawPath(&borderPen, &boxPath);

			Gdiplus::Pen checkPen(Gdiplus::Color(255, 255, 255, 255), 2.5f);
			checkPen.SetStartCap(Gdiplus::LineCapRound);
			checkPen.SetEndCap(Gdiplus::LineCapRound);
			checkPen.SetLineJoin(Gdiplus::LineJoinRound);
			const Gdiplus::PointF checkPts[3] = {
				Gdiplus::PointF(boxX + boxW * 0.23f, boxY + boxH * 0.52f),
				Gdiplus::PointF(boxX + boxW * 0.43f, boxY + boxH * 0.72f),
				Gdiplus::PointF(boxX + boxW * 0.78f, boxY + boxH * 0.30f)
			};
			graphics.DrawLines(&checkPen, checkPts, 3);
		}
		else
		{
			Gdiplus::SolidBrush fillBrush(Gdiplus::Color(235, 255, 255, 255));
			Gdiplus::Pen borderPen(Gdiplus::Color(255, 160, 174, 190), 1.6f);
			graphics.FillPath(&fillBrush, &boxPath);
			graphics.DrawPath(&borderPen, &boxPath);
		}
	}

	// 绘制拖拽落点竖线指示条
	if (m_isDragging && item == m_dropIndex && item != m_dragIndex)
	{
		const int barWidth = 4;
		CRect barRect;
		if (m_dropIndex < m_dragIndex)
		{
			barRect = CRect(icon.left, icon.top + 4,
				icon.left + barWidth, icon.top + THUMBNAIL_HEIGHT - 4);
		}
		else
		{
			barRect = CRect(icon.left + THUMBNAIL_WIDTH - barWidth, icon.top + 4,
				icon.left + THUMBNAIL_WIDTH, icon.top + THUMBNAIL_HEIGHT - 4);
		}
		dc.FillSolidRect(&barRect, RGB(33, 150, 243));
	}

	dc.Detach();
	*pResult = CDRF_SKIPDEFAULT;
}

void CPDFEditDialog::OnOK()
{
	// 不做任何操作，由保存按钮触发
}

void CPDFEditDialog::OnCancel()
{
	CancelDragOperation();
	KillTimer(TIMER_VISIBLE_THUMBNAILS);
	CDialogEx::OnCancel();
}

void CPDFEditDialog::CleanupThumbnails()
{
	// 清理所有位图
	for (auto& page : m_pages)
	{
		if (page.hThumbnail)
		{
			::DeleteObject(page.hThumbnail);
			page.hThumbnail = nullptr;
		}
	}

	// 清理原始页面的位图
	for (auto& page : m_originalPages)
	{
		if (page.hThumbnail)
		{
			::DeleteObject(page.hThumbnail);
			page.hThumbnail = nullptr;
		}
	}

	// 清理ImageList
	if (m_imageList.GetSafeHandle())
	{
		m_imageList.DeleteImageList();
	}
}
