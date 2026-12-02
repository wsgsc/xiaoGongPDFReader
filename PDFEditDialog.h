// PDFEditDialog.h: PDF页面编辑对话框头文件
// 用于编辑PDF页面顺序和删除页面

#pragma once
#include "afxdialogex.h"
#include "resource.h"
#include <mupdf/fitz.h>
#include <functional>
#include <vector>
#include <map>

// 页面信息结构
struct PageInfo {
	int originalIndex;      // 原始页码（从0开始）
	bool isDeleted;         // 是否被删除
	bool isDragging;        // 是否正在被拖拽（用于显示占位虚影）
	HBITMAP hThumbnail;     // 缩略图句柄
	int displayIndex;       // 当前显示索引
	CString sourceFile;     // 源PDF文件路径（用于多文档合并）
	int sourcePageIndex;    // 在源文件中的页码
	int rotationAngle;      // 旋转角度（0, 90, 180, 270）

	PageInfo() : originalIndex(0), isDeleted(false), isDragging(false), hThumbnail(nullptr), displayIndex(0), sourcePageIndex(0), rotationAngle(0) {}
	PageInfo(int index) : originalIndex(index), isDeleted(false), isDragging(false), hThumbnail(nullptr), displayIndex(index), sourcePageIndex(index), rotationAngle(0) {}
};

// CPDFEditDialog 对话框
class CPDFEditDialog : public CDialogEx
{
	DECLARE_DYNAMIC(CPDFEditDialog)

public:
	CPDFEditDialog(fz_context* ctx, fz_document* doc, const CString& filePath,
		const std::vector<char>& password, CWnd* pParent = nullptr);
	virtual ~CPDFEditDialog();

	enum { IDD = IDD_PDF_EDIT_DIALOG };

	CString GetSavedFilePath() const { return m_savedFilePath; }
	void SetInitialSelectSaveMode(bool autoOpen, int currentPageZeroBased = 0)
	{
		m_autoOpenSelectSave = autoOpen;
		m_initialCurrentPage = currentPageZeroBased;
	}
	void SetTargetFileHandlers(
		std::function<void(const CString&)> onBeforeReplace,
		std::function<void(const CString&, bool)> onAfterReplace)
	{
		m_onBeforeReplaceTarget = std::move(onBeforeReplace);
		m_onAfterReplaceTarget = std::move(onAfterReplace);
	}
	void RebindBorrowedDocument(fz_document* doc) { m_doc = doc; }

protected:
	virtual void DoDataExchange(CDataExchange* pDX);
	virtual BOOL OnInitDialog();
	virtual void OnOK();
	virtual void OnCancel();
	virtual BOOL PreTranslateMessage(MSG* pMsg);

	DECLARE_MESSAGE_MAP()

private:
	// MuPDF对象（不拥有，由外部管理）
	fz_context* m_ctx;
	fz_document* m_doc;
	CString m_filePath;
	std::vector<char> m_password;
	std::map<CString, std::vector<char>> m_importPasswords;
	int m_totalPages;
	fz_document* OpenAuthenticatedSource(const CString& path);

	// 控件
	CListCtrl m_thumbnailList;
	CButton m_btnSave;
	CButton m_btnSaveSelected;
	CButton m_btnReset;
	CButton m_btnPreview;
	CButton m_btnUndo;
	CButton m_btnRedo;
	CButton m_btnAddPDF;
	CButton m_btnSelectAll;
	CButton m_btnInvertSel;
	CButton m_btnClearSel;
	CButton m_btnExportImg;
	CStatic m_staticInfo;
	bool m_autoOpenSelectSave = false;
	int m_initialCurrentPage = 0;
	bool m_batchSelecting = false;

	// 页面数据
	std::vector<PageInfo> m_pages;
	std::vector<PageInfo> m_originalPages;  // 用于重置
	int m_originalTotalPages;  // 原始总页数（用于重置）
	struct EditState
	{
		std::vector<PageInfo> pages;
		int totalPages;
	};
	std::vector<EditState> m_history;
	size_t m_historyIndex = 0;
	static const size_t HISTORY_LIMIT = 51;
	void RecordEditState();
	void RestoreEditState(size_t index);
	void UpdateHistoryButtons();

	// 拖拽相关
	bool m_isDragging;              // 是否正在拖拽
	int m_dragIndex;                // 被拖拽项的索引
	int m_dropIndex;                // 当前drop位置
	int m_lastDropIndex;            // 上次的drop位置
	CImageList* m_pDragImage;       // 拖拽图像
	PageInfo m_draggedPage;         // 被拖拽的页面信息（临时保存）
	int m_draggedPageOriginalPos;   // 被拖拽页面的原始位置（在m_pages中的索引）

	// 自动滚动
	int m_autoScrollSpeed;          // 自动滚动速度
	CPoint m_lastMousePoint;        // 最后鼠标位置

	// 定时器ID
	enum {
		TIMER_AUTO_SCROLL = 2,      // 自动滚动定时器
		TIMER_VISIBLE_THUMBNAILS = 3
	};

	// 常量定义
	static const int AUTO_SCROLL_ZONE = 50;   // 自动滚动触发区域（像素）

	// 保存结果
	CString m_savedFilePath;
	std::function<void(const CString&)> m_onBeforeReplaceTarget;
	std::function<void(const CString&, bool)> m_onAfterReplaceTarget;

	// ImageList 与缩略图槽位 LRU 复用池（槽位 0 固定为占位图）
	CImageList m_imageList;
	static const int THUMBNAIL_SLOT_LIMIT = 80;
	struct ThumbnailSlot
	{
		int displayIndex;
		unsigned long long lastUsed;
		ThumbnailSlot() : displayIndex(-1), lastUsed(0) {}
	};
	std::vector<ThumbnailSlot> m_thumbnailSlots;
	unsigned long long m_thumbnailUseTick;

	// 初始化和渲染
	bool IsCurrentSourceFile(const CString& sourceFile) const;
	HBITMAP RenderPageCardBitmap(fz_document* doc, int pageIndex, int rotationAngle);
	int AcquireThumbnailImageSlot(int displayIndex, HBITMAP hActionBitmap, int firstVisible,
		int lastVisible, std::vector<PageInfo*>& visiblePages);
	void InitializeThumbnailList();
	void LayoutThumbnailItems();
	void LoadAllThumbnails();
	void ResetThumbnailImageList();
	void RenderVisibleThumbnails();
	HBITMAP RenderThumbnail(int pageNumber, int currentPos, int originalPos, int rotationAngle = 0);
	HBITMAP RenderThumbnailFromSource(const CString& sourceFile, int pageIndex, int currentPos, int originalPos, int rotationAngle = 0);
	HBITMAP RenderPreviewBitmap(const CString& sourceFile, int pageIndex, int rotationAngle = 0);
	void RefreshThumbnailList();
	void UpdateInfoBar();
	void UpdateSelectionButtons();
	HBITMAP CreateActionThumbnail(HBITMAP hThumbnail, int currentPos, int originalPos);
	int GetPageIndex(int displayIndex) const;
	int HitPageAction(int displayIndex, CPoint point);
	bool HitPageCheckbox(int displayIndex, CPoint point) const;
	std::vector<int> GetSelectedDisplayIndices() const;
	void ApplySelectedDisplayIndices(const std::vector<int>& displayIndices);
	void RotatePage(int displayIndex, int angle);

	// 拖拽功能
	afx_msg void OnBeginDrag(NMHDR* pNMHDR, LRESULT* pResult);
	afx_msg void OnMouseMove(UINT nFlags, CPoint point);
	afx_msg void OnLButtonUp(UINT nFlags, CPoint point);
	afx_msg void OnCaptureChanged(CWnd* pWnd);
	afx_msg void OnCancelMode();
	afx_msg void OnTimer(UINT_PTR nIDEvent);
	afx_msg void OnNMRClick(NMHDR* pNMHDR, LRESULT* pResult);

	// 拖拽辅助函数
	void EndDragOperation();
	void CancelDragOperation();
	int CalculateInsertIndex(CPoint point);
	void UpdateInsertIndex(CPoint point);
	void HandleAutoScroll(CPoint point);
	HBITMAP CreatePlaceholderBitmap();  // 创建占位虚影位图

	// 删除功能
	void DeleteSelectedPages();

	// 提取功能
	void ExtractSelectedPages();

	// 交换功能
	void SwapSelectedPages();

	// 旋转功能
	void RotateSelectedPages(int angle);

	// 保存与导出图片功能
	afx_msg void OnBnClickedBtnSave();
	afx_msg void OnBnClickedBtnSaveSelected();
	afx_msg void OnBnClickedBtnSelectAll();
	afx_msg void OnBnClickedBtnInvertSel();
	afx_msg void OnBnClickedBtnClearSel();
	afx_msg void OnBnClickedBtnExportImages();
	afx_msg LRESULT OnAutoOpenSelectSave(WPARAM wParam, LPARAM lParam);
	void ExportEditedPagesToImages(bool preferSelectedRange);
	bool PromptAndSavePagesAsNewPdf(const std::vector<int>& displayIndices);
	bool SavePagesToNewPdfFile(const std::vector<PageInfo>& pagesToExtract,
		const CString& outputPath, CString& outErrorMsg);
	CString BuildDefaultSelectedPdfPath(const std::vector<int>& displayIndices) const;
	bool SaveToNewFile(const CString& newFilePath);

	// 添加PDF功能
	afx_msg void OnBnClickedBtnAddPDF();
	bool ImportPDF(const CString& pdfPath);
	bool ImportImage(const CString& imagePath);
	bool ImportFile(const CString& filePath);

	// 重置功能
	afx_msg void OnBnClickedBtnReset();
	afx_msg void OnBnClickedBtnPreview();
	afx_msg void OnBnClickedBtnUndo();
	afx_msg void OnBnClickedBtnRedo();

	afx_msg void OnNMClick(NMHDR* pNMHDR, LRESULT* pResult);

	// 列表选择变化
	afx_msg void OnItemChanged(NMHDR* pNMHDR, LRESULT* pResult);

	// 自定义绘制（用于绘制拖拽占位虚影）
	afx_msg void OnCustomDraw(NMHDR* pNMHDR, LRESULT* pResult);

	// 资源清理
	void CleanupThumbnails();
};
