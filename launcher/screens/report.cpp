// [vcs][sa] Interactive problem report helper for VCSLauncher (Master Plan Task 6.3).
// Collects scrubbed task logs + clipboard summary using tasklog::scrub and launcher::copyText.
#include "core/i18n.h"
#include "model/system.h"
#include "model/tasklog.h"

#include <filesystem>
#include <sstream>
#include <string>

namespace screens::report
{
    std::string buildClipboardSummary(const std::filesystem::path &logsDir, const std::string &appVersion)
    {
        std::ostringstream oss;
        oss << "GTA: Vice City Stories Launcher " << appVersion << "\n"
            << "Language: " << i18n::current() << " (OS: " << launcher::systemLanguage() << ")\n";
        const auto entries = launcher::tasklog::list(logsDir);
        if (entries.empty())
        {
            oss << "Recent tasks: none\n";
        }
        else
        {
            const auto &latest = entries.front();
            oss << "Latest task: " << latest.name << " (" << latest.result << ")\n"
                << "--- tail ---\n"
                << launcher::tasklog::tail(latest.path, launcher::tasklog::kCopyLines) << "\n";
        }
        return launcher::tasklog::scrub(oss.str());
    }

    bool copyLatestLogToClipboard(const std::filesystem::path &logsDir, const std::string &appVersion)
    {
        return launcher::copyText(buildClipboardSummary(logsDir, appVersion));
    }
} // namespace screens::report
