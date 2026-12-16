#include "gui/SettingsPanel.hpp"

#include <wx/arrstr.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/sizer.h>
#include <wx/slider.h>
#include <wx/spinctrl.h>
#include <wx/statbox.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/wx.h>

namespace {

std::string WxToStd(const wxString& value)
{
    return std::string(value.ToUTF8().data());
}

wxString StdToWx(const std::string& value)
{
    return wxString::FromUTF8(value.c_str());
}

const fc::Format kImageFormats[] = {
    fc::Format::Png, fc::Format::Jpeg, fc::Format::Bmp,
    fc::Format::Tiff, fc::Format::Webp, fc::Format::Gif};

const char* kTextEncodings[] = {"UTF-8", "UTF-16LE", "Windows-1252"};

int PageChoiceIndex(fc::PageChoice choice)
{
    switch (choice) {
    case fc::PageChoice::A4: return 0;
    case fc::PageChoice::Letter: return 1;
    case fc::PageChoice::A3: return 2;
    case fc::PageChoice::Custom: return 3;
    }
    return 0;
}

fc::PageChoice PageChoiceFromIndex(int index)
{
    switch (index) {
    case 0: return fc::PageChoice::A4;
    case 1: return fc::PageChoice::Letter;
    case 2: return fc::PageChoice::A3;
    case 3: return fc::PageChoice::Custom;
    default: return fc::PageChoice::A4;
    }
}

int ImageFormatIndex(fc::Format format)
{
    const int count = static_cast<int>(sizeof(kImageFormats) / sizeof(kImageFormats[0]));
    for (int i = 0; i < count; ++i) {
        if (kImageFormats[i] == format) {
            return i;
        }
    }
    return 0;
}

fc::Format ImageFormatFromIndex(int index)
{
    const int count = static_cast<int>(sizeof(kImageFormats) / sizeof(kImageFormats[0]));
    if (index >= 0 && index < count) {
        return kImageFormats[index];
    }
    return fc::Format::Png;
}

int OcrEngineIndex(fc::OcrEngineChoice engine)
{
    switch (engine) {
    case fc::OcrEngineChoice::Auto: return 0;
    case fc::OcrEngineChoice::Tesseract: return 1;
    case fc::OcrEngineChoice::Windows: return 2;
    }
    return 0;
}

fc::OcrEngineChoice OcrEngineFromIndex(int index)
{
    switch (index) {
    case 0: return fc::OcrEngineChoice::Auto;
    case 1: return fc::OcrEngineChoice::Tesseract;
    case 2: return fc::OcrEngineChoice::Windows;
    default: return fc::OcrEngineChoice::Auto;
    }
}

int TextEncodingIndex(const std::string& encoding)
{
    const int count = static_cast<int>(sizeof(kTextEncodings) / sizeof(kTextEncodings[0]));
    for (int i = 0; i < count; ++i) {
        if (StdToWx(encoding).CmpNoCase(kTextEncodings[i]) == 0) {
            return i;
        }
    }
    return 0;
}

std::string TextEncodingFromIndex(int index)
{
    const int count = static_cast<int>(sizeof(kTextEncodings) / sizeof(kTextEncodings[0]));
    if (index >= 0 && index < count) {
        return kTextEncodings[index];
    }
    return "UTF-8";
}

wxString FormatSliderValue(int value, const wxString& unit)
{
    if (unit.empty()) {
        return wxString::Format("%d", value);
    }
    return wxString::Format("%d %s", value, unit);
}

} // namespace

SettingsPanel::SettingsPanel(wxWindow* parent)
    : wxScrolledWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                       wxVSCROLL | wxTAB_TRAVERSAL)
{
    SetScrollRate(0, 10);

    auto* mainSizer = new wxBoxSizer(wxVERTICAL);

    // --- PDF -------------------------------------------------------------
    {
        wxStaticBoxSizer* box = MakeSection(mainSizer, "PDF");
        wxArrayString pageItems;
        pageItems.Add("A4");
        pageItems.Add("Letter");
        pageItems.Add("A3");
        pageItems.Add("Custom");
        m_pdfPageChoice = AddChoiceRow(box, "Page size", pageItems, 0);
        m_pdfLandscape = AddCheckBox(box, "Landscape", false);
        m_pdfCustomWidthMm = AddDoubleSpinRow(box, "Custom width", 210.0, 10.0, 1000.0, "mm");
        m_pdfCustomHeightMm = AddDoubleSpinRow(box, "Custom height", 297.0, 10.0, 1000.0, "mm");
        m_pdfMarginTop = AddDoubleSpinRow(box, "Top margin", 15.0, 0.0, 50.0, "mm");
        m_pdfMarginRight = AddDoubleSpinRow(box, "Right margin", 15.0, 0.0, 50.0, "mm");
        m_pdfMarginBottom = AddDoubleSpinRow(box, "Bottom margin", 15.0, 0.0, 50.0, "mm");
        m_pdfMarginLeft = AddDoubleSpinRow(box, "Left margin", 15.0, 0.0, 50.0, "mm");
        m_pdfDpi = MakeSliderSpin(box, "DPI", 72, 600, 300, "dpi");
        m_pdfJpegQuality = MakeSliderSpin(box, "JPEG quality", 10, 100, 90, "");
        m_pdfFitToPage = AddCheckBox(box, "Fit to page", true);
        m_pdfSearchableTextLayer = AddCheckBox(box, "Searchable text layer (OCR)", false);
    }

    // --- Image -----------------------------------------------------------
    {
        wxStaticBoxSizer* box = MakeSection(mainSizer, "Image");
        wxArrayString formatItems;
        formatItems.Add("PNG");
        formatItems.Add("JPEG");
        formatItems.Add("BMP");
        formatItems.Add("TIFF");
        formatItems.Add("WebP");
        formatItems.Add("GIF");
        m_imageFormatChoice = AddChoiceRow(box, "Format", formatItems, 0);
        m_imageDpi = MakeSliderSpin(box, "DPI", 72, 600, 300, "dpi");
        m_imageQuality = MakeSliderSpin(box, "Quality", 10, 100, 90, "");
    }

    // --- OCR -------------------------------------------------------------
    {
        wxStaticBoxSizer* box = MakeSection(mainSizer, "OCR");
        m_ocrEnabled = AddCheckBox(box, "Enable OCR", true);
        m_ocrImages = AddCheckBox(box, "OCR images (to text formats)", true);
        m_ocrLanguage = AddTextRow(box, "Language", "eng");
        wxArrayString engineItems;
        engineItems.Add("Auto");
        engineItems.Add("Tesseract");
        engineItems.Add("Windows");
        m_ocrEngineChoice = AddChoiceRow(box, "Engine", engineItems, 0);
        m_ocrDpi = MakeSliderSpin(box, "DPI", 72, 600, 300, "dpi");
        m_ocrPreprocess = AddCheckBox(box, "Preprocess", true);
        m_ocrPreserveLayout = AddCheckBox(box, "Preserve layout", true);
        m_ocrAutoScannedPdf = AddCheckBox(box, "Auto OCR scanned PDF", true);
    }

    // --- Word ------------------------------------------------------------
    {
        wxStaticBoxSizer* box = MakeSection(mainSizer, "Word");
        m_wordEditable = AddCheckBox(box, "Editable", true);
        m_wordPageImageFallback = AddCheckBox(box, "Page image fallback", false);
        m_wordFallbackImageDpi = AddIntSpinRow(box, "Fallback image DPI", 200, 72, 600, "dpi");
    }

    // --- Excel -----------------------------------------------------------
    {
        wxStaticBoxSizer* box = MakeSection(mainSizer, "Excel");
        m_excelFitToPage = AddCheckBox(box, "Fit to page", true);
        m_excelRepeatHeaderRow = AddCheckBox(box, "Repeat header row", true);
        m_excelPageImageFallback = AddCheckBox(box, "Page image fallback", false);
        m_excelSheetName = AddTextRow(box, "Sheet name", "Sheet1");
        m_excelFallbackImageDpi = AddIntSpinRow(box, "Fallback image DPI", 200, 72, 600, "dpi");
    }

    // --- Text ------------------------------------------------------------
    {
        wxStaticBoxSizer* box = MakeSection(mainSizer, "Text");
        wxArrayString encodingItems;
        encodingItems.Add("UTF-8");
        encodingItems.Add("UTF-16LE");
        encodingItems.Add("Windows-1252");
        m_textEncodingChoice = AddChoiceRow(box, "Encoding", encodingItems, 0);
        m_textWrapWidth = AddIntSpinRow(box, "Wrap width", 0, 0, 500, "");
    }

    SetSizer(mainSizer);
    mainSizer->Layout();
    FitInside();

    Bind(wxEVT_SIZE, [this](wxSizeEvent& event) {
        FitInside();
        event.Skip();
    });
}

wxStaticBoxSizer* SettingsPanel::MakeSection(wxSizer* parent, const wxString& title)
{
    auto* box = new wxStaticBoxSizer(wxVERTICAL, this, title);
    parent->Add(box, 0, wxEXPAND | wxALL, 5);
    return box;
}

wxCheckBox* SettingsPanel::AddCheckBox(wxSizer* parent, const wxString& label, bool value)
{
    auto* checkBox = new wxCheckBox(this, wxID_ANY, label);
    checkBox->SetValue(value);
    parent->Add(checkBox, 0, wxALL, 2);
    return checkBox;
}

wxChoice* SettingsPanel::AddChoiceRow(wxSizer* parent, const wxString& label,
                                      const wxArrayString& items, int selection)
{
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    auto* text = new wxStaticText(this, wxID_ANY, label);
    text->SetMinSize(wxSize(110, -1));
    auto* choice = new wxChoice(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, items);
    choice->SetSelection(selection);
    row->Add(text, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 5);
    row->Add(choice, 1, wxEXPAND);
    parent->Add(row, 0, wxEXPAND | wxALL, 2);
    return choice;
}

wxTextCtrl* SettingsPanel::AddTextRow(wxSizer* parent, const wxString& label, const wxString& value)
{
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    auto* text = new wxStaticText(this, wxID_ANY, label);
    text->SetMinSize(wxSize(110, -1));
    auto* edit = new wxTextCtrl(this, wxID_ANY, value);
    row->Add(text, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 5);
    row->Add(edit, 1, wxEXPAND);
    parent->Add(row, 0, wxEXPAND | wxALL, 2);
    return edit;
}

wxSpinCtrl* SettingsPanel::AddIntSpinRow(wxSizer* parent, const wxString& label, int value,
                                         int minValue, int maxValue, const wxString& unit)
{
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    auto* text = new wxStaticText(this, wxID_ANY, label);
    text->SetMinSize(wxSize(110, -1));
    auto* spin = new wxSpinCtrl(this, wxID_ANY, wxString::Format("%d", value),
                                wxDefaultPosition, wxSize(80, -1));
    spin->SetRange(minValue, maxValue);
    spin->SetValue(value);
    row->Add(text, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 5);
    row->Add(spin, 0, wxALIGN_CENTER_VERTICAL);
    if (!unit.empty()) {
        row->Add(new wxStaticText(this, wxID_ANY, unit), 0,
                 wxALIGN_CENTER_VERTICAL | wxLEFT, 5);
    }
    parent->Add(row, 0, wxEXPAND | wxALL, 2);
    return spin;
}

wxSpinCtrlDouble* SettingsPanel::AddDoubleSpinRow(wxSizer* parent, const wxString& label, double value,
                                                  double minValue, double maxValue, const wxString& unit)
{
    auto* row = new wxBoxSizer(wxHORIZONTAL);
    auto* text = new wxStaticText(this, wxID_ANY, label);
    text->SetMinSize(wxSize(110, -1));
    auto* spin = new wxSpinCtrlDouble(this, wxID_ANY, wxString::Format("%.1f", value),
                                      wxDefaultPosition, wxSize(80, -1));
    spin->SetRange(minValue, maxValue);
    spin->SetDigits(1);
    spin->SetIncrement(0.5);
    spin->SetValue(value);
    row->Add(text, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 5);
    row->Add(spin, 0, wxALIGN_CENTER_VERTICAL);
    if (!unit.empty()) {
        row->Add(new wxStaticText(this, wxID_ANY, unit), 0,
                 wxALIGN_CENTER_VERTICAL | wxLEFT, 5);
    }
    parent->Add(row, 0, wxEXPAND | wxALL, 2);
    return spin;
}

SettingsPanel::SliderSpin SettingsPanel::MakeSliderSpin(wxSizer* parent, const wxString& label,
                                                        int minValue, int maxValue, int value,
                                                        const wxString& unit)
{
    SliderSpin result;
    result.minValue = minValue;
    result.maxValue = maxValue;
    result.unit = unit;

    auto* row = new wxBoxSizer(wxHORIZONTAL);
    auto* text = new wxStaticText(this, wxID_ANY, label);
    text->SetMinSize(wxSize(85, -1));

    result.slider = new wxSlider(this, wxID_ANY, value, minValue, maxValue);
    result.spin = new wxSpinCtrl(this, wxID_ANY, wxString::Format("%d", value),
                                 wxDefaultPosition, wxSize(58, -1));
    result.spin->SetRange(minValue, maxValue);
    result.spin->SetValue(value);
    result.valueLabel = new wxStaticText(this, wxID_ANY, FormatSliderValue(value, unit));
    result.valueLabel->SetMinSize(wxSize(48, -1));

    row->Add(text, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 3);
    row->Add(result.slider, 1, wxALIGN_CENTER_VERTICAL);
    row->Add(result.spin, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 3);
    row->Add(result.valueLabel, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 3);
    parent->Add(row, 0, wxEXPAND | wxALL, 2);

    const SliderSpin captured = result;
    result.slider->Bind(wxEVT_SLIDER, [this, captured](wxCommandEvent& event) {
        SetSliderSpinValue(captured, event.GetInt());
        event.Skip();
    }, result.slider->GetId());
    result.spin->Bind(wxEVT_SPINCTRL, [this, captured](wxSpinEvent& event) {
        SetSliderSpinValue(captured, event.GetInt());
        event.Skip();
    }, result.spin->GetId());

    return result;
}

void SettingsPanel::SetSliderSpinValue(const SliderSpin& sliderSpin, int value) const
{
    int clamped = value;
    if (sliderSpin.slider != nullptr && sliderSpin.maxValue >= sliderSpin.minValue) {
        if (clamped < sliderSpin.minValue) {
            clamped = sliderSpin.minValue;
        }
        if (clamped > sliderSpin.maxValue) {
            clamped = sliderSpin.maxValue;
        }
    }
    if (sliderSpin.slider != nullptr) {
        sliderSpin.slider->SetValue(clamped);
    }
    if (sliderSpin.spin != nullptr) {
        sliderSpin.spin->SetValue(clamped);
    }
    if (sliderSpin.valueLabel != nullptr) {
        sliderSpin.valueLabel->SetLabel(FormatSliderValue(clamped, sliderSpin.unit));
    }
}

int SettingsPanel::GetSliderSpinValue(const SliderSpin& sliderSpin, int fallback) const
{
    if (sliderSpin.spin != nullptr) {
        return sliderSpin.spin->GetValue();
    }
    if (sliderSpin.slider != nullptr) {
        return sliderSpin.slider->GetValue();
    }
    return fallback;
}

void SettingsPanel::setOptions(const fc::ConversionOptions& options)
{
    if (m_pdfPageChoice != nullptr) {
        m_pdfPageChoice->SetSelection(PageChoiceIndex(options.pdf.page.choice));
    }
    if (m_pdfLandscape != nullptr) {
        m_pdfLandscape->SetValue(options.pdf.page.landscape);
    }
    if (m_pdfCustomWidthMm != nullptr) {
        m_pdfCustomWidthMm->SetValue(options.pdf.page.customWidthMm);
    }
    if (m_pdfCustomHeightMm != nullptr) {
        m_pdfCustomHeightMm->SetValue(options.pdf.page.customHeightMm);
    }
    if (m_pdfMarginTop != nullptr) {
        m_pdfMarginTop->SetValue(options.pdf.page.margins.top);
    }
    if (m_pdfMarginRight != nullptr) {
        m_pdfMarginRight->SetValue(options.pdf.page.margins.right);
    }
    if (m_pdfMarginBottom != nullptr) {
        m_pdfMarginBottom->SetValue(options.pdf.page.margins.bottom);
    }
    if (m_pdfMarginLeft != nullptr) {
        m_pdfMarginLeft->SetValue(options.pdf.page.margins.left);
    }
    SetSliderSpinValue(m_pdfDpi, options.pdf.dpi);
    SetSliderSpinValue(m_pdfJpegQuality, options.pdf.jpegQuality);
    if (m_pdfFitToPage != nullptr) {
        m_pdfFitToPage->SetValue(options.pdf.fitToPage);
    }
    if (m_pdfSearchableTextLayer != nullptr) {
        m_pdfSearchableTextLayer->SetValue(options.pdf.searchableTextLayer);
    }

    if (m_imageFormatChoice != nullptr) {
        m_imageFormatChoice->SetSelection(ImageFormatIndex(options.image.format));
    }
    SetSliderSpinValue(m_imageDpi, options.image.dpi);
    SetSliderSpinValue(m_imageQuality, options.image.quality);

    if (m_ocrEnabled != nullptr) {
        m_ocrEnabled->SetValue(options.ocr.enabled);
    }
    if (m_ocrImages != nullptr) {
        m_ocrImages->SetValue(options.ocr.ocrImages);
    }
    if (m_ocrLanguage != nullptr) {
        m_ocrLanguage->SetValue(StdToWx(options.ocr.language));
    }
    if (m_ocrEngineChoice != nullptr) {
        m_ocrEngineChoice->SetSelection(OcrEngineIndex(options.ocr.engine));
    }
    SetSliderSpinValue(m_ocrDpi, options.ocr.dpi);
    if (m_ocrPreprocess != nullptr) {
        m_ocrPreprocess->SetValue(options.ocr.preprocess);
    }
    if (m_ocrPreserveLayout != nullptr) {
        m_ocrPreserveLayout->SetValue(options.ocr.preserveLayout);
    }
    if (m_ocrAutoScannedPdf != nullptr) {
        m_ocrAutoScannedPdf->SetValue(options.ocr.autoOcrScannedPdf);
    }

    if (m_wordEditable != nullptr) {
        m_wordEditable->SetValue(options.word.editable);
    }
    if (m_wordPageImageFallback != nullptr) {
        m_wordPageImageFallback->SetValue(options.word.pageImageFallback);
    }
    if (m_wordFallbackImageDpi != nullptr) {
        m_wordFallbackImageDpi->SetValue(options.word.fallbackImageDpi);
    }

    if (m_excelFitToPage != nullptr) {
        m_excelFitToPage->SetValue(options.excel.fitToPage);
    }
    if (m_excelRepeatHeaderRow != nullptr) {
        m_excelRepeatHeaderRow->SetValue(options.excel.repeatHeaderRow);
    }
    if (m_excelPageImageFallback != nullptr) {
        m_excelPageImageFallback->SetValue(options.excel.pageImageFallback);
    }
    if (m_excelSheetName != nullptr) {
        m_excelSheetName->SetValue(StdToWx(options.excel.sheetName));
    }
    if (m_excelFallbackImageDpi != nullptr) {
        m_excelFallbackImageDpi->SetValue(options.excel.fallbackImageDpi);
    }

    if (m_textEncodingChoice != nullptr) {
        m_textEncodingChoice->SetSelection(TextEncodingIndex(options.text.encoding));
    }
    if (m_textWrapWidth != nullptr) {
        m_textWrapWidth->SetValue(options.text.wrapWidth);
    }
}

void SettingsPanel::applyTo(fc::ConversionOptions& options) const
{
    if (m_pdfPageChoice != nullptr) {
        const int selection = m_pdfPageChoice->GetSelection();
        if (selection != -1) {
            options.pdf.page.choice = PageChoiceFromIndex(selection);
        }
    }
    if (m_pdfLandscape != nullptr) {
        options.pdf.page.landscape = m_pdfLandscape->GetValue();
    }
    if (m_pdfCustomWidthMm != nullptr) {
        options.pdf.page.customWidthMm = m_pdfCustomWidthMm->GetValue();
    }
    if (m_pdfCustomHeightMm != nullptr) {
        options.pdf.page.customHeightMm = m_pdfCustomHeightMm->GetValue();
    }
    if (m_pdfMarginTop != nullptr) {
        options.pdf.page.margins.top = m_pdfMarginTop->GetValue();
    }
    if (m_pdfMarginRight != nullptr) {
        options.pdf.page.margins.right = m_pdfMarginRight->GetValue();
    }
    if (m_pdfMarginBottom != nullptr) {
        options.pdf.page.margins.bottom = m_pdfMarginBottom->GetValue();
    }
    if (m_pdfMarginLeft != nullptr) {
        options.pdf.page.margins.left = m_pdfMarginLeft->GetValue();
    }
    options.pdf.dpi = GetSliderSpinValue(m_pdfDpi, options.pdf.dpi);
    options.pdf.jpegQuality = GetSliderSpinValue(m_pdfJpegQuality, options.pdf.jpegQuality);
    if (m_pdfFitToPage != nullptr) {
        options.pdf.fitToPage = m_pdfFitToPage->GetValue();
    }
    if (m_pdfSearchableTextLayer != nullptr) {
        options.pdf.searchableTextLayer = m_pdfSearchableTextLayer->GetValue();
    }

    if (m_imageFormatChoice != nullptr) {
        const int selection = m_imageFormatChoice->GetSelection();
        if (selection != -1) {
            options.image.format = ImageFormatFromIndex(selection);
        }
    }
    options.image.dpi = GetSliderSpinValue(m_imageDpi, options.image.dpi);
    options.image.quality = GetSliderSpinValue(m_imageQuality, options.image.quality);

    if (m_ocrEnabled != nullptr) {
        options.ocr.enabled = m_ocrEnabled->GetValue();
    }
    if (m_ocrImages != nullptr) {
        options.ocr.ocrImages = m_ocrImages->GetValue();
    }
    if (m_ocrLanguage != nullptr) {
        options.ocr.language = WxToStd(m_ocrLanguage->GetValue());
    }
    if (m_ocrEngineChoice != nullptr) {
        const int selection = m_ocrEngineChoice->GetSelection();
        if (selection != -1) {
            options.ocr.engine = OcrEngineFromIndex(selection);
        }
    }
    options.ocr.dpi = GetSliderSpinValue(m_ocrDpi, options.ocr.dpi);
    if (m_ocrPreprocess != nullptr) {
        options.ocr.preprocess = m_ocrPreprocess->GetValue();
    }
    if (m_ocrPreserveLayout != nullptr) {
        options.ocr.preserveLayout = m_ocrPreserveLayout->GetValue();
    }
    if (m_ocrAutoScannedPdf != nullptr) {
        options.ocr.autoOcrScannedPdf = m_ocrAutoScannedPdf->GetValue();
    }

    if (m_wordEditable != nullptr) {
        options.word.editable = m_wordEditable->GetValue();
    }
    if (m_wordPageImageFallback != nullptr) {
        options.word.pageImageFallback = m_wordPageImageFallback->GetValue();
    }
    if (m_wordFallbackImageDpi != nullptr) {
        options.word.fallbackImageDpi = m_wordFallbackImageDpi->GetValue();
    }

    if (m_excelFitToPage != nullptr) {
        options.excel.fitToPage = m_excelFitToPage->GetValue();
    }
    if (m_excelRepeatHeaderRow != nullptr) {
        options.excel.repeatHeaderRow = m_excelRepeatHeaderRow->GetValue();
    }
    if (m_excelPageImageFallback != nullptr) {
        options.excel.pageImageFallback = m_excelPageImageFallback->GetValue();
    }
    if (m_excelSheetName != nullptr) {
        options.excel.sheetName = WxToStd(m_excelSheetName->GetValue());
    }
    if (m_excelFallbackImageDpi != nullptr) {
        options.excel.fallbackImageDpi = m_excelFallbackImageDpi->GetValue();
    }

    if (m_textEncodingChoice != nullptr) {
        const int selection = m_textEncodingChoice->GetSelection();
        if (selection != -1) {
            options.text.encoding = TextEncodingFromIndex(selection);
        }
    }
    if (m_textWrapWidth != nullptr) {
        options.text.wrapWidth = m_textWrapWidth->GetValue();
    }
}
