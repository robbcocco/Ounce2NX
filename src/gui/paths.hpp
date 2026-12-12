// Paths as people type or paste them, made usable: the same rules as the
// engine's (scripts/o2n_profile.py user_path). Nothing of borealis here:
// make check-gui builds it alone.
#pragma once

#include <string>

namespace o2n::gui
{
// Spaces and one pair of quotes around the path dropped (Windows' "Copy as
// path" adds them), ~ expanded with home, and with wsl a Windows path
// turned into its Linux one (C:\Games\prod.keys -> /mnt/c/Games/
// prod.keys, \\wsl.localhost\Ubuntu\srv\dumps -> /srv/dumps). "" stays "".
std::string typedPath(const std::string& text, const std::string& home, bool wsl);

// typedPath with this system's home folder and whether it runs in WSL.
std::string typedPath(const std::string& text);

// Whether this runs in WSL (Linux on Windows).
bool inWsl();
}
