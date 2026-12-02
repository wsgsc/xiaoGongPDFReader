// PDFCompress.cpp: 本地智能 PDF 压缩对话框与后台压缩引擎实现
//

#include "pch.h"
#include "framework.h"
#include <afxmt.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <vector>
#include <mupdf/fitz.h>
#include <mupdf/pdf.h>
#include "resource.h"
#include "PDFCompress.h"
#include "PDFDocument.h"
#include "ProgressDlg.h"

#ifdef _DEBUG
#define new DEBUG_NEW
#endif

namespace
{
#ifdef _WIN64
	constexpr size_t COMPRESS_STORE_LIMIT = 64u * 1024u * 1024u;
#else
	constexpr size_t COMPRESS_STORE_LIMIT = 32u * 1024u * 1024u;
#endif

	constexpr size_t MIN_RECOMPRESS_STREAM_BYTES = 4096u;
	constexpr size_t MIN_SMASK_STREAM_BYTES = 16384u;
	constexpr size_t MIN_SAVED_BYTES_THRESHOLD = 64u;
	constexpr int MAX_RESAMPLED_IMAGE_DIM = 12000;

	struct CompressPresetParams
	{
		bool losslessOnly = false;
		float colorThresholdDpi = 180.0f;
		float colorTargetDpi = 150.0f;
		int jpegQuality = 75;
		float bitonalThresholdDpi = 360.0f;
		float bitonalTargetDpi = 300.0f;
	};

	CompressPresetParams GetPresetParams(PDFCompressPreset preset)
	{
		CompressPresetParams params;
		switch (preset)
		{
		case PDFCompressPreset::HighQuality:
			params.losslessOnly = false;
			params.colorThresholdDpi = 350.0f;
			params.colorTargetDpi = 300.0f;
			params.jpegQuality = 85;
			params.bitonalThresholdDpi = 600.0f;
			params.bitonalTargetDpi = 450.0f;
			break;

		case PDFCompressPreset::Extreme:
			params.losslessOnly = false;
			params.colorThresholdDpi = 115.0f;
			params.colorTargetDpi = 96.0f;
			params.jpegQuality = 58;
			params.bitonalThresholdDpi = 240.0f;
			params.bitonalTargetDpi = 200.0f;
			break;

		case PDFCompressPreset::Lossless:
			params.losslessOnly = true;
			break;

		case PDFCompressPreset::Standard:
		default:
			params.losslessOnly = false;
			params.colorThresholdDpi = 180.0f;
			params.colorTargetDpi = 150.0f;
			params.jpegQuality = 75;
			params.bitonalThresholdDpi = 360.0f;
			params.bitonalTargetDpi = 300.0f;
			break;
		}
		return params;
	}

	std::vector<char> WideToUtf8(const CString& text)
	{
		if (text.IsEmpty())
			return { '\0' };
		const int len = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
		if (len <= 0)
			return { '\0' };
		std::vector<char> buf(static_cast<size_t>(len), 0);
		::WideCharToMultiByte(CP_UTF8, 0, text, -1, buf.data(), len, nullptr, nullptr);
		return buf;
	}

	CString Utf8ToWide(const char* pUtf8)
	{
		if (!pUtf8 || !*pUtf8)
			return CString();
		const int len = ::MultiByteToWideChar(CP_UTF8, 0, pUtf8, -1, nullptr, 0);
		if (len <= 1)
			return CString();
		CString out;
		LPWSTR pBuf = out.GetBuffer(len);
		::MultiByteToWideChar(CP_UTF8, 0, pUtf8, -1, pBuf, len);
		out.ReleaseBuffer();
		return out;
	}

	bool QueryPdfFileSizeBytes(const CString& filePath, uint64_t& outBytes)
	{
		outBytes = 0;
		if (filePath.IsEmpty())
			return false;

		WIN32_FILE_ATTRIBUTE_DATA fad = {};
		if (!::GetFileAttributesEx(filePath, GetFileExInfoStandard, &fad))
		{
			const CString extPath = ToExtendedWin32Path(NormalizeFullFilePath(filePath));
			if (!::GetFileAttributesEx(extPath, GetFileExInfoStandard, &fad))
				return false;
		}
		if ((fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
			return false;

		outBytes = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
			static_cast<uint64_t>(fad.nFileSizeLow);
		return true;
	}

	bool CopyPdfFileExact(const CString& srcPath, const CString& dstPath)
	{
		if (srcPath.IsEmpty() || dstPath.IsEmpty())
			return false;
		if (::CopyFile(srcPath, dstPath, FALSE) != FALSE)
			return true;

		const CString extSrc = ToExtendedWin32Path(NormalizeFullFilePath(srcPath));
		const CString extDst = ToExtendedWin32Path(NormalizeFullFilePath(dstPath));
		return ::CopyFile(extSrc, extDst, FALSE) != FALSE;
	}

	CString BuildDefaultCompressedPdfPath(const CString& sourceFilePath)
	{
		if (sourceFilePath.IsEmpty())
			return _T("已压缩文档.pdf");

		const int slash = max(sourceFilePath.ReverseFind(_T('\\')),
			sourceFilePath.ReverseFind(_T('/')));
		const int dot = sourceFilePath.ReverseFind(_T('.'));
		if (dot > slash && dot > 0)
			return sourceFilePath.Left(dot) + _T("_已压缩.pdf");

		return sourceFilePath + _T("_已压缩.pdf");
	}

	bool HasAnyNonZeroRotation(const std::map<int, int>& rotations)
	{
		for (const auto& kv : rotations)
		{
			if (((kv.second % 360) + 360) % 360 != 0)
				return true;
		}
		return false;
	}

	enum class PixmapColorKind
	{
		Color = 0,
		Gray = 1,
		Bitonal = 2
	};

	// 检测解码后像素图的真实色彩属性（纯黑白二值 / 纯灰阶 / 彩色）
	// 许多扫描仪会将黑白文字页存成 24-bit RGB，识别为 Gray/Bitonal 后体积可额外缩减 60%~90%
	PixmapColorKind ClassifyPixmap(fz_context* pCtx, const fz_pixmap* pPix)
	{
		if (!pPix || !pPix->samples || pPix->w <= 0 || pPix->h <= 0)
			return PixmapColorKind::Color;
		if (pPix->s > 0 || pPix->alpha > 0)
			return PixmapColorKind::Color;

		const int w = pPix->w;
		const int h = pPix->h;
		const int n = pPix->n;
		const ptrdiff_t rowSkip = pPix->stride - static_cast<ptrdiff_t>(w) * n;
		const unsigned char* s = pPix->samples;

		if (fz_colorspace_is_gray(pCtx, pPix->colorspace) && n == 1)
		{
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x, ++s)
				{
					const unsigned char v = *s;
					if (v != 0 && v != 255)
						return PixmapColorKind::Gray;
				}
				s += rowSkip;
			}
			return PixmapColorKind::Bitonal;
		}

		if (fz_colorspace_is_rgb(pCtx, pPix->colorspace) && n == 3)
		{
			bool allBitonal = true;
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x, s += 3)
				{
					const unsigned char r = s[0];
					const unsigned char g = s[1];
					const unsigned char b = s[2];
					if (r != g || r != b)
						return PixmapColorKind::Color;
					if (r != 0 && r != 255)
						allBitonal = false;
				}
				s += rowSkip;
			}
			return allBitonal ? PixmapColorKind::Bitonal : PixmapColorKind::Gray;
		}

		if (fz_colorspace_is_cmyk(pCtx, pPix->colorspace) && n == 4)
		{
			bool allBitonal = true;
			for (int y = 0; y < h; ++y)
			{
				for (int x = 0; x < w; ++x, s += 4)
				{
					if (s[0] != 0 || s[1] != 0 || s[2] != 0)
						return PixmapColorKind::Color;
					if (s[3] != 0 && s[3] != 255)
						allBitonal = false;
				}
				s += rowSkip;
			}
			return allBitonal ? PixmapColorKind::Bitonal : PixmapColorKind::Gray;
		}

		return PixmapColorKind::Color;
	}

	struct GatheredImageEntry
	{
		int objNum = 0;
		int gen = 0;
		float minDpi = 1.0e9f;
		bool hasPlacement = false;
		bool smaskHasMatte = false;
	};

	struct GatherImageContext
	{
		std::map<int, GatheredImageEntry> imagesByNum;
		std::map<int, float> smaskMinDpiByNum;
		std::set<int> smaskObjNums;
		std::set<int> explicitMaskObjNums;
	};

	float ComputeEffectiveDpiFromCtm(const fz_matrix& ctm, int imgW, int imgH)
	{
		if (imgW <= 0 || imgH <= 0)
			return 0.0f;

		const float expX = std::sqrt(ctm.a * ctm.a + ctm.b * ctm.b);
		const float expY = std::sqrt(ctm.c * ctm.c + ctm.d * ctm.d);
		if (expX < 0.05f || expY < 0.05f)
			return 0.0f;

		const float dpiX = static_cast<float>(imgW) * 72.0f / expX;
		const float dpiY = static_cast<float>(imgH) * 72.0f / expY;
		return min(dpiX, dpiY);
	}

	void RecordImageObjectUsage(
		fz_context* pCtx,
		GatherImageContext& gatherCtx,
		pdf_obj* pImObj,
		int imgW,
		int imgH,
		float effDpi)
	{
		if (!pImObj)
			return;
		const int num = pdf_to_num(pCtx, pImObj);
		const int gen = pdf_to_gen(pCtx, pImObj);
		if (num <= 0 || imgW <= 0 || imgH <= 0)
			return;

		GatheredImageEntry& entry = gatherCtx.imagesByNum[num];
		entry.objNum = num;
		entry.gen = gen;
		if (effDpi > 0.1f && effDpi < entry.minDpi)
		{
			entry.minDpi = effDpi;
			entry.hasPlacement = true;
		}

		pdf_obj* pSmask = pdf_dict_get(pCtx, pImObj, PDF_NAME(SMask));
		if (pSmask && pdf_is_dict(pCtx, pSmask))
		{
			const int smaskNum = pdf_to_num(pCtx, pSmask);
			if (smaskNum > 0)
			{
				gatherCtx.smaskObjNums.insert(smaskNum);
				if (pdf_is_array(pCtx, pdf_dict_get(pCtx, pSmask, PDF_NAME(Matte))))
				{
					entry.smaskHasMatte = true;
				}
				else if (effDpi > 0.1f)
				{
					auto it = gatherCtx.smaskMinDpiByNum.find(smaskNum);
					if (it == gatherCtx.smaskMinDpiByNum.end() || effDpi < it->second)
						gatherCtx.smaskMinDpiByNum[smaskNum] = effDpi;
				}
			}
		}

		pdf_obj* pMask = pdf_dict_get(pCtx, pImObj, PDF_NAME(Mask));
		if (pMask && pdf_is_dict(pCtx, pMask))
		{
			const int maskNum = pdf_to_num(pCtx, pMask);
			if (maskNum > 0)
				gatherCtx.explicitMaskObjNums.insert(maskNum);
		}
	}

	// 只读轻量级 PDF 指令处理器：仅跟踪 q/Q/cm 变换矩阵与 Do 图像/表单引用，零内存分配、零对象修改
	struct GatherDpiProcessor
	{
		pdf_processor super;
		pdf_document* pDoc;
		GatherImageContext* pGather;
		fz_matrix curCtm;
		fz_matrix ctmStack[64];
		int ctmDepth;
		pdf_obj* rdbStack[32];
		int rdbDepth;
		int formStack[16];
		int formDepth;
	};

	void GatherProcPushResources(fz_context* /*pCtx*/, pdf_processor* pProc, pdf_obj* pRes)
	{
		GatherDpiProcessor* p = reinterpret_cast<GatherDpiProcessor*>(pProc);
		if (p->rdbDepth < static_cast<int>(_countof(p->rdbStack)))
			p->rdbStack[p->rdbDepth++] = pRes;
	}

	pdf_obj* GatherProcPopResources(fz_context* pCtx, pdf_processor* pProc)
	{
		GatherDpiProcessor* p = reinterpret_cast<GatherDpiProcessor*>(pProc);
		if (p->rdbDepth <= 0)
			return nullptr;
		pdf_obj* pRes = p->rdbStack[--p->rdbDepth];
		return pdf_keep_obj(pCtx, pRes);
	}

	void GatherProcOpSave(fz_context* /*pCtx*/, pdf_processor* pProc)
	{
		GatherDpiProcessor* p = reinterpret_cast<GatherDpiProcessor*>(pProc);
		if (p->ctmDepth < static_cast<int>(_countof(p->ctmStack)))
			p->ctmStack[p->ctmDepth] = p->curCtm;
		++p->ctmDepth;
	}

	void GatherProcOpRestore(fz_context* /*pCtx*/, pdf_processor* pProc)
	{
		GatherDpiProcessor* p = reinterpret_cast<GatherDpiProcessor*>(pProc);
		if (p->ctmDepth > 0)
		{
			--p->ctmDepth;
			if (p->ctmDepth < static_cast<int>(_countof(p->ctmStack)))
				p->curCtm = p->ctmStack[p->ctmDepth];
		}
	}

	void GatherProcOpConcat(fz_context* /*pCtx*/, pdf_processor* pProc,
		float a, float b, float c, float d, float e, float f)
	{
		GatherDpiProcessor* p = reinterpret_cast<GatherDpiProcessor*>(pProc);
		p->curCtm = fz_concat(fz_make_matrix(a, b, c, d, e, f), p->curCtm);
	}

	void GatherProcOpDoImage(fz_context* pCtx, pdf_processor* pProc,
		const char* pName, fz_image* /*pUnusedImage*/)
	{
		GatherDpiProcessor* p = reinterpret_cast<GatherDpiProcessor*>(pProc);
		if (!p->pGather || !pName || !*pName || p->rdbDepth <= 0)
			return;

		const int topIdx = min(p->rdbDepth - 1, static_cast<int>(_countof(p->rdbStack)) - 1);
		pdf_obj* pCurRdb = p->rdbStack[topIdx];
		pdf_obj* pXObjDict = pdf_dict_get(pCtx, pCurRdb, PDF_NAME(XObject));
		pdf_obj* pImObj = pdf_dict_gets(pCtx, pXObjDict, pName);
		if (!pImObj)
			return;

		const int w = pdf_to_int(pCtx, pdf_dict_geta(pCtx, pImObj, PDF_NAME(Width), PDF_NAME(W)));
		const int h = pdf_to_int(pCtx, pdf_dict_geta(pCtx, pImObj, PDF_NAME(Height), PDF_NAME(H)));
		if (w <= 0 || h <= 0)
			return;

		const float dpi = ComputeEffectiveDpiFromCtm(p->curCtm, w, h);
		RecordImageObjectUsage(pCtx, *p->pGather, pImObj, w, h, dpi);
	}

	void GatherProcOpDoForm(fz_context* pCtx, pdf_processor* pProc,
		const char* /*pName*/, pdf_obj* pFormXObj)
	{
		GatherDpiProcessor* p = reinterpret_cast<GatherDpiProcessor*>(pProc);
		if (!pFormXObj || p->formDepth >= static_cast<int>(_countof(p->formStack)))
			return;

		const int formNum = pdf_to_num(pCtx, pFormXObj);
		if (formNum > 0)
		{
			for (int i = 0; i < p->formDepth; ++i)
			{
				if (p->formStack[i] == formNum)
					return; // 防止递归循环引用
			}
		}

		pdf_obj* pFormRes = pdf_dict_get(pCtx, pFormXObj, PDF_NAME(Resources));
		if (!pFormRes && p->rdbDepth > 0)
		{
			const int topIdx = min(p->rdbDepth - 1, static_cast<int>(_countof(p->rdbStack)) - 1);
			pFormRes = p->rdbStack[topIdx];
		}

		const fz_matrix savedCtm = p->curCtm;
		const int savedCtmDepth = p->ctmDepth;
		const fz_matrix formMat = pdf_dict_get_matrix(pCtx, pFormXObj, PDF_NAME(Matrix));
		p->curCtm = fz_concat(formMat, p->curCtm);
		p->formStack[p->formDepth++] = formNum;

		fz_try(pCtx)
		{
			pdf_process_contents(pCtx, pProc, p->pDoc, pFormRes, pFormXObj, nullptr, nullptr);
		}
		fz_always(pCtx)
		{
			--p->formDepth;
			p->curCtm = savedCtm;
			p->ctmDepth = savedCtmDepth;
		}
		fz_catch(pCtx)
		{
			// 单个嵌套表单语法异常不影响当前页其余图像统计
		}
	}

	pdf_processor* NewGatherDpiProcessor(
		fz_context* pCtx,
		pdf_document* pDoc,
		GatherImageContext* pGather)
	{
		GatherDpiProcessor* p = static_cast<GatherDpiProcessor*>(
			pdf_new_processor(pCtx, static_cast<int>(sizeof(GatherDpiProcessor))));
		p->pDoc = pDoc;
		p->pGather = pGather;
		p->curCtm = fz_identity;
		p->super.push_resources = &GatherProcPushResources;
		p->super.pop_resources = &GatherProcPopResources;
		p->super.op_q = &GatherProcOpSave;
		p->super.op_Q = &GatherProcOpRestore;
		p->super.op_cm = &GatherProcOpConcat;
		p->super.op_Do_image = &GatherProcOpDoImage;
		p->super.op_Do_form = &GatherProcOpDoForm;
		return &p->super;
	}

	// 页面内容流解析异常时的兜底扫描：遍历 /Resources/XObject 字典，按页面幅面估算保守 DPI
	void FallbackScanResourcesXObjects(
		fz_context* pCtx,
		GatherImageContext& gatherCtx,
		pdf_obj* pResources,
		float pageWidthPt,
		float pageHeightPt,
		int depth)
	{
		if (!pResources || depth > 4 || !pdf_is_dict(pCtx, pResources))
			return;

		pdf_obj* pXObjDict = pdf_dict_get(pCtx, pResources, PDF_NAME(XObject));
		if (!pXObjDict || !pdf_is_dict(pCtx, pXObjDict))
			return;

		const float safePageW = max(72.0f, pageWidthPt);
		const float safePageH = max(72.0f, pageHeightPt);
		const int len = pdf_dict_len(pCtx, pXObjDict);
		for (int i = 0; i < len; ++i)
		{
			pdf_obj* pVal = pdf_dict_get_val(pCtx, pXObjDict, i);
			if (!pVal || !pdf_is_dict(pCtx, pVal))
				continue;

			pdf_obj* pSubtype = pdf_dict_get(pCtx, pVal, PDF_NAME(Subtype));
			if (pdf_name_eq(pCtx, pSubtype, PDF_NAME(Image)))
			{
				const int w = pdf_to_int(pCtx, pdf_dict_geta(pCtx, pVal, PDF_NAME(Width), PDF_NAME(W)));
				const int h = pdf_to_int(pCtx, pdf_dict_geta(pCtx, pVal, PDF_NAME(Height), PDF_NAME(H)));
				if (w > 0 && h > 0)
				{
					const float estDpi = min(static_cast<float>(w) * 72.0f / safePageW,
						static_cast<float>(h) * 72.0f / safePageH);
					RecordImageObjectUsage(pCtx, gatherCtx, pVal, w, h, estDpi);
				}
			}
			else if (pdf_name_eq(pCtx, pSubtype, PDF_NAME(Form)))
			{
				pdf_obj* pSubRes = pdf_dict_get(pCtx, pVal, PDF_NAME(Resources));
				FallbackScanResourcesXObjects(pCtx, gatherCtx, pSubRes,
					safePageW, safePageH, depth + 1);
			}
		}
	}

	// 将无透明通道的单通道/三通道紧凑像素压缩为 Flate 缓冲区
	fz_buffer* CompressPixmapAsFlateBuffer(fz_context* pCtx, const fz_pixmap* pPix)
	{
		if (!pPix || !pPix->samples || pPix->w <= 0 || pPix->h <= 0 || pPix->alpha != 0)
			return nullptr;

		const size_t rowBytes = static_cast<size_t>(pPix->w) * static_cast<size_t>(pPix->n);
		if (rowBytes == 0 || SIZE_MAX / static_cast<size_t>(pPix->h) < rowBytes)
			return nullptr;
		const size_t rawBytes = rowBytes * static_cast<size_t>(pPix->h);

		unsigned char* pPacked = nullptr;
		unsigned char* pDeflated = nullptr;
		fz_buffer* pResultBuf = nullptr;
		fz_var(pPacked);
		fz_var(pDeflated);
		fz_var(pResultBuf);

		fz_try(pCtx)
		{
			const unsigned char* pSrc = pPix->samples;
			if (static_cast<size_t>(pPix->stride) != rowBytes)
			{
				pPacked = static_cast<unsigned char*>(fz_malloc(pCtx, rawBytes));
				unsigned char* pDst = pPacked;
				for (int y = 0; y < pPix->h; ++y)
				{
					std::memcpy(pDst, pSrc, rowBytes);
					pDst += rowBytes;
					pSrc += pPix->stride;
				}
				pSrc = pPacked;
			}

			size_t compLen = 0;
			pDeflated = fz_new_deflated_data(pCtx, &compLen, pSrc, rawBytes, FZ_DEFLATE_BEST);
			pResultBuf = fz_new_buffer_from_data(pCtx, pDeflated, compLen);
			pDeflated = nullptr; // 权属已移交 pResultBuf
		}
		fz_always(pCtx)
		{
			if (pPacked)
				fz_free(pCtx, pPacked);
			if (pDeflated)
				fz_free(pCtx, pDeflated);
		}
		fz_catch(pCtx)
		{
			if (pResultBuf)
				fz_drop_buffer(pCtx, pResultBuf);
			pResultBuf = nullptr;
		}
		return pResultBuf;
	}

	// 将二值黑白图像压缩为 CCITT Group 4 传真流（自动比较正向与反相，选取更小体积）
	fz_buffer* CompressPixmapAsCcittFaxG4(
		fz_context* pCtx,
		fz_pixmap* pSrcPix,
		bool& outBlackIs1)
	{
		outBlackIs1 = false;
		if (!pSrcPix || pSrcPix->w <= 0 || pSrcPix->h <= 0)
			return nullptr;

		fz_pixmap* pGray = nullptr;
		fz_bitmap* pBmp = nullptr;
		fz_buffer* pNormalBuf = nullptr;
		fz_buffer* pInvBuf = nullptr;
		fz_buffer* pChosenBuf = nullptr;
		fz_var(pGray);
		fz_var(pBmp);
		fz_var(pNormalBuf);
		fz_var(pInvBuf);
		fz_var(pChosenBuf);

		fz_try(pCtx)
		{
			fz_pixmap* pUseGray = pSrcPix;
			if (pSrcPix->n != 1 || pSrcPix->alpha != 0 || !fz_colorspace_is_gray(pCtx, pSrcPix->colorspace))
			{
				pGray = fz_convert_pixmap(pCtx, pSrcPix, fz_device_gray(pCtx),
					nullptr, nullptr, fz_default_color_params, 0);
				pUseGray = pGray;
			}

			pBmp = fz_new_bitmap_from_pixmap(pCtx, pUseGray, nullptr);
			pNormalBuf = fz_compress_ccitt_fax_g4(pCtx, pBmp->samples, pBmp->w, pBmp->h, pBmp->stride);

			fz_invert_bitmap(pCtx, pBmp);
			pInvBuf = fz_compress_ccitt_fax_g4(pCtx, pBmp->samples, pBmp->w, pBmp->h, pBmp->stride);

			const size_t normalLen = fz_buffer_storage(pCtx, pNormalBuf, nullptr);
			const size_t invLen = fz_buffer_storage(pCtx, pInvBuf, nullptr);
			if (normalLen + 16 < invLen)
			{
				outBlackIs1 = true;
				pChosenBuf = fz_keep_buffer(pCtx, pNormalBuf);
			}
			else
			{
				outBlackIs1 = false;
				pChosenBuf = fz_keep_buffer(pCtx, pInvBuf);
			}
		}
		fz_always(pCtx)
		{
			if (pInvBuf)
				fz_drop_buffer(pCtx, pInvBuf);
			if (pNormalBuf)
				fz_drop_buffer(pCtx, pNormalBuf);
			if (pBmp)
				fz_drop_bitmap(pCtx, pBmp);
			if (pGray)
				fz_drop_pixmap(pCtx, pGray);
		}
		fz_catch(pCtx)
		{
			if (pChosenBuf)
				fz_drop_buffer(pCtx, pChosenBuf);
			pChosenBuf = nullptr;
		}
		return pChosenBuf;
	}

	void CleanStaleImageDictEntries(fz_context* pCtx, pdf_obj* pImObj)
	{
		pdf_dict_del(pCtx, pImObj, PDF_NAME(W));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(H));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(BPC));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(CS));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(F));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(DP));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(D));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(Decode));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(DecodeParms));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(Filter));
		pdf_dict_del(pCtx, pImObj, PDF_NAME(ColorSpace));
	}

	// 原地重写单个 Image XObject 数据流（保持 /SMask、/Mask、/OC 等透明与图层引用完全不变，不改动页面内容流）
	bool TryRecompressImageObjectInPlace(
		fz_context* pCtx,
		pdf_document* pPdfDoc,
		const GatheredImageEntry& entry,
		const CompressPresetParams& params)
	{
		if (!entry.hasPlacement || entry.smaskHasMatte || entry.objNum <= 0)
			return false;

		pdf_obj* pImRef = nullptr;
		fz_buffer* pRawBuf = nullptr;
		fz_image* pImg = nullptr;
		fz_pixmap* pDecodedPix = nullptr;
		fz_pixmap* pScaledPix = nullptr;
		fz_pixmap* pConvPix = nullptr;
		fz_buffer* pBestBuf = nullptr;
		fz_buffer* pAltFlateBuf = nullptr;
		bool updated = false;

		fz_var(pImRef);
		fz_var(pRawBuf);
		fz_var(pImg);
		fz_var(pDecodedPix);
		fz_var(pScaledPix);
		fz_var(pConvPix);
		fz_var(pBestBuf);
		fz_var(pAltFlateBuf);
		fz_var(updated);

		fz_try(pCtx)
		{
			pImRef = pdf_new_indirect(pCtx, pPdfDoc, entry.objNum, entry.gen);
			if (!pImRef || !pdf_is_stream(pCtx, pImRef))
				break;

			if (pdf_to_bool(pCtx, pdf_dict_geta(pCtx, pImRef, PDF_NAME(ImageMask), PDF_NAME(IM))))
				break;

			// 色彩键掩码（/Mask 为数组）对像素精确值敏感，不做有损编码以免破坏抠图透明色
			if (pdf_is_array(pCtx, pdf_dict_get(pCtx, pImRef, PDF_NAME(Mask))))
				break;

			// 跳过内含透明通道的 JPX 图像（SMaskInData != 0），防止丢失透明背景
			pdf_obj* pOrigDp = pdf_dict_geta(pCtx, pImRef, PDF_NAME(DecodeParms), PDF_NAME(DP));
			if (pOrigDp && pdf_to_int(pCtx, pdf_dict_get(pCtx, pOrigDp, PDF_NAME(SMaskInData))) != 0)
				break;

			pRawBuf = pdf_load_raw_stream_number(pCtx, pPdfDoc, entry.objNum);
			const size_t origBytes = pRawBuf ? fz_buffer_storage(pCtx, pRawBuf, nullptr) : 0;
			fz_drop_buffer(pCtx, pRawBuf);
			pRawBuf = nullptr;

			if (origBytes < MIN_RECOMPRESS_STREAM_BYTES)
				break;

			pImg = pdf_load_image(pCtx, pPdfDoc, pImRef);
			if (!pImg || pImg->w <= 0 || pImg->h <= 0 ||
				pImg->imagemask || pImg->use_colorkey || pImg->scalable)
			{
				break;
			}

			const int origFmt = fz_compressed_image_type(pCtx, pImg);
			if (origFmt == FZ_IMAGE_JBIG2)
				break; // JBIG2 本身已是极高压缩比的二值编码，保留原流最清晰且体积最小

			// 利用 MuPDF / libjpeg 原生 DCT 1/2, 1/4, 1/8 降采样解码，大幅降低超高清扫描件的瞬时内存峰值
			const float maxPossibleTargetDpi = max(params.colorTargetDpi, params.bitonalTargetDpi);
			fz_matrix decodeHintCtm = fz_scale(static_cast<float>(pImg->w), static_cast<float>(pImg->h));
			if (entry.minDpi > maxPossibleTargetDpi * 2.0f)
			{
				const float preRatio = maxPossibleTargetDpi / entry.minDpi;
				const float hintW = max(16.0f, static_cast<float>(pImg->w) * preRatio);
				const float hintH = max(16.0f, static_cast<float>(pImg->h) * preRatio);
				decodeHintCtm = fz_scale(hintW, hintH);
			}

			pDecodedPix = fz_get_pixmap_from_image(pCtx, pImg, nullptr, &decodeHintCtm, nullptr, nullptr);
			if (!pDecodedPix || pDecodedPix->w <= 0 || pDecodedPix->h <= 0 || pDecodedPix->alpha != 0)
				break;

			const PixmapColorKind kind = ClassifyPixmap(pCtx, pDecodedPix);
			const float thresholdDpi = (kind == PixmapColorKind::Bitonal) ?
				params.bitonalThresholdDpi : params.colorThresholdDpi;
			const float targetDpi = (kind == PixmapColorKind::Bitonal) ?
				params.bitonalTargetDpi : params.colorTargetDpi;

			int targetW = pImg->w;
			int targetH = pImg->h;
			if (entry.minDpi > thresholdDpi && targetDpi > 0.0f)
			{
				const float ratio = targetDpi / entry.minDpi;
				targetW = max(1, static_cast<int>(static_cast<float>(pImg->w) * ratio + 0.5f));
				targetH = max(1, static_cast<int>(static_cast<float>(pImg->h) * ratio + 0.5f));
			}
			if (targetW > MAX_RESAMPLED_IMAGE_DIM || targetH > MAX_RESAMPLED_IMAGE_DIM)
			{
				const float clampRatio = min(
					static_cast<float>(MAX_RESAMPLED_IMAGE_DIM) / static_cast<float>(targetW),
					static_cast<float>(MAX_RESAMPLED_IMAGE_DIM) / static_cast<float>(targetH));
				targetW = max(1, static_cast<int>(static_cast<float>(targetW) * clampRatio + 0.5f));
				targetH = max(1, static_cast<int>(static_cast<float>(targetH) * clampRatio + 0.5f));
			}

			fz_pixmap* pWorkPix = pDecodedPix;
			bool wasResampled = (pDecodedPix->w < pImg->w || pDecodedPix->h < pImg->h);
			if (targetW < pDecodedPix->w || targetH < pDecodedPix->h)
			{
				pScaledPix = fz_scale_pixmap(pCtx, pDecodedPix, 0.0f, 0.0f,
					static_cast<float>(targetW), static_cast<float>(targetH), nullptr);
				if (pScaledPix && pScaledPix->w > 0 && pScaledPix->h > 0)
				{
					pWorkPix = pScaledPix;
					wasResampled = true;
				}
			}

			if (kind == PixmapColorKind::Bitonal)
			{
				bool blackIs1 = false;
				pBestBuf = CompressPixmapAsCcittFaxG4(pCtx, pWorkPix, blackIs1);
				const size_t newBytes = pBestBuf ? fz_buffer_storage(pCtx, pBestBuf, nullptr) : SIZE_MAX;
				if (pBestBuf && newBytes + MIN_SAVED_BYTES_THRESHOLD < origBytes)
				{
					CleanStaleImageDictEntries(pCtx, pImRef);
					pdf_dict_put(pCtx, pImRef, PDF_NAME(Type), PDF_NAME(XObject));
					pdf_dict_put(pCtx, pImRef, PDF_NAME(Subtype), PDF_NAME(Image));
					pdf_dict_put_int(pCtx, pImRef, PDF_NAME(Width), pWorkPix->w);
					pdf_dict_put_int(pCtx, pImRef, PDF_NAME(Height), pWorkPix->h);
					pdf_dict_put_int(pCtx, pImRef, PDF_NAME(BitsPerComponent), 1);
					pdf_dict_put(pCtx, pImRef, PDF_NAME(ColorSpace), PDF_NAME(DeviceGray));
					pdf_dict_put(pCtx, pImRef, PDF_NAME(Filter), PDF_NAME(CCITTFaxDecode));

					pdf_obj* pDp = pdf_dict_put_dict(pCtx, pImRef, PDF_NAME(DecodeParms), 4);
					pdf_dict_put_int(pCtx, pDp, PDF_NAME(K), -1);
					pdf_dict_put_int(pCtx, pDp, PDF_NAME(Columns), pWorkPix->w);
					pdf_dict_put_int(pCtx, pDp, PDF_NAME(Rows), pWorkPix->h);
					if (blackIs1)
						pdf_dict_put_bool(pCtx, pDp, PDF_NAME(BlackIs1), 1);

					pdf_update_stream(pCtx, pPdfDoc, pImRef, pBestBuf, 1);
					updated = true;
				}
			}
			else
			{
				fz_colorspace* pTargetCs = (kind == PixmapColorKind::Gray) ?
					fz_device_gray(pCtx) : fz_device_rgb(pCtx);

				fz_pixmap* pEncodePix = pWorkPix;
				if (pWorkPix->colorspace != pTargetCs || pWorkPix->s != 0)
				{
					pConvPix = fz_convert_pixmap(pCtx, pWorkPix, pTargetCs,
						nullptr, nullptr, fz_default_color_params, 0);
					pEncodePix = pConvPix;
				}

				pBestBuf = fz_new_buffer_from_pixmap_as_jpeg(
					pCtx, pEncodePix, fz_default_color_params, params.jpegQuality, 0);
				bool useFlate = false;

				// 对原本无损压缩的纯色图表/界面截图，若缩小后 Flate 无损体积反而比 JPEG 更小则优选 Flate
				const bool origWasLossless = (origFmt != FZ_IMAGE_JPEG &&
					origFmt != FZ_IMAGE_JPX && origFmt != FZ_IMAGE_JXR);
				if (origWasLossless && wasResampled &&
					static_cast<int64_t>(pEncodePix->w) * static_cast<int64_t>(pEncodePix->h) <= 2048LL * 2048LL)
				{
					pAltFlateBuf = CompressPixmapAsFlateBuffer(pCtx, pEncodePix);
					if (pAltFlateBuf)
					{
						const size_t jpegLen = pBestBuf ? fz_buffer_storage(pCtx, pBestBuf, nullptr) : SIZE_MAX;
						const size_t flateLen = fz_buffer_storage(pCtx, pAltFlateBuf, nullptr);
						if (flateLen < jpegLen)
						{
							fz_drop_buffer(pCtx, pBestBuf);
							pBestBuf = fz_keep_buffer(pCtx, pAltFlateBuf);
							useFlate = true;
						}
					}
				}

				const size_t bestBytes = pBestBuf ? fz_buffer_storage(pCtx, pBestBuf, nullptr) : SIZE_MAX;
				if (pBestBuf && bestBytes + MIN_SAVED_BYTES_THRESHOLD < origBytes)
				{
					CleanStaleImageDictEntries(pCtx, pImRef);
					pdf_dict_put(pCtx, pImRef, PDF_NAME(Type), PDF_NAME(XObject));
					pdf_dict_put(pCtx, pImRef, PDF_NAME(Subtype), PDF_NAME(Image));
					pdf_dict_put_int(pCtx, pImRef, PDF_NAME(Width), pEncodePix->w);
					pdf_dict_put_int(pCtx, pImRef, PDF_NAME(Height), pEncodePix->h);
					pdf_dict_put_int(pCtx, pImRef, PDF_NAME(BitsPerComponent), 8);
					pdf_dict_put(pCtx, pImRef, PDF_NAME(ColorSpace),
						(kind == PixmapColorKind::Gray) ? PDF_NAME(DeviceGray) : PDF_NAME(DeviceRGB));
					pdf_dict_put(pCtx, pImRef, PDF_NAME(Filter),
						useFlate ? PDF_NAME(FlateDecode) : PDF_NAME(DCTDecode));

					pdf_update_stream(pCtx, pPdfDoc, pImRef, pBestBuf, 1);
					updated = true;
				}
			}
		}
		fz_always(pCtx)
		{
			if (pAltFlateBuf)
				fz_drop_buffer(pCtx, pAltFlateBuf);
			if (pBestBuf)
				fz_drop_buffer(pCtx, pBestBuf);
			if (pConvPix)
				fz_drop_pixmap(pCtx, pConvPix);
			if (pScaledPix)
				fz_drop_pixmap(pCtx, pScaledPix);
			if (pDecodedPix)
				fz_drop_pixmap(pCtx, pDecodedPix);
			if (pImg)
				fz_drop_image(pCtx, pImg);
			if (pRawBuf)
				fz_drop_buffer(pCtx, pRawBuf);
			if (pImRef)
				pdf_drop_obj(pCtx, pImRef);
		}
		fz_catch(pCtx)
		{
			updated = false;
		}
		return updated;
	}

	// 对超大图附带的透明软蒙版（/SMask）按比例做无损 Flate 降采样，避免透明图层自身占用数十兆空间
	bool TryDownsampleSoftMaskInPlace(
		fz_context* pCtx,
		pdf_document* pPdfDoc,
		int smaskObjNum,
		float effDpi,
		const CompressPresetParams& params)
	{
		if (smaskObjNum <= 0 || effDpi <= params.colorThresholdDpi || params.colorTargetDpi <= 0.0f)
			return false;

		pdf_obj* pSmaskRef = nullptr;
		fz_buffer* pRawBuf = nullptr;
		fz_image* pImg = nullptr;
		fz_pixmap* pPix = nullptr;
		fz_pixmap* pScaled = nullptr;
		fz_pixmap* pGray = nullptr;
		fz_buffer* pFlateBuf = nullptr;
		bool updated = false;

		fz_var(pSmaskRef);
		fz_var(pRawBuf);
		fz_var(pImg);
		fz_var(pPix);
		fz_var(pScaled);
		fz_var(pGray);
		fz_var(pFlateBuf);
		fz_var(updated);

		fz_try(pCtx)
		{
			pSmaskRef = pdf_new_indirect(pCtx, pPdfDoc, smaskObjNum, 0);
			if (!pSmaskRef || !pdf_is_stream(pCtx, pSmaskRef))
				break;
			if (pdf_is_array(pCtx, pdf_dict_get(pCtx, pSmaskRef, PDF_NAME(Matte))))
				break;

			pRawBuf = pdf_load_raw_stream_number(pCtx, pPdfDoc, smaskObjNum);
			const size_t origBytes = pRawBuf ? fz_buffer_storage(pCtx, pRawBuf, nullptr) : 0;
			fz_drop_buffer(pCtx, pRawBuf);
			pRawBuf = nullptr;
			if (origBytes < MIN_SMASK_STREAM_BYTES)
				break;

			pImg = pdf_load_image(pCtx, pPdfDoc, pSmaskRef);
			if (!pImg || pImg->w <= 0 || pImg->h <= 0 || pImg->scalable)
				break;

			const float ratio = params.colorTargetDpi / effDpi;
			const int targetW = max(1, static_cast<int>(static_cast<float>(pImg->w) * ratio + 0.5f));
			const int targetH = max(1, static_cast<int>(static_cast<float>(pImg->h) * ratio + 0.5f));
			if (targetW >= pImg->w && targetH >= pImg->h)
				break;

			fz_matrix hintCtm = fz_scale(static_cast<float>(targetW), static_cast<float>(targetH));
			pPix = fz_get_pixmap_from_image(pCtx, pImg, nullptr, &hintCtm, nullptr, nullptr);
			if (!pPix || pPix->w <= 0 || pPix->h <= 0)
				break;

			fz_pixmap* pWork = pPix;
			if (pWork->colorspace != fz_device_gray(pCtx) || pWork->alpha != 0 || pWork->n != 1)
			{
				pGray = fz_convert_pixmap(pCtx, pWork, fz_device_gray(pCtx),
					nullptr, nullptr, fz_default_color_params, 0);
				pWork = pGray;
			}
			if (targetW < pWork->w || targetH < pWork->h)
			{
				pScaled = fz_scale_pixmap(pCtx, pWork, 0.0f, 0.0f,
					static_cast<float>(targetW), static_cast<float>(targetH), nullptr);
				if (pScaled && pScaled->w > 0 && pScaled->h > 0)
					pWork = pScaled;
			}

			pFlateBuf = CompressPixmapAsFlateBuffer(pCtx, pWork);
			const size_t newBytes = pFlateBuf ? fz_buffer_storage(pCtx, pFlateBuf, nullptr) : SIZE_MAX;
			if (pFlateBuf && newBytes + MIN_SAVED_BYTES_THRESHOLD < origBytes)
			{
				CleanStaleImageDictEntries(pCtx, pSmaskRef);
				pdf_dict_put(pCtx, pSmaskRef, PDF_NAME(Type), PDF_NAME(XObject));
				pdf_dict_put(pCtx, pSmaskRef, PDF_NAME(Subtype), PDF_NAME(Image));
				pdf_dict_put_int(pCtx, pSmaskRef, PDF_NAME(Width), pWork->w);
				pdf_dict_put_int(pCtx, pSmaskRef, PDF_NAME(Height), pWork->h);
				pdf_dict_put_int(pCtx, pSmaskRef, PDF_NAME(BitsPerComponent), 8);
				pdf_dict_put(pCtx, pSmaskRef, PDF_NAME(ColorSpace), PDF_NAME(DeviceGray));
				pdf_dict_put(pCtx, pSmaskRef, PDF_NAME(Filter), PDF_NAME(FlateDecode));

				pdf_update_stream(pCtx, pPdfDoc, pSmaskRef, pFlateBuf, 1);
				updated = true;
			}
		}
		fz_always(pCtx)
		{
			if (pFlateBuf)
				fz_drop_buffer(pCtx, pFlateBuf);
			if (pGray)
				fz_drop_pixmap(pCtx, pGray);
			if (pScaled)
				fz_drop_pixmap(pCtx, pScaled);
			if (pPix)
				fz_drop_pixmap(pCtx, pPix);
			if (pImg)
				fz_drop_image(pCtx, pImg);
			if (pRawBuf)
				fz_drop_buffer(pCtx, pRawBuf);
			if (pSmaskRef)
				pdf_drop_obj(pCtx, pSmaskRef);
		}
		fz_catch(pCtx)
		{
			updated = false;
		}
		return updated;
	}

	struct CompressWorkerContext
	{
		CString sourceFilePath;
		CString tempOutputPath;
		std::vector<char> password;
		std::map<int, int> viewerRotations;
		PDFCompressPreset preset = PDFCompressPreset::Standard;
		int expectedPages = 0;

		std::atomic<bool> cancelled{ false };
		std::atomic<int> progressPercent{ 0 };
		std::atomic<bool> indeterminate{ false };
		CCriticalSection statusLock;
		CString statusText;

		bool workerSucceeded = false;
		int recompressedImages = 0;
		CString errorMsg;

		void UpdateStatus(LPCTSTR pText, int percent, bool isIndeterminate = false)
		{
			{
				CSingleLock lock(&statusLock, TRUE);
				statusText = pText ? pText : _T("");
			}
			progressPercent.store(max(0, min(100, percent)));
			indeterminate.store(isIndeterminate);
		}

		void SetStageProgress(LPCTSTR formatStr, int current, int total, int percent)
		{
			CString msg;
			msg.Format(formatStr, current, total);
			UpdateStatus(msg, percent, false);
		}

		CString GetStatusSnapshot()
		{
			CSingleLock lock(&statusLock, TRUE);
			return statusText;
		}

		~CompressWorkerContext()
		{
			if (!password.empty())
				SecureZeroMemory(password.data(), password.size());
		}
	};

	UINT CompressWorkerThreadProc(LPVOID pParam)
	{
		CompressWorkerContext* pJob = static_cast<CompressWorkerContext*>(pParam);
		if (!pJob)
			return 1;

		fz_context* pCtx = fz_new_context(nullptr, GetMuPDFLocksContext(), COMPRESS_STORE_LIMIT);
		if (!pCtx)
		{
			pJob->errorMsg = _T("无法初始化 PDF 压缩内存上下文。");
			return 1;
		}

		const CompressPresetParams presetParams = GetPresetParams(pJob->preset);
		CString openPath = NormalizeFullFilePath(pJob->sourceFilePath);
		const std::vector<char> utf8Source = WideToUtf8(openPath);
		const std::vector<char> utf8ExtSource = WideToUtf8(ToExtendedWin32Path(openPath));
		const std::vector<char> utf8TempOut = WideToUtf8(pJob->tempOutputPath);

		GatherImageContext gatherCtx;
		std::vector<GatheredImageEntry> uniqueImages;

		pdf_document* pPdfDoc = nullptr;
		fz_document* pVerifyDoc = nullptr;
		bool ok = false;
		int recompressedCount = 0;

		fz_var(pPdfDoc);
		fz_var(pVerifyDoc);
		fz_var(ok);
		fz_var(recompressedCount);

		fz_try(pCtx)
		{
			fz_register_document_handlers(pCtx);

			pJob->UpdateStatus(_T("正在读取 PDF 文档结构..."), 2, false);
			fz_try(pCtx)
			{
				pPdfDoc = pdf_open_document(pCtx, utf8Source.data());
			}
			fz_catch(pCtx)
			{
				pPdfDoc = pdf_open_document(pCtx, utf8ExtSource.data());
			}

			if (!pPdfDoc)
				fz_throw(pCtx, FZ_ERROR_GENERIC, "无法打开源 PDF 文档进行压缩");

			if (pdf_needs_password(pCtx, pPdfDoc))
			{
				if (pJob->password.empty() ||
					!pdf_authenticate_password(pCtx, pPdfDoc, pJob->password.data()))
				{
					fz_throw(pCtx, FZ_ERROR_GENERIC, "加密 PDF 文档密码验证失败");
				}
			}

			const int pageCount = pdf_count_pages(pCtx, pPdfDoc);
			if (pageCount <= 0)
				fz_throw(pCtx, FZ_ERROR_GENERIC, "源 PDF 文档不包含有效页面");

			// 同步写入当前阅读器中尚未保存的单页旋转角度
			for (const auto& rotPair : pJob->viewerRotations)
			{
				const int pageIdx = rotPair.first;
				const int deltaRot = ((rotPair.second % 360) + 360) % 360;
				if (deltaRot == 0 || pageIdx < 0 || pageIdx >= pageCount)
					continue;
				pdf_obj* pPageObj = pdf_lookup_page_obj(pCtx, pPdfDoc, pageIdx);
				if (pPageObj)
				{
					pdf_obj* pRotObj = pdf_dict_get_inheritable(pCtx, pPageObj, PDF_NAME(Rotate));
					const int origRotate = pRotObj ? pdf_to_int(pCtx, pRotObj) : 0;
					pdf_dict_put_int(pCtx, pPageObj, PDF_NAME(Rotate),
						((origRotate + deltaRot) % 360 + 360) % 360);
				}
			}

			if (!presetParams.losslessOnly && !pJob->cancelled.load())
			{
				// 第一阶段（2% -> 26%）：扫描全书页面与批注中的图像显示矩阵，计算每张图片真实渲染 DPI
				for (int i = 0; i < pageCount; ++i)
				{
					if (pJob->cancelled.load())
						break;

					if (i == 0 || (i % 4) == 0 || i == pageCount - 1)
					{
						const int pct = 2 + static_cast<int>((static_cast<int64_t>(i + 1) * 24) / pageCount);
						pJob->SetStageProgress(_T("正在分析页面图像分辨率 (%d / %d)..."), i + 1, pageCount, pct);
					}

					pdf_page* pPage = nullptr;
					pdf_processor* pProc = nullptr;
					fz_var(pPage);
					fz_var(pProc);
					fz_try(pCtx)
					{
						pPage = pdf_load_page(pCtx, pPdfDoc, i);
						pProc = NewGatherDpiProcessor(pCtx, pPdfDoc, &gatherCtx);
						pdf_process_contents(pCtx, pProc, pPdfDoc,
							pdf_page_resources(pCtx, pPage),
							pdf_page_contents(pCtx, pPage),
							nullptr, nullptr);
						for (pdf_annot* pAnnot = pdf_first_annot(pCtx, pPage);
							pAnnot != nullptr;
							pAnnot = pdf_next_annot(pCtx, pAnnot))
						{
							pdf_process_annot(pCtx, pProc, pAnnot, nullptr);
						}
						pdf_close_processor(pCtx, pProc);
					}
					fz_always(pCtx)
					{
						if (pProc)
						{
							pProc->closed = 1;
							pdf_drop_processor(pCtx, pProc);
						}
						if (pPage)
							pdf_drop_page(pCtx, pPage);
					}
					fz_catch(pCtx)
					{
						// 个别含语法瑕疵的内容流走资源字典兜底，避免中断整份文档压缩
						fz_try(pCtx)
						{
							pdf_obj* pPageObj = pdf_lookup_page_obj(pCtx, pPdfDoc, i);
							pdf_obj* pRes = pPageObj ?
								pdf_dict_get_inheritable(pCtx, pPageObj, PDF_NAME(Resources)) : nullptr;
							pdf_obj* pMedia = pPageObj ?
								pdf_dict_get_inheritable(pCtx, pPageObj, PDF_NAME(MediaBox)) : nullptr;
							float pw = 595.0f;
							float ph = 842.0f;
							if (pMedia && pdf_array_len(pCtx, pMedia) >= 4)
							{
								pw = std::fabs(pdf_array_get_real(pCtx, pMedia, 2) -
									pdf_array_get_real(pCtx, pMedia, 0));
								ph = std::fabs(pdf_array_get_real(pCtx, pMedia, 3) -
									pdf_array_get_real(pCtx, pMedia, 1));
							}
							FallbackScanResourcesXObjects(pCtx, gatherCtx, pRes, pw, ph, 0);
						}
						fz_catch(pCtx)
						{
						}
					}

					if ((i & 15) == 15)
						fz_empty_store(pCtx);
				}

				fz_empty_store(pCtx);

				// 第二阶段（26% -> 84%）：按唯一图像对象原地重采样与编码（同一大图多页复用仅处理一次）
				uniqueImages.reserve(gatherCtx.imagesByNum.size());
				for (const auto& kv : gatherCtx.imagesByNum)
				{
					const int num = kv.first;
					if (gatherCtx.smaskObjNums.count(num) > 0 ||
						gatherCtx.explicitMaskObjNums.count(num) > 0)
					{
						continue;
					}
					uniqueImages.push_back(kv.second);
				}

				const size_t totalImgs = uniqueImages.size();
				for (size_t idx = 0; idx < totalImgs; ++idx)
				{
					if (pJob->cancelled.load())
						break;

					if (idx == 0 || (idx % 2) == 0 || idx + 1 == totalImgs)
					{
						const int pct = 26 + static_cast<int>(
							(static_cast<uint64_t>(idx + 1) * 54u) / max(size_t(1), totalImgs));
						pJob->SetStageProgress(_T("正在压缩高分辨率图片 (%d / %d)..."),
							static_cast<int>(idx + 1), static_cast<int>(totalImgs), pct);
					}

					if (TryRecompressImageObjectInPlace(pCtx, pPdfDoc, uniqueImages[idx], presetParams))
						++recompressedCount;

					pdf_purge_object_from_store(pCtx, pPdfDoc, uniqueImages[idx].objNum);
					if ((idx & 3) == 3)
						fz_empty_store(pCtx);
					if ((idx & 15) == 15)
						pdf_minimize_document(pCtx, pPdfDoc);
				}

				if (!pJob->cancelled.load() && !gatherCtx.smaskMinDpiByNum.empty())
				{
					pJob->UpdateStatus(_T("正在优化透明通道蒙版数据..."), 82, false);
					for (const auto& smaskKv : gatherCtx.smaskMinDpiByNum)
					{
						if (pJob->cancelled.load())
							break;
						if (TryDownsampleSoftMaskInPlace(
							pCtx, pPdfDoc, smaskKv.first, smaskKv.second, presetParams))
						{
							++recompressedCount;
						}
						pdf_purge_object_from_store(pCtx, pPdfDoc, smaskKv.first);
					}
				}

				fz_empty_store(pCtx);
				pdf_minimize_document(pCtx, pPdfDoc);
			}

			if (!pJob->cancelled.load())
			{
				pJob->UpdateStatus(_T("正在去重冗余对象并写入压缩后的 PDF 文件..."), 88, true);

				pdf_write_options writeOpts = pdf_default_write_options;
				writeOpts.do_garbage = 4;          // 深度清理死对象 + 合并重复图像/字体数据流
				writeOpts.do_compress = 1;         // Deflate 压缩流
				writeOpts.do_compress_images = 1;  // 自动压缩未压缩位图/1-bit 图
				writeOpts.do_compress_fonts = 1;   // 压缩内嵌字体流
				writeOpts.compression_effort = 100;
				writeOpts.do_use_objstms = (pPdfDoc->crypt == nullptr) ? 1 : 0;

				pdf_save_document(pCtx, pPdfDoc, utf8TempOut.data(), &writeOpts);

				if (!pJob->cancelled.load())
				{
					pJob->UpdateStatus(_T("正在校验生成的 PDF 文件完整性..."), 97, false);
					pVerifyDoc = fz_open_document(pCtx, utf8TempOut.data());
					if (fz_needs_password(pCtx, pVerifyDoc))
					{
						if (pJob->password.empty() ||
							!fz_authenticate_password(pCtx, pVerifyDoc, pJob->password.data()))
						{
							fz_throw(pCtx, FZ_ERROR_GENERIC, "压缩后加密 PDF 密码校验失败");
						}
					}
					const int verifyPages = fz_count_pages(pCtx, pVerifyDoc);
					if (pJob->expectedPages > 0 && verifyPages != pJob->expectedPages)
					{
						fz_throw(pCtx, FZ_ERROR_GENERIC, "压缩后 PDF 页数校验不一致");
					}
					ok = true;
				}
			}
		}
		fz_always(pCtx)
		{
			if (pVerifyDoc)
				fz_drop_document(pCtx, pVerifyDoc);
			if (pPdfDoc)
				pdf_drop_document(pCtx, pPdfDoc);
		}
		fz_catch(pCtx)
		{
			const char* pErr = fz_caught_message(pCtx);
			pJob->errorMsg = pErr ? Utf8ToWide(pErr) : _T("压缩 PDF 文件时发生内部错误。");
			ok = false;
		}

		fz_drop_context(pCtx);

		pJob->recompressedImages = recompressedCount;
		pJob->workerSucceeded = ok && !pJob->cancelled.load();
		return pJob->workerSucceeded ? 0 : 1;
	}
}

CString FormatPdfFileSizeText(uint64_t bytes)
{
	CString text;
	if (bytes >= 1024ULL * 1024ULL * 1024ULL)
	{
		text.Format(_T("%.2f GB"),
			static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
	}
	else if (bytes >= 1024ULL * 1024ULL)
	{
		text.Format(_T("%.2f MB"),
			static_cast<double>(bytes) / (1024.0 * 1024.0));
	}
	else if (bytes >= 1024ULL)
	{
		text.Format(_T("%.1f KB"),
			static_cast<double>(bytes) / 1024.0);
	}
	else
	{
		text.Format(_T("%llu B"), static_cast<unsigned long long>(bytes));
	}
	return text;
}

// ============================================================================
// CPDFCompressDlg 实现
// ============================================================================

struct CPDFCompressDlg::SizePreviewState
{
	CompressWorkerContext job;
	CWinThread* pThread = nullptr;
	UINT_PTR timer = 0;
	bool completed[4] = {};
	int activePreset = -1;
	int closingResult = 0;
	const UINT sizeControlIds[4] = { IDC_COMPRESS_SIZE_STANDARD, IDC_COMPRESS_SIZE_HIGH,
		IDC_COMPRESS_SIZE_EXTREME, IDC_COMPRESS_SIZE_LOSSLESS };

	~SizePreviewState()
	{
		job.cancelled.store(true);
		if (pThread)
		{
			::WaitForSingleObject(pThread->m_hThread, INFINITE);
			delete pThread;
		}
		DeleteTempPdfFile(job.tempOutputPath);
	}
};

BEGIN_MESSAGE_MAP(CPDFCompressDlg, CDialogEx)
	ON_BN_CLICKED(IDC_COMPRESS_PRESET_STANDARD, &CPDFCompressDlg::OnPresetChanged)
	ON_BN_CLICKED(IDC_COMPRESS_PRESET_HIGH, &CPDFCompressDlg::OnPresetChanged)
	ON_BN_CLICKED(IDC_COMPRESS_PRESET_EXTREME, &CPDFCompressDlg::OnPresetChanged)
	ON_BN_CLICKED(IDC_COMPRESS_PRESET_LOSSLESS, &CPDFCompressDlg::OnPresetChanged)
	ON_WM_TIMER()
END_MESSAGE_MAP()

CPDFCompressDlg::CPDFCompressDlg(
	const CString& docFileName,
	int totalPages,
	uint64_t fileSizeBytes,
	PDFCompressPreset initialPreset,
	CWnd* pParent)
	: CDialogEx(IDD_COMPRESS_PDF_DIALOG, pParent)
	, m_docFileName(docFileName)
	, m_totalPages(totalPages)
	, m_fileSizeBytes(fileSizeBytes)
	, m_preset(initialPreset)
{
}

CPDFCompressDlg::~CPDFCompressDlg() = default;

void CPDFCompressDlg::ConfigureSizePreview(const CString& sourceFilePath,
	const std::vector<char>& password, const std::map<int, int>& viewerRotations)
{
	m_sizePreview = std::make_unique<SizePreviewState>();
	m_sizePreview->job.sourceFilePath = sourceFilePath;
	m_sizePreview->job.password = password;
	m_sizePreview->job.viewerRotations = viewerRotations;
	m_sizePreview->job.expectedPages = m_totalPages;
}

void CPDFCompressDlg::startNextSizePreview()
{
	if (!m_sizePreview || m_sizePreview->pThread || m_sizePreview->closingResult)
		return;
	auto& state = *m_sizePreview;
	int next = static_cast<int>(m_preset);
	if (state.completed[next])
	{
		for (next = 0; next < 4 && state.completed[next]; ++next)
		{
		}
	}
	if (next == 4)
	{
		KillTimer(state.timer);
		state.timer = 0;
		return;
	}

	state.activePreset = next;
	state.job.preset = static_cast<PDFCompressPreset>(next);
	state.job.cancelled.store(false);
	state.job.workerSucceeded = false;
	state.job.errorMsg.Empty();
	state.job.UpdateStatus(_T("正在准备测算..."), 0);
	TCHAR tempDirectory[MAX_PATH] = {};
	const DWORD length = ::GetTempPath(_countof(tempDirectory), tempDirectory);
	if (length == 0 || length >= _countof(tempDirectory) ||
		!CreateSiblingTempPdfFile(CString(tempDirectory) + _T("preview.pdf"),
			_T("XGS"), state.job.tempOutputPath))
	{
		// 临时目录不可用时不阻止用户直接压缩。
		for (int i = 0; i < 4; ++i)
		{
			if (!state.completed[i])
				SetDlgItemText(state.sizeControlIds[i], _T("无法测算：临时目录不可写，可直接开始压缩"));
			state.completed[i] = true;
		}
		KillTimer(state.timer);
		state.timer = 0;
		return;
	}
	state.pThread = AfxBeginThread(&CompressWorkerThreadProc, &state.job,
		THREAD_PRIORITY_BELOW_NORMAL, 0, CREATE_SUSPENDED);
	if (!state.pThread)
	{
		DeleteTempPdfFile(state.job.tempOutputPath);
		state.job.tempOutputPath.Empty();
		state.completed[next] = true;
		SetDlgItemText(state.sizeControlIds[next], _T("无法启动测算，可直接开始压缩"));
		return;
	}
	state.pThread->m_bAutoDelete = FALSE;
	state.pThread->ResumeThread();
}

void CPDFCompressDlg::OnTimer(UINT_PTR nIDEvent)
{
	if (!m_sizePreview || nIDEvent != m_sizePreview->timer)
	{
		CDialogEx::OnTimer(nIDEvent);
		return;
	}
	auto& state = *m_sizePreview;
	if (state.pThread)
	{
		if (::WaitForSingleObject(state.pThread->m_hThread, 0) != WAIT_OBJECT_0)
		{
			CString status;
			status.Format(_T("正在测算 %d%% · %s"), state.job.progressPercent.load(),
				state.job.GetStatusSnapshot().GetString());
			SetDlgItemText(state.sizeControlIds[state.activePreset], status);
			return;
		}
		delete state.pThread;
		state.pThread = nullptr;
		uint64_t bytes = 0;
		CString result;
		if (state.job.workerSucceeded && QueryPdfFileSizeBytes(state.job.tempOutputPath, bytes) && bytes > 0)
		{
			// 与正式保存的体积保护规则保持一致（旋转固化时允许文件增大）。
			if (m_fileSizeBytes > 0 && !HasAnyNonZeroRotation(state.job.viewerRotations))
				bytes = min(bytes, m_fileSizeBytes);
			result = _T("压缩后约 ") + FormatPdfFileSizeText(bytes);
			if (m_fileSizeBytes > 0)
			{
				CString change;
				const double percent = (static_cast<double>(bytes) / m_fileSizeBytes - 1.0) * 100.0;
				if (bytes == m_fileSizeBytes)
					change = _T("（无需压缩，大小保持不变）");
				else
					change.Format(bytes < m_fileSizeBytes ? _T("（缩减 %.1f%%）") : _T("（增大 %.1f%%）"),
						std::fabs(percent));
				result += change;
			}
		}
		else
			result = _T("测算未完成，可直接压缩后查看实际大小");
		SetDlgItemText(state.sizeControlIds[state.activePreset], result);
		state.completed[state.activePreset] = true;
		DeleteTempPdfFile(state.job.tempOutputPath);
		state.job.tempOutputPath.Empty();
	}
	if (state.closingResult)
	{
		KillTimer(state.timer);
		EndDialog(state.closingResult);
		return;
	}
	startNextSizePreview();
}

void CPDFCompressDlg::finishSizePreview(int dialogResult)
{
	if (m_sizePreview && m_sizePreview->pThread)
	{
		auto& state = *m_sizePreview;
		if (state.closingResult)
			return;
		state.closingResult = dialogResult;
		state.job.cancelled.store(true);
		SetDlgItemText(IDC_COMPRESS_MODE_DESC, _T("正在结束当前测算，请稍候..."));
		GetDlgItem(IDOK)->EnableWindow(FALSE);
		GetDlgItem(IDCANCEL)->EnableWindow(FALSE);
		return;
	}
	if (m_sizePreview && m_sizePreview->timer)
		KillTimer(m_sizePreview->timer);
	EndDialog(dialogResult);
}

void CPDFCompressDlg::OnCancel()
{
	finishSizePreview(IDCANCEL);
}

void CPDFCompressDlg::DoDataExchange(CDataExchange* pDX)
{
	CDialogEx::DoDataExchange(pDX);
	DDX_Control(pDX, IDC_COMPRESS_DOC_INFO, m_staticDocInfo);
	DDX_Control(pDX, IDC_COMPRESS_PRESET_STANDARD, m_radioStandard);
	DDX_Control(pDX, IDC_COMPRESS_PRESET_HIGH, m_radioHigh);
	DDX_Control(pDX, IDC_COMPRESS_PRESET_EXTREME, m_radioExtreme);
	DDX_Control(pDX, IDC_COMPRESS_PRESET_LOSSLESS, m_radioLossless);
	DDX_Control(pDX, IDC_COMPRESS_MODE_DESC, m_staticModeDesc);
}

BOOL CPDFCompressDlg::OnInitDialog()
{
	CDialogEx::OnInitDialog();

	CString docSummary;
	if (m_fileSizeBytes > 0)
	{
		docSummary.Format(_T("%s  （共 %d 页 · 当前大小 %s）"),
			m_docFileName.GetString(),
			max(1, m_totalPages),
			FormatPdfFileSizeText(m_fileSizeBytes).GetString());
	}
	else
	{
		docSummary.Format(_T("%s  （共 %d 页）"),
			m_docFileName.GetString(),
			max(1, m_totalPages));
	}
	m_staticDocInfo.SetWindowText(docSummary);

	m_radioStandard.SetCheck(m_preset == PDFCompressPreset::Standard ? BST_CHECKED : BST_UNCHECKED);
	m_radioHigh.SetCheck(m_preset == PDFCompressPreset::HighQuality ? BST_CHECKED : BST_UNCHECKED);
	m_radioExtreme.SetCheck(m_preset == PDFCompressPreset::Extreme ? BST_CHECKED : BST_UNCHECKED);
	m_radioLossless.SetCheck(m_preset == PDFCompressPreset::Lossless ? BST_CHECKED : BST_UNCHECKED);

	updateModeDescription();
	if (m_sizePreview)
	{
		m_sizePreview->timer = SetTimer(1, 150, nullptr);
		if (m_sizePreview->timer)
			startNextSizePreview();
		else
		{
			for (UINT controlId : m_sizePreview->sizeControlIds)
				SetDlgItemText(controlId, _T("无法启动测算，可直接开始压缩"));
		}
	}
	return TRUE;
}

PDFCompressPreset CPDFCompressDlg::readCurrentPresetFromRadios() const
{
	if (m_radioHigh.GetCheck() == BST_CHECKED)
		return PDFCompressPreset::HighQuality;
	if (m_radioExtreme.GetCheck() == BST_CHECKED)
		return PDFCompressPreset::Extreme;
	if (m_radioLossless.GetCheck() == BST_CHECKED)
		return PDFCompressPreset::Lossless;
	return PDFCompressPreset::Standard;
}

void CPDFCompressDlg::OnPresetChanged()
{
	if (m_sizePreview && m_sizePreview->closingResult)
		return;
	m_preset = readCurrentPresetFromRadios();
	updateModeDescription();
}

void CPDFCompressDlg::updateModeDescription()
{
	LPCTSTR pDesc = _T("");
	switch (m_preset)
	{
	case PDFCompressPreset::HighQuality:
		pDesc = _T("说明：将高于 350 DPI 的大图优化至 300 DPI（高质量编码），文字、目录书签与批注 100% 矢量无损，适合高清打印。");
		break;
	case PDFCompressPreset::Extreme:
		pDesc = _T("说明：将图片压缩至约 96 DPI 高压缩比格式，对数百兆扫描件压缩率极高，文字与书签仍保持矢量清晰。");
		break;
	case PDFCompressPreset::Lossless:
		pDesc = _T("说明：完全不改变图片像素与画质，仅清除历史编辑残留、合并重复嵌入资源并重新高倍率无损压缩数据流。");
		break;
	case PDFCompressPreset::Standard:
	default:
		pDesc = _T("说明：将超大图片智能重采样至约 150 DPI，几百兆扫描件通常可缩减 70%~90% 体积，文字、书签与批注完全无损。");
		break;
	}
	if (m_staticModeDesc.GetSafeHwnd())
		m_staticModeDesc.SetWindowText(pDesc);
}

void CPDFCompressDlg::OnOK()
{
	if (m_sizePreview && m_sizePreview->closingResult)
		return;
	m_preset = readCurrentPresetFromRadios();
	finishSizePreview(IDOK);
}

// ============================================================================
// 压缩主入口流程（对话框选择 + 保存路径 + 后台进度弹窗 + 原子替换）
// ============================================================================

bool RunCompressDocumentDialog(
	CWnd* pParent,
	const CString& sourceFilePath,
	const CString& displayFileName,
	int totalPages,
	const std::vector<char>& password,
	const std::map<int, int>& viewerRotations,
	const std::function<void(const CString&)>& onBeforeReplaceTarget,
	const std::function<void(const CString&, bool)>& onAfterReplaceTarget,
	PDFCompressResult& outResult)
{
	outResult = PDFCompressResult{};
	if (sourceFilePath.IsEmpty() || totalPages <= 0)
	{
		outResult.errorMessage = _T("当前文档路径无效或未打开。");
		return false;
	}

	uint64_t origBytes = 0;
	QueryPdfFileSizeBytes(sourceFilePath, origBytes);
	outResult.originalBytes = origBytes;

	int savedPresetInt = static_cast<int>(
		AfxGetApp()->GetProfileInt(_T("Compress"), _T("Preset"), 0));
	if (savedPresetInt < static_cast<int>(PDFCompressPreset::Standard) ||
		savedPresetInt > static_cast<int>(PDFCompressPreset::Lossless))
	{
		savedPresetInt = static_cast<int>(PDFCompressPreset::Standard);
	}

	CPDFCompressDlg compressDlg(
		displayFileName.IsEmpty() ? sourceFilePath : displayFileName,
		totalPages,
		origBytes,
		static_cast<PDFCompressPreset>(savedPresetInt),
		pParent);
	compressDlg.ConfigureSizePreview(sourceFilePath, password, viewerRotations);
	if (compressDlg.DoModal() != IDOK)
	{
		outResult.cancelled = true;
		return false;
	}

	const PDFCompressPreset chosenPreset = compressDlg.GetSelectedPreset();
	AfxGetApp()->WriteProfileInt(_T("Compress"), _T("Preset"), static_cast<int>(chosenPreset));

	const CString defaultOutPath = BuildDefaultCompressedPdfPath(sourceFilePath);
	CFileDialog saveDlg(
		FALSE,
		_T("pdf"),
		defaultOutPath,
		OFN_HIDEREADONLY | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST,
		_T("PDF 文档 (*.pdf)|*.pdf||"),
		pParent);
	saveDlg.m_ofn.lpstrTitle = _T("保存压缩后的 PDF 文件");
	if (saveDlg.DoModal() != IDOK)
	{
		outResult.cancelled = true;
		return false;
	}

	const CString targetFilePath = saveDlg.GetPathName();
	if (targetFilePath.IsEmpty())
	{
		outResult.cancelled = true;
		return false;
	}

	CString tempFilePath;
	if (!CreateSiblingTempPdfFile(targetFilePath, _T("XGC"), tempFilePath))
	{
		outResult.errorMessage = _T("无法在目标目录创建临时文件，请检查磁盘空间与目录写入权限。");
		return false;
	}

	CompressWorkerContext job;
	job.sourceFilePath = sourceFilePath;
	job.tempOutputPath = tempFilePath;
	job.password = password;
	job.viewerRotations = viewerRotations;
	job.preset = chosenPreset;
	job.expectedPages = totalPages;
	job.UpdateStatus(_T("正在准备压缩 PDF 文件..."), 1, false);

	CProgressDlg progressDlg(pParent);
	progressDlg.SetLoadCancelNotification(false);
	const bool hasProgressWnd = (progressDlg.Create(IDD_PROGRESS_DIALOG, pParent) != FALSE);
	if (hasProgressWnd)
	{
		progressDlg.SetWindowText(_T("正在压缩 PDF（本地处理）"));
		progressDlg.SetIndeterminate(false);
		progressDlg.SetProgress(1);
		progressDlg.SetStatus(_T("正在准备压缩 PDF 文件..."));
		progressDlg.ShowWindow(SW_SHOW);
		if (pParent && pParent->GetSafeHwnd())
			pParent->EnableWindow(FALSE);
		progressDlg.EnableWindow(TRUE);
	}

	auto closeProgressWnd = [&]()
	{
		if (hasProgressWnd)
		{
			if (pParent && pParent->GetSafeHwnd())
				pParent->EnableWindow(TRUE);
			if (progressDlg.GetSafeHwnd())
				progressDlg.DestroyWindow();
			if (pParent && pParent->GetSafeHwnd())
				pParent->SetActiveWindow();
		}
	};

	CWinThread* pWorker = AfxBeginThread(
		&CompressWorkerThreadProc, &job, THREAD_PRIORITY_NORMAL, 0, CREATE_SUSPENDED);
	if (!pWorker)
	{
		closeProgressWnd();
		DeleteTempPdfFile(tempFilePath);
		outResult.errorMessage = _T("无法启动后台压缩工作线程。");
		return false;
	}
	pWorker->m_bAutoDelete = FALSE;
	pWorker->ResumeThread();

	CString lastShownStatus;
	int lastShownPercent = -1;
	bool lastShownIndeterminate = false;

	const HANDLE hThread = pWorker->m_hThread;
	for (;;)
	{
		const DWORD waitRes = ::MsgWaitForMultipleObjects(1, &hThread, FALSE, 40, QS_ALLINPUT);
		if (waitRes == WAIT_OBJECT_0)
			break;

		MSG msg;
		while (::PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE))
		{
			if (hasProgressWnd && progressDlg.GetSafeHwnd() && progressDlg.IsDialogMessage(&msg))
				continue;
			::TranslateMessage(&msg);
			::DispatchMessage(&msg);
		}

		if (hasProgressWnd && progressDlg.GetSafeHwnd())
		{
			if (progressDlg.IsCancelled() && !job.cancelled.load())
				job.cancelled.store(true);

			if (!progressDlg.IsCancelled())
			{
				const bool curIndet = job.indeterminate.load();
				const int curPct = job.progressPercent.load();
				const CString curStatus = job.GetStatusSnapshot();

				if (curIndet != lastShownIndeterminate)
				{
					progressDlg.SetIndeterminate(curIndet);
					lastShownIndeterminate = curIndet;
					if (!curIndet)
						lastShownPercent = -1;
				}
				if (!curIndet && curPct != lastShownPercent)
				{
					progressDlg.SetProgress(curPct);
					lastShownPercent = curPct;
				}
				if (curStatus != lastShownStatus && !curStatus.IsEmpty())
				{
					progressDlg.SetStatus(curStatus);
					lastShownStatus = curStatus;
				}
			}
		}
	}

	::WaitForSingleObject(hThread, INFINITE);
	delete pWorker;
	pWorker = nullptr;

	closeProgressWnd();

	if (job.cancelled.load())
	{
		DeleteTempPdfFile(tempFilePath);
		outResult.cancelled = true;
		return false;
	}

	if (!job.workerSucceeded)
	{
		DeleteTempPdfFile(tempFilePath);
		outResult.errorMessage = job.errorMsg.IsEmpty() ?
			_T("压缩 PDF 文件失败。") : job.errorMsg;
		return false;
	}

	uint64_t tempBytes = 0;
	if (!QueryPdfFileSizeBytes(tempFilePath, tempBytes) || tempBytes == 0)
	{
		DeleteTempPdfFile(tempFilePath);
		outResult.errorMessage = _T("无法读取压缩后生成的文件，请检查磁盘空间。");
		return false;
	}

	const CString normSource = NormalizeFullFilePath(sourceFilePath);
	const CString normTarget = NormalizeFullFilePath(targetFilePath);
	const bool savingOverSource = (normSource.CompareNoCase(normTarget) == 0);
	const bool hasViewerRotations = HasAnyNonZeroRotation(viewerRotations);

	// 单调体积保护：若源文档本身已高度精简（重编码后未能缩小）且无需固化新旋转角度，绝不输出比原件更大的文件
	if (origBytes > 0 && tempBytes >= origBytes && !hasViewerRotations)
	{
		DeleteTempPdfFile(tempFilePath);
		if (savingOverSource)
		{
			outResult.succeeded = true;
			outResult.keptOriginalFile = true;
			outResult.outputFilePath = targetFilePath;
			outResult.compressedBytes = origBytes;
			outResult.recompressedImageCount = 0;
			return true;
		}

		// 若目标路径恰好在另一标签页打开，同样先通知释放句柄再复制
		if (onBeforeReplaceTarget)
			onBeforeReplaceTarget(targetFilePath);
		const bool copied = CopyPdfFileExact(sourceFilePath, targetFilePath);
		if (onAfterReplaceTarget)
			onAfterReplaceTarget(targetFilePath, copied);

		if (!copied)
		{
			outResult.errorMessage = _T("目标 PDF 文件正被占用或无写入权限，无法保存。");
			return false;
		}

		outResult.succeeded = true;
		outResult.keptOriginalFile = true;
		outResult.outputFilePath = targetFilePath;
		outResult.compressedBytes = origBytes;
		outResult.recompressedImageCount = 0;
		return true;
	}

	if (onBeforeReplaceTarget)
		onBeforeReplaceTarget(targetFilePath);

	const bool moved = ReplaceTargetPdfFile(tempFilePath, targetFilePath);
	if (!moved)
	{
		DeleteTempPdfFile(tempFilePath);
		outResult.errorMessage = _T("目标 PDF 文件正被其他程序占用或无写入权限，无法覆盖保存。");
	}

	if (onAfterReplaceTarget)
		onAfterReplaceTarget(targetFilePath, moved);

	if (!moved)
		return false;

	uint64_t finalBytes = tempBytes;
	QueryPdfFileSizeBytes(targetFilePath, finalBytes);

	outResult.succeeded = true;
	outResult.outputFilePath = targetFilePath;
	outResult.compressedBytes = finalBytes;
	outResult.recompressedImageCount = job.recompressedImages;
	return true;
}
