#include "paths.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iterator>

namespace o2n::gui
{
namespace
{
bool slash(char c)
{
    return c == '/' || c == '\\';
}

// rest with every \ made / and no slash at either end.
std::string unixRest(std::string rest)
{
    std::replace(rest.begin(), rest.end(), '\\', '/');
    size_t a = rest.find_first_not_of('/');
    if (a == std::string::npos) {
        return "";
    }
    size_t b = rest.find_last_not_of('/');
    return rest.substr(a, b - a + 1);
}

bool startsNoCase(const std::string& s, size_t at, const std::string& word)
{
    if (s.size() < at + word.size()) {
        return false;
    }
    for (size_t i = 0; i < word.size(); i++) {
        if (std::tolower((unsigned char)s[at + i]) != word[i]) {
            return false;
        }
    }
    return true;
}
}

std::string typedPath(const std::string& text, const std::string& home, bool wsl)
{
    const char* space = " \t\r\n";
    size_t a = text.find_first_not_of(space);
    if (a == std::string::npos) {
        return "";
    }
    std::string p = text.substr(a, text.find_last_not_of(space) - a + 1);
    if (p.size() >= 2 && p.front() == p.back() && (p.front() == '"' || p.front() == '\'')) {
        p = p.substr(1, p.size() - 2);
        a = p.find_first_not_of(space);
        if (a == std::string::npos) {
            return "";
        }
        p = p.substr(a, p.find_last_not_of(space) - a + 1);
    }
    if (wsl) {
        // C:, C:\... or C:/...
        if (p.size() >= 2 && std::isalpha((unsigned char)p[0]) && p[1] == ':' &&
            (p.size() == 2 || slash(p[2]))) {
            std::string drive(1, (char)std::tolower((unsigned char)p[0]));
            std::string rest = unixRest(p.substr(2));
            return "/mnt/" + drive + (rest.empty() ? "" : "/" + rest);
        }
        // \\wsl.localhost\<distro>\... or \\wsl$\<distro>\...
        if (p.size() > 2 && slash(p[0]) && slash(p[1])) {
            size_t n = startsNoCase(p, 2, "wsl.localhost") ? 13 : startsNoCase(p, 2, "wsl$") ? 4 : 0;
            if (n && p.size() > 2 + n && slash(p[2 + n])) {
                size_t end = p.find_first_of("/\\", 3 + n);
                std::string rest = end == std::string::npos ? "" : unixRest(p.substr(end));
                return "/" + rest;
            }
        }
    }
    if (!home.empty() && p[0] == '~' && (p.size() == 1 || slash(p[1]))) {
        std::string h = home;
        while (h.size() > 1 && slash(h.back())) {
            h.pop_back();
        }
        return h + p.substr(1);
    }
    return p;
}

bool inWsl()
{
#ifdef _WIN32
    return false;
#else
    static const bool there = [] {
        const char* d = std::getenv("WSL_DISTRO_NAME");
        if (d && *d) {
            return true;
        }
        std::ifstream f("/proc/sys/kernel/osrelease");
        std::string r((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        std::transform(r.begin(), r.end(), r.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        return r.find("microsoft") != std::string::npos;
    }();
    return there;
#endif
}

std::string typedPath(const std::string& text)
{
#ifdef _WIN32
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    return typedPath(text, home ? home : "", inWsl());
}
}
