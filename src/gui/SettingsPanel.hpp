#pragma once

#include "core/Options.hpp"

#include <wx/scrolwin.h>

class wxArrayString;
class wxCheckBox;
class wxChoice;
class wxSizer;
class wxSlider;
class wxSpinCtrl;
class wxSpinCtrlDouble;
class wxStaticBoxSizer;
class wxStaticText;
class wxTextCtrl;

class SettingsPanel : public wxScrolledWindow
{
public:
    explicit SettingsPanel(wxWindow* parent);

    void setOptions(const fc::ConversionOptions& options);
    void applyTo(fc::ConversionOptions& options) const;

private:
    struct SliderSpin {
        wxSlider* slider = nullptr;
        wxSpinCtrl* spin = nullptr;
        wxStaticText* valueLabel = nullptr;
        int minValue = 0;
        int maxValue = 0;
        wxString unit;
    };

    wxStaticBoxSizer* MakeSection(wxSizer* parent, const wxString& title);
    wxCheckBox* AddCheckBox(wxSizer* parent, const wxString& label, bool value);
    wxChoice* AddChoiceRow(wxSizer* parent, const wxString& label,
                           const wxArrayString& items, int selection);
    wxTextCtrl* AddTextRow(wxSizer* parent, const wxString& label, const wxString& value);
    wxSpinCtrl* AddIntSpinRow(wxSizer* parent, const wxString& label, int value,
                              int minValue, int maxValue, const wxString& unit = wxEmptyString);
    wxSpinCtrlDouble* AddDoubleSpinRow(wxSizer* parent, const wxString& label, double value,
                                       double minValue, double maxValue, const wxString& unit = wxEmptyString);
    SliderSpin MakeSliderSpin(wxSizer* parent, const wxString& label,
                              int minValue, int maxValue, int value, const wxString& unit);
    void SetSliderSpinValue(const SliderSpin& sliderSpin, int value) const;
    int GetSliderSpinValue(const SliderSpin& sliderSpin, int fallback) const;

    // PDF
    wxChoice* m_pdfPageChoice = nullptr;
    wxCheckBox* m_pdfLandscape = nullptr;
    wxSpinCtrlDouble* m_pdfCustomWidthMm = nullptr;
    wxSpinCtrlDouble* m_pdfCustomHeightMm = nullptr;
    wxSpinCtrlDouble* m_pdfMarginTop = nullptr;
    wxSpinCtrlDouble* m_pdfMarginRight = nullptr;
    wxSpinCtrlDouble* m_pdfMarginBottom = nullptr;
    wxSpinCtrlDouble* m_pdfMarginLeft = nullptr;
    SliderSpin m_pdfDpi;
    SliderSpin m_pdfJpegQuality;
    wxCheckBox* m_pdfFitToPage = nullptr;
    wxCheckBox* m_pdfSearchableTextLayer = nullptr;

    // Image
    wxChoice* m_imageFormatChoice = nullptr;
    SliderSpin m_imageDpi;
    SliderSpin m_imageQuality;

    // OCR
    wxCheckBox* m_ocrEnabled = nullptr;
    wxCheckBox* m_ocrImages = nullptr;
    wxTextCtrl* m_ocrLanguage = nullptr;
    wxChoice* m_ocrEngineChoice = nullptr;
    SliderSpin m_ocrDpi;
    wxCheckBox* m_ocrPreprocess = nullptr;
    wxCheckBox* m_ocrPreserveLayout = nullptr;
    wxCheckBox* m_ocrAutoScannedPdf = nullptr;

    // Word
    wxCheckBox* m_wordEditable = nullptr;
    wxCheckBox* m_wordPageImageFallback = nullptr;
    wxSpinCtrl* m_wordFallbackImageDpi = nullptr;

    // Excel
    wxCheckBox* m_excelFitToPage = nullptr;
    wxCheckBox* m_excelRepeatHeaderRow = nullptr;
    wxCheckBox* m_excelPageImageFallback = nullptr;
    wxTextCtrl* m_excelSheetName = nullptr;
    wxSpinCtrl* m_excelFallbackImageDpi = nullptr;

    // Text
    wxChoice* m_textEncodingChoice = nullptr;
    wxSpinCtrl* m_textWrapWidth = nullptr;
};
