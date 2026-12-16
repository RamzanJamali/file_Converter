#include "gui/MainFrame.hpp"

#include "core/ConvertService.hpp"
#include "core/RegisterConverters.hpp"
#include "gui/SettingsPanel.hpp"

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/dirdlg.h>
#include <wx/dnd.h>
#include <wx/filedlg.h>
#include <wx/filepicker.h>
#include <wx/gauge.h>
#include <wx/listctrl.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/stdpaths.h>
#include <wx/textctrl.h>
#include <wx/textdlg.h> // wxPasswordEntryDialog (wx/generic/textdlgg.h); no <wx/passwordentrydialog.h> in wx 3.3.3
#include <wx/utils.h>
#include <wx/version.h>
#include <wx/wx.h>

#ifdef FC_HAVE_HARFBUZZ
#include <hb.h>
#endif
#ifdef FC_HAVE_FRIBIDI
#include <fribidi.h>
#endif
#ifdef FC_HAVE_TIFF
#include <tiffio.h>
#endif
#ifdef FC_HAVE_TESSERACT
#include <tesseract/baseapi.h>
#include <leptonica/allheaders.h>
#endif


#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <set>
#include <utility>

namespace {

namespace fs = std::filesystem;

std::string WxToStd(const wxString& value)
{
    return std::string(value.ToUTF8().data());
}

wxString StdToWx(const std::string& value)
{
    return wxString::FromUTF8(value.c_str());
}

std::string ToLowerAscii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

bool IsTerminalStatus(fc::JobStatus status)
{
    return status == fc::JobStatus::Succeeded || status == fc::JobStatus::Failed ||
           status == fc::JobStatus::Cancelled;
}

const wxString kEmDash = wxString(L"\u2014");

// List column indices.
enum ListColumn {
    COL_INPUT = 0,
    COL_TYPE = 1,
    COL_SIZE = 2,
    COL_OUTPUT = 3,
    COL_STATUS = 4,
    COL_PROGRESS = 5
};

class FileDropTarget : public wxFileDropTarget
{
public:
    explicit FileDropTarget(MainFrame* frame) : m_frame(frame) {}

    bool OnDropFiles(wxCoord, wxCoord, const wxArrayString& filenames) override
    {
        std::vector<std::string> paths;
        paths.reserve(filenames.GetCount());
        for (const wxString& fileName : filenames) {
            paths.push_back(WxToStd(fileName));
        }
        if (m_frame != nullptr) {
            m_frame->AddPaths(paths);
        }
        return true;
    }

private:
    MainFrame* m_frame = nullptr;
};

} // namespace

MainFrame::MainFrame(const fc::AppSettings& initial, std::string settingsPath)
    : wxFrame(nullptr, wxID_ANY, "File Converter", wxDefaultPosition, wxSize(1180, 720)),
      m_settings(initial),
      m_settingsPath(std::move(settingsPath))
{
    SetMinSize(wxSize(900, 560));

    auto* mainSizer = new wxBoxSizer(wxVERTICAL);

    // --- Top row -------------------------------------------------------
    auto* topSizer = new wxBoxSizer(wxHORIZONTAL);
    auto* addFilesBtn = new wxButton(this, wxID_ANY, "Add Files...");
    auto* addFolderBtn = new wxButton(this, wxID_ANY, "Add Folder...");
    auto* removeBtn = new wxButton(this, wxID_ANY, "Remove");
    auto* clearBtn = new wxButton(this, wxID_ANY, "Clear");
    topSizer->Add(addFilesBtn, 0, wxALL | wxALIGN_CENTER_VERTICAL, 5);
    topSizer->Add(addFolderBtn, 0, wxALL | wxALIGN_CENTER_VERTICAL, 5);
    topSizer->Add(removeBtn, 0, wxALL | wxALIGN_CENTER_VERTICAL, 5);
    topSizer->Add(clearBtn, 0, wxALL | wxALIGN_CENTER_VERTICAL, 5);
    topSizer->AddStretchSpacer(1);
    topSizer->Add(new wxStaticText(this, wxID_ANY, "Convert to:"), 0,
                  wxALIGN_CENTER_VERTICAL | wxALL, 5);

    // Phase 2C2: real converters are registered before the output
    // choice is built, and its items come from the registry's
    // renderer formats (never a hard-coded list).
    fc::registerAllConverters(m_registry);

    m_outputChoice = new wxChoice(this, wxID_ANY);
    m_outputFormats = m_registry.rendererFormats();
    if (m_outputFormats.empty()) {
        m_outputChoice->Append("PDF (.pdf)");
        m_outputFormats = {fc::Format::Pdf};
    } else {
        for (const fc::Format fmt : m_outputFormats) {
            const std::string item = fc::displayName(fmt) + " (" + fc::extensionForFormat(fmt) + ")";
            m_outputChoice->Append(StdToWx(item));
        }
    }
    m_outputChoice->SetSelection(0);
    topSizer->Add(m_outputChoice, 0, wxALIGN_CENTER_VERTICAL | wxALL, 5);

    topSizer->Add(new wxStaticText(this, wxID_ANY, "Destination:"), 0,
                  wxALIGN_CENTER_VERTICAL | wxALL, 5);

    std::string initialDest = m_settings.lastOutputDir;
    if (initialDest.empty()) {
        initialDest = WxToStdString(wxStandardPaths::Get().GetDocumentsDir());
    }
    m_lastDestDir = initialDest;
    m_destDir = new wxDirPickerCtrl(this, wxID_ANY, StdToWx(initialDest),
                                    "Select destination folder", wxDefaultPosition,
                                    wxSize(200, -1));
    topSizer->Add(m_destDir, 1, wxALIGN_CENTER_VERTICAL | wxALL, 5);

    m_openAfter = new wxCheckBox(this, wxID_ANY, "Open output folder after convert");
    m_openAfter->SetValue(m_settings.openOutputFolderAfterConvert);
    topSizer->Add(m_openAfter, 0, wxALIGN_CENTER_VERTICAL | wxALL, 5);

    mainSizer->Add(topSizer, 0, wxEXPAND);

    // --- Middle row -----------------------------------------------------
    auto* middleSizer = new wxBoxSizer(wxHORIZONTAL);

    auto* leftSizer = new wxBoxSizer(wxVERTICAL);
    m_list = new wxListCtrl(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
                            wxLC_REPORT | wxLC_SINGLE_SEL);
    m_list->InsertColumn(COL_INPUT, "Input file", wxLIST_FORMAT_LEFT, 340);
    m_list->InsertColumn(COL_TYPE, "Type", wxLIST_FORMAT_LEFT, 90);
    m_list->InsertColumn(COL_SIZE, "Size", wxLIST_FORMAT_RIGHT, 80);
    m_list->InsertColumn(COL_OUTPUT, "Output", wxLIST_FORMAT_LEFT, 100);
    m_list->InsertColumn(COL_STATUS, "Status", wxLIST_FORMAT_LEFT, 110);
    m_list->InsertColumn(COL_PROGRESS, "Progress", wxLIST_FORMAT_RIGHT, 80);
    leftSizer->Add(m_list, 1, wxEXPAND | wxALL, 5);

    auto* buttonRow = new wxBoxSizer(wxHORIZONTAL);
    m_convertBtn = new wxButton(this, wxID_ANY, "Convert");
    m_convertBtn->SetFont(wxFontInfo(12).Bold());
    m_cancelBtn = new wxButton(this, wxID_ANY, "Cancel");
    auto* openFolderBtn = new wxButton(this, wxID_ANY, "Open Output Folder");
    buttonRow->Add(m_convertBtn, 0, wxALL, 5);
    buttonRow->Add(m_cancelBtn, 0, wxALL, 5);
    buttonRow->Add(openFolderBtn, 0, wxALL, 5);
    buttonRow->AddStretchSpacer(1);
    leftSizer->Add(buttonRow, 0, wxEXPAND);

    middleSizer->Add(leftSizer, 1, wxEXPAND);

    m_panel = new SettingsPanel(this);
    m_panel->SetMinSize(wxSize(330, -1));
    middleSizer->Add(m_panel, 0, wxEXPAND | wxALL, 5);

    mainSizer->Add(middleSizer, 1, wxEXPAND);

    // --- Bottom ---------------------------------------------------------
    m_overall = new wxGauge(this, wxID_ANY, 100, wxDefaultPosition, wxDefaultSize,
                            wxGA_HORIZONTAL);
    m_overall->SetValue(0);
    mainSizer->Add(m_overall, 0, wxEXPAND | wxALL, 5);

    m_log = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(-1, 110),
                           wxTE_MULTILINE | wxTE_READONLY | wxTE_DONTWRAP);
    mainSizer->Add(m_log, 0, wxEXPAND | wxALL, 5);

    SetSizer(mainSizer);

    // --- Settings panel initial values ---------------------------------
    m_panel->setOptions(m_settings.defaults);

    // --- Bindings --------------------------------------------------------
    addFilesBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        wxFileDialog dialog(this, "Select files to convert", wxEmptyString, wxEmptyString,
                            "All files (*.*)|*.*", wxFD_OPEN | wxFD_MULTIPLE | wxFD_FILE_MUST_EXIST);
        if (dialog.ShowModal() == wxID_OK) {
            wxArrayString paths;
            dialog.GetPaths(paths);
            std::vector<std::string> stdPaths;
            stdPaths.reserve(paths.GetCount());
            for (const wxString& path : paths) {
                stdPaths.push_back(WxToStd(path));
            }
            AddPaths(stdPaths);
        }
    }, addFilesBtn->GetId());

    addFolderBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        AddFolderRecursive(m_lastDestDir);
    }, addFolderBtn->GetId());

    removeBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { RemoveSelected(); },
                    removeBtn->GetId());
    clearBtn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { ClearAll(); }, clearBtn->GetId());

    Bind(wxEVT_BUTTON, &MainFrame::OnConvert, this, m_convertBtn->GetId());
    Bind(wxEVT_BUTTON, &MainFrame::OnCancel, this, m_cancelBtn->GetId());
    Bind(wxEVT_BUTTON, &MainFrame::OnOpenFolder, this, openFolderBtn->GetId());

    m_destDir->Bind(wxEVT_DIRPICKER_CHANGED, [this](wxFileDirPickerEvent& event) {
        m_settings.lastOutputDir = WxToStd(event.GetPath());
        m_lastDestDir = m_settings.lastOutputDir;
    }, m_destDir->GetId());

    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) {
        SaveSettings();
        Destroy();
    });

    SetDropTarget(new FileDropTarget(this));
    m_list->SetDropTarget(new FileDropTarget(this));

    // --- Job queue --------------------------------------------------------
    // m_registry was populated by fc::registerAllConverters() above
    // (Phase 2C2). convertFile still reports honest per-file Failed
    // rows for formats with no registered parser/renderer.
    m_queue = std::make_unique<fc::JobQueue>(
        [this](fc::ConversionJob& job, const fc::ConversionContext& ctx) {
            return fc::convertFile(m_registry, job, ctx);
        },
        [this](const fc::ConversionJob& job) {
            if (m_shuttingDown) {
                return;
            }
            this->CallAfter([this, job] {
                if (!m_shuttingDown) {
                    OnJobUpdate(job);
                }
            });
        });
    m_queue->start();

    UpdateConvertButton();

    // --- Initial log ------------------------------------------------------
    Log("File Converter ready.");
    Log(wxString::Format("wxWidgets %s", wxVERSION_STRING));
#ifdef FC_HAVE_HARFBUZZ
    Log(wxString::Format("HarfBuzz: %s", hb_version_string()));
#endif
#ifdef FC_HAVE_FRIBIDI
    {
        wxString fribidiVersion = fribidi_version_info ? fribidi_version_info : "(null)";
        fribidiVersion = fribidiVersion.BeforeFirst('\n');
        Log(wxString::Format("FriBidi: %s (FRIBIDI_VERSION=%s)", fribidiVersion, FRIBIDI_VERSION));
    }
#endif
#ifdef FC_HAVE_TIFF
    {
        wxString tiffVersion = TIFFGetVersion();
        tiffVersion = tiffVersion.BeforeFirst('\n');
        Log("TIFF: " + tiffVersion);
    }
#endif
#ifdef FC_HAVE_TESSERACT
    Log(wxString::Format("Tesseract: %s", tesseract::TessBaseAPI::Version()));
    {
        char* leptonicaVersion = getLeptonicaVersion();
        Log(wxString::Format("Leptonica: %s", leptonicaVersion ? leptonicaVersion : "(null)"));
    }
#endif
#ifdef FC_HAVE_PDFIUM
    // Static PDFium (pinned 149.0.7809.0 via the vcpkg overlay port);
    // no version query is made just for this label.
    Log("PDFium: static (FC_HAVE_PDFIUM)");
#endif
    Log(wxString::Format("Registered converters: %d parsers, %d renderers (PDF output).",
                         static_cast<int>(m_registry.parserFormats().size()),
                         static_cast<int>(m_registry.rendererFormats().size())));
}

MainFrame::~MainFrame()
{
    m_shuttingDown = true;
    SaveSettings();
    if (m_queue) {
        m_queue->shutdown();
        m_queue.reset();
    }
}

std::string MainFrame::WxToStdString(const wxString& value)
{
    return WxToStd(value);
}

std::string MainFrame::FormatSize(std::uintmax_t bytes)
{
    if (bytes < 1024) {
        return std::to_string(static_cast<unsigned long long>(bytes)) + " B";
    }
    const char* units[] = {"KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    int unitIndex = -1;
    while (value >= 1024.0 && unitIndex < 3) {
        value /= 1024.0;
        ++unitIndex;
    }
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.1f %s", value, units[unitIndex]);
    return std::string(buffer);
}

std::string MainFrame::StatusText(fc::JobStatus status) const
{
    switch (status) {
    case fc::JobStatus::Queued: return "Queued";
    case fc::JobStatus::Running: return "Running";
    case fc::JobStatus::Succeeded: return "Succeeded";
    case fc::JobStatus::Failed: return "Failed";
    case fc::JobStatus::Cancelled: return "Cancelled";
    }
    return "Unknown";
}

void MainFrame::Log(const wxString& message)
{
    if (m_log != nullptr) {
        m_log->AppendText(message + "\n");
    }
}

void MainFrame::RebuildRowMap()
{
    m_rowByJobId.clear();
    const int count = static_cast<int>(m_entries.size());
    for (int i = 0; i < count; ++i) {
        if (m_entries[i].hasJob && !m_entries[i].jobId.empty()) {
            m_rowByJobId[m_entries[i].jobId] = i;
        }
    }
}

void MainFrame::UpdateConvertButton()
{
    if (m_convertBtn == nullptr) {
        return;
    }
    const bool queueBusy = m_queue != nullptr && m_queue->busy();
    m_convertBtn->Enable(!m_entries.empty() && m_batchTotal == 0 && !queueBusy);
}

void MainFrame::AddPaths(const std::vector<std::string>& paths)
{
    int added = 0;
    int skipped = 0;
    int duplicates = 0;

    for (const std::string& inputPath : paths) {
        std::error_code ec;
        const fs::path path(inputPath);
        if (!fs::is_regular_file(path, ec) || ec) {
            ++skipped;
            continue;
        }

        const std::string lowerPath = ToLowerAscii(inputPath);
        bool duplicate = false;
        for (const FileEntry& entry : m_entries) {
            if (ToLowerAscii(entry.inputPath) == lowerPath) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            ++duplicates;
            continue;
        }

        FileEntry entry;
        entry.inputPath = inputPath;
        entry.inputFormat = fc::formatFromExtension(inputPath);
        entry.lastStatus = fc::JobStatus::Queued;
        entry.hasJob = false;
        entry.passwordRetried = false; // Phase 3E4: fresh entry may prompt once

        std::error_code sizeEc;
        const std::uintmax_t size = fs::file_size(path, sizeEc);
        const std::uintmax_t shownSize = sizeEc ? 0 : size;

        m_entries.push_back(entry);
        const int index = static_cast<int>(m_entries.size()) - 1;

        const long row = m_list->InsertItem(m_list->GetItemCount(), StdToWx(inputPath));
        m_list->SetItem(row, COL_TYPE, StdToWx(fc::displayName(entry.inputFormat)));
        m_list->SetItem(row, COL_SIZE, StdToWx(FormatSize(shownSize)));
        m_list->SetItem(row, COL_OUTPUT, kEmDash);
        m_list->SetItem(row, COL_STATUS, "Ready");
        m_list->SetItem(row, COL_PROGRESS, kEmDash);
        (void)index;
        ++added;
    }

    if (added > 0) {
        Log(wxString::Format("Added %d file(s).", added));
    }
    if (skipped > 0) {
        Log(wxString::Format("Skipped %d non-file path(s).", skipped));
    }
    if (duplicates > 0) {
        Log(wxString::Format("Skipped %d duplicate file(s).", duplicates));
    }
    UpdateConvertButton();
}

void MainFrame::AddFolderRecursive(const std::string& startDir)
{
    wxDirDialog dialog(this, "Select folder to add", StdToWx(startDir),
                       wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST);
    if (dialog.ShowModal() != wxID_OK) {
        return;
    }

    const std::string folder = WxToStd(dialog.GetPath());
    std::vector<std::string> found;
    std::error_code ec;
    const fs::recursive_directory_iterator end;
    for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec);
         !ec && it != end; it.increment(ec)) {
        std::error_code entryEc;
        if (it->is_regular_file(entryEc)) {
            found.push_back(it->path().string());
        }
    }
    std::sort(found.begin(), found.end());
    Log(wxString::Format("Found %d file(s) in folder.", static_cast<int>(found.size())));
    AddPaths(found);
}

void MainFrame::RemoveSelected()
{
    const bool queueBusy = m_queue != nullptr && m_queue->busy();
    if (queueBusy || m_batchTotal > 0) {
        Log("Cannot remove files while conversion is running.");
        return;
    }
    if (m_list == nullptr || m_list->GetItemCount() == 0) {
        return;
    }

    std::vector<int> selected;
    long item = m_list->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
    while (item != -1) {
        selected.push_back(static_cast<int>(item));
        item = m_list->GetNextItem(item, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED);
    }
    if (selected.empty()) {
        Log("No file selected.");
        return;
    }

    std::sort(selected.begin(), selected.end(), [](int a, int b) { return a > b; });
    for (int row : selected) {
        if (row >= 0 && row < static_cast<int>(m_entries.size())) {
            m_entries.erase(m_entries.begin() + row);
        }
        m_list->DeleteItem(row);
    }
    RebuildRowMap();
    Log(wxString::Format("Removed %d file(s).", static_cast<int>(selected.size())));
    UpdateConvertButton();
}

void MainFrame::ClearAll()
{
    const bool queueBusy = m_queue != nullptr && m_queue->busy();
    if (queueBusy || m_batchTotal > 0) {
        Log("Cannot clear files while conversion is running.");
        return;
    }
    m_entries.clear();
    m_rowByJobId.clear();
    if (m_list != nullptr) {
        m_list->DeleteAllItems();
    }
    m_batchTotal = 0;
    m_anySucceededThisBatch = false;
    if (m_overall != nullptr) {
        m_overall->SetValue(0);
    }
    Log("Cleared file list.");
    UpdateConvertButton();
}

void MainFrame::OnConvert(wxCommandEvent&)
{
    const bool queueBusy = m_queue != nullptr && m_queue->busy();
    if (queueBusy || m_batchTotal > 0) {
        Log("Conversion is already running.");
        return;
    }
    if (m_entries.empty()) {
        Log("No files to convert. Add files first.");
        return;
    }
    if (m_queue == nullptr) {
        Log("Job queue is not available.");
        return;
    }

    if (m_panel != nullptr) {
        m_panel->applyTo(m_settings.defaults);
    }
    if (m_openAfter != nullptr) {
        m_settings.openOutputFolderAfterConvert = m_openAfter->GetValue();
    }

    const int choiceIndex = m_outputChoice != nullptr ? m_outputChoice->GetSelection() : -1;
    // m_outputFormats is parallel to the m_outputChoice items (both
    // built from m_registry.rendererFormats() in the ctor).
    if (choiceIndex < 0 || choiceIndex >= static_cast<int>(m_outputFormats.size())) {
        Log("No output format selected.");
        return;
    }
    const fc::Format chosenFormat = m_outputFormats[static_cast<std::size_t>(choiceIndex)];

    std::string destDirStr;
    if (m_destDir != nullptr) {
        destDirStr = WxToStd(m_destDir->GetPath());
    }
    m_settings.lastOutputDir = destDirStr;
    m_lastDestDir = destDirStr;

    std::set<std::string> usedOutputNames;
    int queued = 0;

    const int entryCount = static_cast<int>(m_entries.size());
    for (int i = 0; i < entryCount; ++i) {
        FileEntry& entry = m_entries[i];
        const fs::path inputPath(entry.inputPath);
        std::string stem = inputPath.stem().string();
        if (stem.empty()) {
            stem = "output";
        }
        const std::string extension = fc::extensionForFormat(chosenFormat);

        std::string candidateName = stem + extension;
        int suffix = 2;
        while (usedOutputNames.count(ToLowerAscii(candidateName)) > 0) {
            candidateName = stem + "_" + std::to_string(suffix) + extension;
            ++suffix;
        }
        usedOutputNames.insert(ToLowerAscii(candidateName));

        fs::path outputPath;
        if (destDirStr.empty()) {
            outputPath = inputPath.parent_path() / candidateName;
        } else {
            outputPath = fs::path(destDirStr) / candidateName;
        }

        fc::ConversionJob job;
        job.inputPath = entry.inputPath;
        job.outputPath = outputPath.string();
        job.inputFormat = entry.inputFormat;
        job.outputFormat = chosenFormat;
        job.options = m_settings.defaults;

        const std::string jobId = m_queue->enqueue(job);
        if (jobId.empty()) {
            Log(wxString::Format("Could not queue %s (job queue is stopped).",
                                 StdToWx(inputPath.filename().string())));
            continue;
        }

        entry.jobId = jobId;
        entry.hasJob = true;
        entry.lastStatus = fc::JobStatus::Queued;
        entry.outputFormat = chosenFormat; // Phase 3E4: stored for password retry
        entry.outputPath = outputPath.string();
        entry.passwordRetried = false; // Phase 3E4: fresh batch may prompt once per file
        m_rowByJobId[jobId] = i;

        if (m_list != nullptr && i < m_list->GetItemCount()) {
            m_list->SetItem(i, COL_OUTPUT, StdToWx(candidateName));
            m_list->SetItem(i, COL_STATUS, "Queued");
            m_list->SetItem(i, COL_PROGRESS, "0%");
        }
        ++queued;
    }

    m_batchTotal = queued;
    m_anySucceededThisBatch = false;
    if (m_overall != nullptr) {
        m_overall->SetValue(0);
    }
    if (m_convertBtn != nullptr) {
        m_convertBtn->Enable(false);
    }

    if (queued > 0) {
        Log(wxString::Format("Queued %d file(s) -> %s", queued,
                             StdToWx(fc::displayName(chosenFormat))));
    } else {
        Log("No files were queued.");
        UpdateConvertButton();
    }
}

void MainFrame::OnCancel(wxCommandEvent&)
{
    if (m_queue != nullptr) {
        m_queue->cancelAll();
    }
    Log("Cancellation requested.");
}

void MainFrame::OnOpenFolder(wxCommandEvent&)
{
    std::string dir;
    if (m_destDir != nullptr && !m_destDir->GetPath().empty()) {
        dir = WxToStd(m_destDir->GetPath());
    } else if (!m_settings.lastOutputDir.empty()) {
        dir = m_settings.lastOutputDir;
    } else {
        dir = m_lastDestDir;
    }

    if (dir.empty()) {
        Log("No output folder selected.");
        return;
    }

    const wxString dirWx = StdToWx(dir);
    if (wxLaunchDefaultApplication(dirWx)) {
        Log("Opened output folder: " + dirWx);
    } else {
        Log("Could not open output folder: " + dirWx);
    }
}

void MainFrame::OnJobUpdate(const fc::ConversionJob& job)
{
    const auto it = m_rowByJobId.find(job.id);
    if (it == m_rowByJobId.end()) {
        return;
    }
    const int row = it->second;
    if (row < 0 || row >= static_cast<int>(m_entries.size())) {
        return;
    }
    if (m_list == nullptr || row >= m_list->GetItemCount()) {
        return;
    }

    FileEntry& entry = m_entries[static_cast<std::size_t>(row)];

    const wxString statusText = StdToWx(StatusText(job.status));
    if (m_list->GetItemText(row, COL_STATUS) != statusText) {
        m_list->SetItem(row, COL_STATUS, statusText);
    }

    const bool terminal = IsTerminalStatus(job.status);
    const bool wasTerminal = IsTerminalStatus(entry.lastStatus);
    if (terminal && !wasTerminal) {
        const std::string baseName = fs::path(entry.inputPath).filename().string();
        const std::string detail = job.status == fc::JobStatus::Succeeded
                                       ? job.outputPath
                                       : (!job.errorMessage.empty() ? job.errorMessage : job.outputPath);
        Log(wxString::Format("[%s] %s: %s", StdToWx(baseName), statusText, StdToWx(detail)));
        if (job.status == fc::JobStatus::Succeeded) {
            m_anySucceededThisBatch = true;
        }
    }

    entry.lastStatus = job.status;

    int percent = static_cast<int>(job.progress * 100.0);
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    const wxString progressText = wxString::Format("%d%%", percent);
    if (m_list->GetItemText(row, COL_PROGRESS) != progressText) {
        m_list->SetItem(row, COL_PROGRESS, progressText);
    }

    // Phase 3E4: password-protected PDF -- the failure has just been
    // logged above; prompt ONCE per file per Convert batch and, on a
    // non-empty password, re-queue the same conversion with it. The
    // password lives only in the retry ConversionJob (runtime-only,
    // never persisted to settings). Runs before UpdateOverall() so
    // the entry goes back to Queued and is not counted terminal,
    // and so the batch cannot complete underneath the retry.
    if (terminal && !wasTerminal && job.status == fc::JobStatus::Failed &&
        job.errorMessage.find("password-protected") != std::string::npos &&
        !entry.passwordRetried && !m_shuttingDown && m_queue != nullptr) {
        entry.passwordRetried = true; // one-shot, even if the user cancels
        const std::string fileName = fs::path(entry.inputPath).filename().string();
        wxPasswordEntryDialog dlg(
            this, wxString::Format("Enter the password for %s", StdToWx(fileName)),
            "Password required");
        if (dlg.ShowModal() == wxID_OK) {
            const std::string pwd = WxToStd(dlg.GetValue());
            if (!pwd.empty()) {
                if (m_panel != nullptr) {
                    m_panel->applyTo(m_settings.defaults);
                }
                fc::Format retryFormat = entry.outputFormat;
                if (retryFormat == fc::Format::Unknown && m_outputChoice != nullptr) {
                    const int sel = m_outputChoice->GetSelection();
                    if (sel >= 0 && sel < static_cast<int>(m_outputFormats.size())) {
                        retryFormat = m_outputFormats[static_cast<std::size_t>(sel)];
                    }
                }
                fc::ConversionJob retryJob;
                retryJob.inputPath = entry.inputPath;
                retryJob.outputPath = entry.outputPath; // stored at enqueue time
                retryJob.inputFormat = entry.inputFormat;
                retryJob.outputFormat = retryFormat;
                retryJob.options = m_settings.defaults;
                retryJob.password = pwd;
                const std::string newId = m_queue->enqueue(retryJob);
                if (!newId.empty()) {
                    entry.jobId = newId;
                    entry.hasJob = true;
                    entry.lastStatus = fc::JobStatus::Queued;
                    m_rowByJobId[newId] = row;
                    m_list->SetItem(row, COL_STATUS, "Queued");
                    m_list->SetItem(row, COL_PROGRESS, "0%");
                    // Batch accounting: with this entry back to
                    // Queued it no longer counts terminal, so
                    // recompute the denominator as the number of
                    // entries carrying a job (in the normal flow
                    // every entry is enqueued by OnConvert, so this
                    // equals the original batch size).
                    int withJobs = 0;
                    for (const FileEntry& e : m_entries) {
                        if (e.hasJob) ++withJobs;
                    }
                    m_batchTotal = withJobs;
                    if (m_convertBtn != nullptr) {
                        m_convertBtn->Enable(false); // busy again until terminal
                    }
                    Log(wxString::Format("Re-queued %s with password entered.",
                                         StdToWx(fileName)));
                } else {
                    Log(wxString::Format("Could not re-queue %s (job queue is stopped).",
                                         StdToWx(fileName)));
                }
            }
        }
    }

    UpdateOverall();
}

void MainFrame::UpdateOverall()
{
    if (m_overall == nullptr) {
        return;
    }

    int terminalCount = 0;
    for (const FileEntry& entry : m_entries) {
        if (entry.hasJob && IsTerminalStatus(entry.lastStatus)) {
            ++terminalCount;
        }
    }

    int percent = 0;
    if (m_batchTotal > 0) {
        percent = terminalCount * 100 / m_batchTotal;
    }
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    m_overall->SetValue(percent);

    if (m_batchTotal > 0 && terminalCount >= m_batchTotal) {
        const bool shouldOpenFolder = m_settings.openOutputFolderAfterConvert &&
                                      m_anySucceededThisBatch;
        m_batchTotal = 0;
        m_anySucceededThisBatch = false;
        UpdateConvertButton();
        if (shouldOpenFolder) {
            wxCommandEvent event;
            OnOpenFolder(event);
        }
    }
}

void MainFrame::SaveSettings()
{
    if (m_panel != nullptr) {
        m_panel->applyTo(m_settings.defaults);
    }
    if (m_destDir != nullptr && !m_destDir->GetPath().empty()) {
        m_settings.lastOutputDir = WxToStd(m_destDir->GetPath());
        m_lastDestDir = m_settings.lastOutputDir;
    }
    if (m_openAfter != nullptr) {
        m_settings.openOutputFolderAfterConvert = m_openAfter->GetValue();
    }
    if (m_settingsPath.empty()) {
        return;
    }

    std::string error;
    if (!fc::saveSettings(m_settings, m_settingsPath, error) && m_log != nullptr) {
        Log("Could not save settings: " + StdToWx(error));
    }
}
