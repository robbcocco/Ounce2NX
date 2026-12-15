// The desktop app's tabs and the activity that holds them.
#pragma once

#include <borealis.hpp>

#include <functional>
#include <string>
#include <vector>

namespace o2n::gui
{
brls::View* makeSetupTab();
brls::View* makeGamesTab();
brls::View* makeConsoleTab();
brls::View* makeLogTab();
brls::View* makeSettingsTab();

// The app's one screen: the sidebar and the page beside it.
brls::Activity* mainActivity();

enum class Screen
{
    Games,
    Setup,
    Console,
    Activity,
    Settings,
};
// Shows another page.
void goTo(Screen s);
// The Games page goes back to its list (Escape, or Games in the sidebar
// while a game is open).
void gamesShowList();
// The Settings page changed which games the list shows (experimental).
void gamesChanged();
// Another checkout: the Games page opens on its list, not the game of the
// checkout before.
void gamesForget();
// "A, B and C" from a list.
std::string joinAnd(const std::vector<std::string>& items);

// Uses another checkout: saves it and starts over with its games.
// false (and why) if `path` is not an Ounce2NX checkout.
// `after` runs once the checkout is in use (not when a question is
// answered no).
bool useRepo(const std::string& path, std::string& why, std::function<void()> after = nullptr);
// Asks whether a downloaded checkout's code may run; `then` after yes.
void askTrust(const std::string& path, std::function<void()> then);
// Installs the version this app carries (payloadDir()) and uses it: its
// Python, its checkout and that commit's tools. It is the app's own code,
// so nothing is asked.
void useBundled();
// The checkout in use is the version this app carries.
bool usingBundled();
}
