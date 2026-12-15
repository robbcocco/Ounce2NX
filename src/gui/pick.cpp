#include "pick.hpp"

#include <borealis.hpp>

#include "desk.hpp"
#include "paths.hpp"

#include <atomic>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#else
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
extern char** environ;
#endif

#include <portable-file-dialogs.h>

namespace o2n::gui
{
namespace
{
std::atomic<bool> g_open{false};

void runPicker(const std::string& title, const std::string& start,
               std::function<std::string()> ask, std::function<void(const std::string&)> done)
{
    // Without a system file dialog (no zenity, kdialog, ...): the path is
    // typed instead, and made usable the way the engine does (typedPath:
    // quotes, ~, a Windows path in WSL).
    if (!pickersAvailable()) {
        desk::ask(title, "", start, "Choose",
                  [done](const std::string& text) { done(typedPath(text)); });
        return;
    }
    // One picker at a time: a second click while one is open does nothing.
    if (g_open.exchange(true)) {
        return;
    }
    std::thread([ask, done] {
        std::string path = ask();
        g_open = false;
        brls::sync([done, path] { done(path); });
    }).detach();
}
}

bool pickersAvailable()
{
    static const bool there = pfd::settings::available();
    return there;
}

void pickFolder(const std::string& title, const std::string& start,
                std::function<void(const std::string&)> done)
{
    runPicker(title, start, [title, start] { return pfd::select_folder(title, start).result(); },
              done);
}

void pickFile(const std::string& title, const std::string& start,
              const std::vector<std::string>& filters,
              std::function<void(const std::string&)> done)
{
    runPicker(
        title, start,
        [title, start, filters] {
            std::vector<std::string> f = filters;
            f.push_back("All files");
            f.push_back("*");
            auto r = pfd::open_file(title, start, f, pfd::opt::none).result();
            return r.empty() ? std::string() : r[0];
        },
        done);
}

void pickSaveFile(const std::string& title, const std::string& start,
                  std::function<void(const std::string&)> done)
{
    runPicker(title, start, [title, start] { return pfd::save_file(title, start).result(); }, done);
}

void openFolder(const std::string& path)
{
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), n);
    ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
#ifdef __APPLE__
    const char* opener = "open";
#else
    const char* opener = "xdg-open";
#endif
    // Its output goes nowhere: the file manager it starts may keep running.
    std::string p = path;
    std::thread([opener, p] {
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
        std::string a0 = opener, a1 = p;
        char* argv[] = {a0.data(), a1.data(), nullptr};
        pid_t pid;
        if (posix_spawnp(&pid, opener, &fa, nullptr, argv, environ) == 0) {
            waitpid(pid, nullptr, 0);
        }
        posix_spawn_file_actions_destroy(&fa);
    }).detach();
#endif
}
}
