#include "core/Settings.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace fc {

namespace {

std::string trim(const std::string& s)
{
    std::size_t begin = 0;
    while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin]))) {
        ++begin;
    }
    std::size_t end = s.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return s.substr(begin, end - begin);
}

std::string toLowerAscii(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

bool parseBool(const std::string& raw, bool& out)
{
    std::string v = toLowerAscii(trim(raw));
    if (v == "1" || v == "true" || v == "yes" || v == "on") {
        out = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "no" || v == "off") {
        out = false;
        return true;
    }
    return false;
}

bool parseInt(const std::string& raw, int& out)
{
    try {
        std::string v = trim(raw);
        std::size_t pos = 0;
        int value = std::stoi(v, &pos);
        if (pos == 0) {
            return false;
        }
        out = value;
        return true;
    } catch (...) {
        return false;
    }
}

bool parseDouble(const std::string& raw, double& out)
{
    try {
        std::string v = trim(raw);
        std::size_t pos = 0;
        double value = std::stod(v, &pos);
        if (pos == 0) {
            return false;
        }
        out = value;
        return true;
    } catch (...) {
        return false;
    }
}

std::string formatDouble(double value)
{
    std::ostringstream ss;
    ss << std::setprecision(10) << std::defaultfloat << value;
    return ss.str();
}

const char* pageChoiceName(PageChoice choice)
{
    switch (choice) {
    case PageChoice::A4: return "A4";
    case PageChoice::Letter: return "Letter";
    case PageChoice::A3: return "A3";
    case PageChoice::Custom: return "Custom";
    }
    return "A4";
}

bool parsePageChoice(const std::string& raw, PageChoice& out)
{
    std::string v = toLowerAscii(trim(raw));
    if (v == "a4") { out = PageChoice::A4; return true; }
    if (v == "letter") { out = PageChoice::Letter; return true; }
    if (v == "a3") { out = PageChoice::A3; return true; }
    if (v == "custom") { out = PageChoice::Custom; return true; }
    return false;
}

const char* ocrEngineName(OcrEngineChoice engine)
{
    switch (engine) {
    case OcrEngineChoice::Auto: return "Auto";
    case OcrEngineChoice::Tesseract: return "Tesseract";
    case OcrEngineChoice::Windows: return "Windows";
    }
    return "Auto";
}

bool parseOcrEngine(const std::string& raw, OcrEngineChoice& out)
{
    std::string v = toLowerAscii(trim(raw));
    if (v == "auto") { out = OcrEngineChoice::Auto; return true; }
    if (v == "tesseract") { out = OcrEngineChoice::Tesseract; return true; }
    if (v == "windows") { out = OcrEngineChoice::Windows; return true; }
    return false;
}

void writeBool(std::ostream& os, const char* key, bool value)
{
    os << key << '=' << (value ? '1' : '0') << '\n';
}

void applyKey(AppSettings& s, const std::string& section, const std::string& key,
              const std::string& value)
{
    int i = 0;
    double d = 0;
    bool b = false;

    if (section == "pdf") {
        if (key == "dpi") { if (parseInt(value, i)) s.defaults.pdf.dpi = i; }
        else if (key == "jpegquality") { if (parseInt(value, i)) s.defaults.pdf.jpegQuality = i; }
        else if (key == "fittopage") { if (parseBool(value, b)) s.defaults.pdf.fitToPage = b; }
        else if (key == "searchabletextlayer") { if (parseBool(value, b)) s.defaults.pdf.searchableTextLayer = b; }
        else if (key == "page") { PageChoice c{}; if (parsePageChoice(value, c)) s.defaults.pdf.page.choice = c; }
        else if (key == "landscape") { if (parseBool(value, b)) s.defaults.pdf.page.landscape = b; }
        else if (key == "customwidthmm") { if (parseDouble(value, d)) s.defaults.pdf.page.customWidthMm = d; }
        else if (key == "customheightmm") { if (parseDouble(value, d)) s.defaults.pdf.page.customHeightMm = d; }
        else if (key == "margintopmm") { if (parseDouble(value, d)) s.defaults.pdf.page.margins.top = d; }
        else if (key == "marginrightmm") { if (parseDouble(value, d)) s.defaults.pdf.page.margins.right = d; }
        else if (key == "marginbottommm") { if (parseDouble(value, d)) s.defaults.pdf.page.margins.bottom = d; }
        else if (key == "marginleftmm") { if (parseDouble(value, d)) s.defaults.pdf.page.margins.left = d; }
    } else if (section == "image") {
        if (key == "format") {
            Format f = formatFromExtension(value);
            if (f != Format::Unknown) s.defaults.image.format = f;
        } else if (key == "dpi") { if (parseInt(value, i)) s.defaults.image.dpi = i; }
        else if (key == "quality") { if (parseInt(value, i)) s.defaults.image.quality = i; }
    } else if (section == "ocr") {
        if (key == "language") { s.defaults.ocr.language = trim(value); }
        else if (key == "dpi") { if (parseInt(value, i)) s.defaults.ocr.dpi = i; }
        else if (key == "preprocess") { if (parseBool(value, b)) s.defaults.ocr.preprocess = b; }
        else if (key == "preservelayout") { if (parseBool(value, b)) s.defaults.ocr.preserveLayout = b; }
        else if (key == "autoocrscannedpdf") { if (parseBool(value, b)) s.defaults.ocr.autoOcrScannedPdf = b; }
        else if (key == "engine") { OcrEngineChoice e{}; if (parseOcrEngine(value, e)) s.defaults.ocr.engine = e; }
    } else if (section == "word") {
        if (key == "editable") { if (parseBool(value, b)) s.defaults.word.editable = b; }
        else if (key == "pageimagefallback") { if (parseBool(value, b)) s.defaults.word.pageImageFallback = b; }
        else if (key == "fallbackimagedpi") { if (parseInt(value, i)) s.defaults.word.fallbackImageDpi = i; }
    } else if (section == "excel") {
        if (key == "fittopage") { if (parseBool(value, b)) s.defaults.excel.fitToPage = b; }
        else if (key == "repeatheaderrow") { if (parseBool(value, b)) s.defaults.excel.repeatHeaderRow = b; }
        else if (key == "sheetname") { s.defaults.excel.sheetName = trim(value); }
        else if (key == "pageimagefallback") { if (parseBool(value, b)) s.defaults.excel.pageImageFallback = b; }
        else if (key == "fallbackimagedpi") { if (parseInt(value, i)) s.defaults.excel.fallbackImageDpi = i; }
    } else if (section == "text") {
        if (key == "encoding") { s.defaults.text.encoding = trim(value); }
        else if (key == "wrapwidth") { if (parseInt(value, i)) s.defaults.text.wrapWidth = i; }
    } else if (section == "app") {
        if (key == "lastoutputdir") { s.lastOutputDir = trim(value); }
        else if (key == "openoutputfolderafterconvert") { if (parseBool(value, b)) s.openOutputFolderAfterConvert = b; }
    }
    // Unknown sections/keys are ignored by design.
}

} // namespace

bool saveSettings(const AppSettings& settings, const std::string& iniPath, std::string& error)
{
    std::ofstream out(iniPath, std::ios::trunc);
    if (!out) {
        error = "saveSettings: cannot open file for writing: " + iniPath;
        return false;
    }

    const ConversionOptions& d = settings.defaults;

    out << "[pdf]\n";
    out << "dpi=" << d.pdf.dpi << '\n';
    out << "jpegQuality=" << d.pdf.jpegQuality << '\n';
    writeBool(out, "fitToPage", d.pdf.fitToPage);
    writeBool(out, "searchableTextLayer", d.pdf.searchableTextLayer);
    out << "page=" << pageChoiceName(d.pdf.page.choice) << '\n';
    writeBool(out, "landscape", d.pdf.page.landscape);
    out << "customWidthMm=" << formatDouble(d.pdf.page.customWidthMm) << '\n';
    out << "customHeightMm=" << formatDouble(d.pdf.page.customHeightMm) << '\n';
    out << "marginTopMm=" << formatDouble(d.pdf.page.margins.top) << '\n';
    out << "marginRightMm=" << formatDouble(d.pdf.page.margins.right) << '\n';
    out << "marginBottomMm=" << formatDouble(d.pdf.page.margins.bottom) << '\n';
    out << "marginLeftMm=" << formatDouble(d.pdf.page.margins.left) << '\n';

    out << "[image]\n";
    {
        std::string ext = extensionForFormat(d.image.format);
        if (!ext.empty() && ext.front() == '.') {
            ext.erase(ext.begin());
        }
        out << "format=" << ext << '\n';
    }
    out << "dpi=" << d.image.dpi << '\n';
    out << "quality=" << d.image.quality << '\n';

    out << "[ocr]\n";
    out << "language=" << d.ocr.language << '\n';
    out << "dpi=" << d.ocr.dpi << '\n';
    writeBool(out, "preprocess", d.ocr.preprocess);
    writeBool(out, "preserveLayout", d.ocr.preserveLayout);
    writeBool(out, "autoOcrScannedPdf", d.ocr.autoOcrScannedPdf);
    out << "engine=" << ocrEngineName(d.ocr.engine) << '\n';

    out << "[word]\n";
    writeBool(out, "editable", d.word.editable);
    writeBool(out, "pageImageFallback", d.word.pageImageFallback);
    out << "fallbackImageDpi=" << d.word.fallbackImageDpi << '\n';

    out << "[excel]\n";
    writeBool(out, "fitToPage", d.excel.fitToPage);
    writeBool(out, "repeatHeaderRow", d.excel.repeatHeaderRow);
    out << "sheetName=" << d.excel.sheetName << '\n';
    writeBool(out, "pageImageFallback", d.excel.pageImageFallback);
    out << "fallbackImageDpi=" << d.excel.fallbackImageDpi << '\n';

    out << "[text]\n";
    out << "encoding=" << d.text.encoding << '\n';
    out << "wrapWidth=" << d.text.wrapWidth << '\n';

    out << "[app]\n";
    out << "lastOutputDir=" << settings.lastOutputDir << '\n';
    writeBool(out, "openOutputFolderAfterConvert", settings.openOutputFolderAfterConvert);

    out.flush();
    if (!out) {
        error = "saveSettings: failed while writing file: " + iniPath;
        return false;
    }
    error.clear();
    return true;
}

bool loadSettings(AppSettings& inout, const std::string& iniPath)
{
    std::ifstream in(iniPath);
    if (!in) {
        return false; // absent file: defaults retained, inout untouched
    }

    std::string section;
    std::string line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.empty()) {
            continue;
        }
        if (t.front() == '#' || t.front() == ';') {
            continue; // comment
        }
        if (t.front() == '[') {
            std::size_t close = t.find(']');
            if (close != std::string::npos) {
                section = toLowerAscii(trim(t.substr(1, close - 1)));
            }
            continue;
        }
        std::size_t eq = t.find('=');
        if (eq == std::string::npos) {
            continue; // not a key=value line; ignore
        }
        std::string key = toLowerAscii(trim(t.substr(0, eq)));
        std::string value = trim(t.substr(eq + 1));
        applyKey(inout, section, key, value);
    }
    return true;
}

} // namespace fc
