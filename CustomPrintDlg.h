#pragma once

#include <afxmt.h>
#include <afxdialogex.h>
#include <vector>
#include <mupdf/fitz.h>
#include "resource.h"

enum class PrintPageSubset
{
	All = 0,
	OddOnly = 1,
	EvenOnly = 2
};

class CCustomPrintDlg : public CDialogEx
{
public:
	CCustomPrintDlg(int totalPages, CWnd* pParent = nullptr);
	virtual ~CCustomPrintDlg();

	enum { IDD = IDD_PRINT_DIALOG };

	CString m_printerName;
	BOOL m_bPrintAll;
	int m_pageFrom;
	int m_pageTo;
	int m_copies;
	BOOL m_bCollate;
	BOOL m_bDuplex;
	PrintPageSubset m_pageSubset;
	BOOL m_bReverse;

	std::vector<int> BuildSelectedPages(int maxDocPages = -1) const;

	DEVMODE* GetDevMode()
	{
		return m_devMode.empty() ? nullptr : reinterpret_cast<DEVMODE*>(m_devMode.data());
	}

protected:
	virtual void DoDataExchange(CDataExchange* pDX);
	virtual BOOL OnInitDialog();
	virtual void OnOK();

	afx_msg void OnPrinterChange();
	afx_msg void OnPrintAllRadio();
	afx_msg void OnPrintRangeRadio();
	afx_msg void OnPrintOptionChanged();
	afx_msg void OnPrinterProperties();

	DECLARE_MESSAGE_MAP()

private:
	int m_totalPages;
	CComboBox m_printerCombo;
	CButton m_printAllRadio;
	CButton m_printRangeRadio;
	CEdit m_pageFromEdit;
	CEdit m_pageToEdit;
	CEdit m_copiesEdit;
	CButton m_collateCheck;
	CButton m_duplexCheck;
	CComboBox m_subsetCombo;
	CButton m_reverseCheck;
	CStatic m_pagesPreviewStatic;
	std::vector<DWORD> m_devMode;

	static std::vector<int> FilterAndOrderPages(
		int fromPage1Based, int toPage1Based, PrintPageSubset subset, bool reverseOrder);
	void EnumeratePrinters();
	void UpdateControls();
	void UpdatePagePreview();
};

bool PrintPDFPageToDC(CDC& dcPrint, fz_context* ctx, fz_document* doc,
	int pageNum, int rotation, CCriticalSection& renderLock, int horRes, int verRes);
