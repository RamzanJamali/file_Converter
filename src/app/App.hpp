#pragma once

#include "core/Settings.hpp"

#include <wx/app.h>

#include <string>

class FileConverterApp : public wxApp
{
public:
    bool OnInit() override;

private:
    fc::AppSettings m_settings;
    std::string m_settingsPath;
};
