// PDFCompress.h: 本地智能 PDF 压缩对话框与后台压缩引擎接口
//

#pragma once

#include <afxwin.h>
#include <afxdialogex.h>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <vector>
#include "resource.h"

// 四档预设压缩模式
enum class PDFCompressPreset : int
{
	Standard = 0,    // 标准压缩（推荐：约 150 DPI，兼顾清晰度与高压缩率）
	HighQuality = 1, // 高清压缩（约 300 DPI，保留细节，兼顾打印）
	Extreme = 2,     // 极限压缩（约 96 DPI，最大化缩减文件体积）
	Lossless = 3     // 纯无损瘦身（不降图片分辨率，仅去重对象与重压缩流）
};

// 压缩执行结果信息
struct PDFCompressResult
{
	bool succeeded = false;
	bool cancelled = false;
	bool keptOriginalFile = false;
	CString outputFilePath;
	uint64_t originalBytes = 0;
	uint64_t compressedBytes = 0;
	int recompressedImageCount = 0;
	CString errorMessage;
};

// 格式化字节大小为可读字符串（如 "328.4 MB" / "856.2 KB"）
CString FormatPdfFileSizeText(uint64_t bytes);

// PDF 压缩档位选择对话框
class CPDFCompressDlg : public CDialogEx
{
public:
	CPDFCompressDlg(
		const CString& docFileName,
		int totalPages,
		uint64_t fileSizeBytes,
		PDFCompressPreset initialPreset = PDFCompressPreset::Standard,
		CWnd* pParent = nullptr);
	virtual ~CPDFCompressDlg();
	void ConfigureSizePreview(const CString& sourceFilePath,
		const std::vector<char>& password, const std::map<int, int>& viewerRotations);

	enum { IDD = IDD_COMPRESS_PDF_DIALOG };

	PDFCompressPreset GetSelectedPreset() const { return m_preset; }

protected:
	virtual void DoDataExchange(CDataExchange* pDX) override;
	virtual BOOL OnInitDialog() override;
	virtual void OnOK() override;
	virtual void OnCancel() override;

	afx_msg void OnPresetChanged();
	afx_msg void OnTimer(UINT_PTR nIDEvent);
	DECLARE_MESSAGE_MAP()

private:
	CString m_docFileName;
	int m_totalPages;
	uint64_t m_fileSizeBytes;
	PDFCompressPreset m_preset;

	CStatic m_staticDocInfo;
	CButton m_radioStandard;
	CButton m_radioHigh;
	CButton m_radioExtreme;
	CButton m_radioLossless;
	CStatic m_staticModeDesc;

	PDFCompressPreset readCurrentPresetFromRadios() const;
	void updateModeDescription();
	void startNextSizePreview();
	void finishSizePreview(int dialogResult);
	struct SizePreviewState;
	std::unique_ptr<SizePreviewState> m_sizePreview;
};

// 弹出压缩设置与保存路径对话框，并在后台线程中对当前文档执行本地压缩
bool RunCompressDocumentDialog(
	CWnd* pParent,
	const CString& sourceFilePath,
	const CString& displayFileName,
	int totalPages,
	const std::vector<char>& password,
	const std::map<int, int>& viewerRotations,
	const std::function<void(const CString&)>& onBeforeReplaceTarget,
	const std::function<void(const CString&, bool)>& onAfterReplaceTarget,
	PDFCompressResult& outResult);
