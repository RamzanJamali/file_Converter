#include "app/App.hpp"

#include "gui/MainFrame.hpp"

#include <wx/filename.h>
#include <wx/stdpaths.h>

bool FileConverterApp::OnInit()
{
    const wxString exePath = wxStandardPaths::Get().GetExecutablePath();
    const wxFileName exeFile(exePath);
    const wxString exeDir = exeFile.GetPath();

    std::string dir;
    if (!exeDir.empty()) {
        dir = std::string(exeDir.ToUTF8().data());
    }
    m_settingsPath = dir.empty() ? std::string("FileConverter.ini")
                                  : dir + "/FileConverter.ini";

    fc::loadSettings(m_settings, m_settingsPath);

    auto* frame = new MainFrame(m_settings, m_settingsPath);
    frame->Show(true);
    SetTopWindow(frame);
    return true;
}
