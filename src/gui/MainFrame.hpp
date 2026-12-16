#pragma once

#include "core/ConverterRegistry.hpp"
#include "core/Formats.hpp"
#include "core/Job.hpp"
#include "core/JobQueue.hpp"
#include "core/Settings.hpp"

#include <wx/frame.h>

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class wxButton;
class wxCheckBox;
class wxChoice;
class wxCommandEvent;
class wxDirPickerCtrl;
class wxGauge;
class wxListCtrl;
class wxTextCtrl;
class SettingsPanel;

class MainFrame : public wxFrame
{
public:
    MainFrame(const fc::AppSettings& initial, std::string settingsPath);
    ~MainFrame() override;

    // Public so the file drop target (defined in MainFrame.cpp) can call it.
    void AddPaths(const std::vector<std::string>& paths);

private:
    struct FileEntry {
        std::string inputPath;
        fc::Format inputFormat = fc::Format::Unknown;
        std::string jobId;
        fc::JobStatus lastStatus = fc::JobStatus::Queued;
        bool hasJob = false;
        // Phase 3E4: output format/path actually used when the entry
        // was enqueued, so a password retry re-queues identically
        // even if the output choice has since changed.
        fc::Format outputFormat = fc::Format::Unknown;
        std::string outputPath;
        // Phase 3E4: one-shot password prompt guard per Convert
        // batch (reset in AddPaths and on each OnConvert enqueue).
        bool passwordRetried = false;
    };

    void AddFolderRecursive(const std::string& startDir);
    void RemoveSelected();
    void ClearAll();
    void OnConvert(wxCommandEvent& event);
    void OnCancel(wxCommandEvent& event);
    void OnOpenFolder(wxCommandEvent& event);
    void OnJobUpdate(const fc::ConversionJob& job);
    void Log(const wxString& message);
    void SaveSettings();
    void UpdateOverall();
    void UpdateConvertButton();
    void RebuildRowMap();
    std::string StatusText(fc::JobStatus status) const;
    static std::string FormatSize(std::uintmax_t bytes);
    static std::string WxToStdString(const wxString& value);

    fc::AppSettings m_settings;
    std::string m_settingsPath;
    fc::ConverterRegistry m_registry; // populated by fc::registerAllConverters() in the ctor (Phase 2C2)
    std::vector<fc::Format> m_outputFormats; // parallel to m_outputChoice items
    std::unique_ptr<fc::JobQueue> m_queue;

    std::vector<FileEntry> m_entries;
    std::unordered_map<std::string, int> m_rowByJobId;

    wxListCtrl* m_list = nullptr;
    wxChoice* m_outputChoice = nullptr;
    wxDirPickerCtrl* m_destDir = nullptr;
    wxCheckBox* m_openAfter = nullptr;
    wxButton* m_convertBtn = nullptr;
    wxButton* m_cancelBtn = nullptr;
    wxGauge* m_overall = nullptr;
    wxTextCtrl* m_log = nullptr;
    SettingsPanel* m_panel = nullptr;

    int m_batchTotal = 0;
    bool m_shuttingDown = false;
    bool m_anySucceededThisBatch = false;
    std::string m_lastDestDir;
};
