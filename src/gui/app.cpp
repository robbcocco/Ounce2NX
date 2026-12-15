// The window: a sidebar with the pages (Games, Setup, Console, Activity,
// Settings) and the page shown beside it. The sidebar stays; a page exists
// only while it is shown and draws from the tasks.
#include "desk.hpp"
#include "engine.hpp"
#include "screens.hpp"
#include "tasks.hpp"

namespace o2n::gui
{
namespace
{
using namespace o2n::desk;

class NavItem : public Pressable
{
  public:
    NavItem(uint32_t glyph, const std::string& label, std::function<void()> f)
        : Pressable(std::move(f))
    {
        setAxis(brls::Axis::ROW);
        setAlignItems(brls::AlignItems::CENTER);
        setHeight(CONTROL_HEIGHT);
        setPadding(0, 10, 0, 10);
        icon = new Icon(glyph, 18, color::text3());
        addView(icon);
        name = text(label, size::body, color::text2());
        name->setMarginLeft(gap::m);
        addView(name);
    }

    void setCurrent(bool on)
    {
        current = on;
        icon->setIcon(iconGlyph(), on ? color::accent() : color::text3());
        name->setTextColor(on ? color::text() : color::text2());
        name->setFace(on ? Face::SemiBold : Face::Regular);
    }

    void setBadge(bool on, NVGcolor c)
    {
        badge      = on;
        badgeColor = c;
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override
    {
        if (current || hovered(this)) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, x, y, width, height, CONTROL_RADIUS);
            nvgFillColor(vg, current ? color::field() : color::hover());
            nvgFill(vg);
        }
        Box::draw(vg, x, y, width, height, style, ctx);
        if (badge) {
            nvgBeginPath(vg);
            nvgCircle(vg, x + width - 16, y + height / 2, 4);
            nvgFillColor(vg, badgeColor);
            nvgFill(vg);
        }
        if (isFocused() && focusVisible()) {
            drawFocusRing(vg, x + 1, y + 1, width - 2, height - 2, CONTROL_RADIUS);
        }
    }

    uint32_t glyph = 0;

  private:
    uint32_t iconGlyph() const { return glyph; }
    Icon* icon;
    Text* name;
    bool current = false;
    bool badge   = false;
    NVGcolor badgeColor{};
};

class Shell : public brls::Box
{
  public:
    Shell()
        : Box(brls::Axis::ROW)
        , listener([this](const std::string& key) {
            if (key.empty() || key == "doctor" || key == "games") {
                fillSide();
            }
        })
    {
        setBackgroundColor(color::window());
        auto side = vbox();
        // A button's width beside its padding.
        side->setWidth(BUTTON_WIDTH + 2 * gap::m);
        side->setShrink(0);
        side->setBackgroundColor(nvgRGB(23, 29, 32));
        side->setPadding(gap::l, gap::m, gap::l, gap::m);

        auto brand = hbox();
        brand->setPadding(gap::xs, gap::s, gap::l, gap::s);
        auto logo = new brls::Image();
        logo->setImageFromRes("img/o2n_icon.png");
        logo->setWidth(28);
        logo->setHeight(28);
        logo->setCornerRadius(6);
        brand->addView(logo);
        auto name = text("Ounce2NX", 15, color::text(), Face::SemiBold);
        name->setMarginLeft(gap::m - 2);
        brand->addView(name);
        side->addView(brand);

        struct Item
        {
            uint32_t glyph;
            const char* label;
        };
        const Item items[] = {
            { glyph::GAMES, "Games" },
            { glyph::SETUP, "Setup" },
            { glyph::CONSOLE, "Console" },
            { glyph::ACTIVITY, "Activity" },
            { glyph::SETTINGS, "Settings" },
        };
        for (int i = 0; i < (int)(sizeof(items) / sizeof(items[0])); i++) {
            auto n   = new NavItem(items[i].glyph, items[i].label, [i] { goTo((Screen)i); });
            n->glyph = items[i].glyph;
            n->setCurrent(false);
            n->setMarginTop(2);
            side->addView(n);
            nav.push_back(n);
        }
        side->addView(spacer());
        repoPath = new PathText("", size::caption, color::text3());
        repoPath->setGrow(0);
        repoPath->setMarginLeft(gap::s);
        side->addView(repoPath);
        repoNote = text("", size::caption, color::text3());
        repoNote->setMarginLeft(gap::s);
        repoNote->setMarginTop(2);
        side->addView(repoNote);
        addView(side);

        auto edge = new brls::Box();
        edge->setWidth(1);
        edge->setBackgroundColor(color::line());
        addView(edge);

        content = vbox();
        content->setGrow(1);
        content->setShrink(1);
        content->setMinWidth(0);
        addView(content);
        fillSide();
    }

    void open(Screen s)
    {
        int i = (int)s;
        if (i == current) {
            // Games again while a game is open: its list.
            if (s == Screen::Games) {
                gamesShowList();
            }
            return;
        }
        current = i;
        setParkingFocus(nav[i]);
        clear(content, nav[i]);
        for (int k = 0; k < (int)nav.size(); k++) {
            nav[k]->setCurrent(k == i);
        }
        brls::View* page = nullptr;
        switch (s) {
        case Screen::Games:
            page = makeGamesTab();
            break;
        case Screen::Setup:
            page = makeSetupTab();
            break;
        case Screen::Console:
            page = makeConsoleTab();
            break;
        case Screen::Activity:
            page = makeLogTab();
            break;
        case Screen::Settings:
            page = makeSettingsTab();
            break;
        }
        page->setGrow(1);
        content->addView(page);
    }

    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override
    {
        beginFrame(this);
        Box::draw(vg, x, y, width, height, style, ctx);
        drawOverlay(vg, this);
    }

  private:
    TaskListener listener;
    std::vector<NavItem*> nav;
    brls::Box* content;
    PathText* repoPath;
    Text* repoNote;
    int current = -1;

    void fillSide()
    {
        const std::string& repo = settings().repo;
        repoPath->setPath(repo);
        const json::Value& h = hello();
        if (repo.empty()) {
            repoNote->setText("No checkout chosen");
        } else if (!h["commit"].str().empty()) {
            repoNote->setText("Commit " + h["commit"].str().substr(0, 12));
        } else {
            repoNote->setText("");
        }
        // Setup gets a dot while something is missing.
        const Task& d = task("doctor");
        bool missing = d.ran && !d.ok;
        const json::Value& checks = d.result["checks"];
        for (size_t i = 0; i < checks.size(); i++) {
            missing = missing || checks[i]["status"].str() == "missing";
        }
        nav[(int)Screen::Setup]->setBadge(missing, color::warn());
    }
};

Shell* g_shell = nullptr;

void switchRepo(const std::string& path)
{
    std::string old = settings().repo;
    settings().repo = path;
    saveSettings();
    resetTasks();
    forgetHello();
    gamesForget();
    refreshDoctor();
    // The games' paths (local.ini) come along from the checkout before.
    if (!old.empty() && old != path && !enginePath(old).empty()) {
        startTask("adopt-local", { "adopt-local", old }, [](const Task&) { refreshGames(); });
    } else {
        refreshGames();
    }
}
} // namespace

brls::Activity* mainActivity()
{
    g_shell = new Shell();
    // The version this app carries goes in by itself when no checkout works
    // yet, or when the one in use came with an older copy of the app.
    std::string cur = settings().repo;
    std::string commit;
    bool olderApp = !cur.empty() && !checkoutSource(cur, &commit).empty() &&
                    checkoutOrigin(cur) == "app" && commit != payloadCommit();
    if (!payloadCommit().empty() && (enginePath(cur).empty() || olderApp)) {
        g_shell->open(Screen::Setup);
        useBundled();
    } else {
        g_shell->open(Screen::Games);
    }
    return new brls::Activity(g_shell);
}

bool usingBundled()
{
    std::string mine = payloadCheckout();
    return !mine.empty() && settings().repo == mine;
}

void useBundled()
{
    if (payloadDir().empty()) {
        return;
    }
    startFetchTask("bundled", { "bundled", payloadDir(), dataDir() }, [](const Task& t) {
        if (!t.ok) {
            return;
        }
        // resetTasks (in useRepo) frees `t`: copy first.
        std::string dir = t.result["dir"].str();
        std::string py  = t.result["python"].str();
        if (!py.empty()) {
            settings().python = py;
        }
        saveSettings();
        trustCheckout(dir);
        // Put back where the app's checkout was (its folder had gone): the
        // same path, so useRepo would change nothing; read it all again.
        std::string bare = dir, cur = settings().repo;
        while (bare.size() > 1 && (bare.back() == '/' || bare.back() == '\\')) {
            bare.pop_back();
        }
        while (cur.size() > 1 && (cur.back() == '/' || cur.back() == '\\')) {
            cur.pop_back();
        }
        if (bare == cur) {
            switchRepo(dir);
            return;
        }
        std::string why;
        useRepo(dir, why);
    });
}

void goTo(Screen s)
{
    if (g_shell) {
        g_shell->open(s);
    }
}

void askTrust(const std::string& path, std::function<void()> then)
{
    std::string from = checkoutSource(path);
    desk::confirm("Use this download?",
                  from + "\n\nIts scripts run on this computer, with your keyset's path and "
                         "your console's login. Use it only if you trust where it came from.",
                  "Use it",
                  [path, then] {
                      trustCheckout(path);
                      if (then) {
                          then();
                      }
                  },
                  false, false);
}

std::string joinAnd(const std::vector<std::string>& items)
{
    std::string s;
    for (size_t i = 0; i < items.size(); i++) {
        // Names start a sentence on their own ("Fetching the logs"): inside
        // one they start small, unless they start with a short form (NUP).
        std::string item = items[i];
        if (i > 0 && item.size() > 1 && item[0] >= 'A' && item[0] <= 'Z' &&
            !(item[1] >= 'A' && item[1] <= 'Z')) {
            item[0] = (char)(item[0] - 'A' + 'a');
        }
        s += (i == 0 ? "" : i + 1 == items.size() ? " and " : ", ") + item;
    }
    return s;
}

bool useRepo(const std::string& path, std::string& why, std::function<void()> after)
{
    if (enginePath(path).empty()) {
        why = path + " is not an Ounce2NX checkout (it has no tools/engine/o2n_engine.py).";
        return false;
    }
    // The checkout in use already: nothing to switch, nothing to stop.
    auto bare = [](std::string p) {
        while (p.size() > 1 && (p.back() == '/' || p.back() == '\\')) {
            p.pop_back();
        }
        return p;
    };
    if (bare(path) == bare(settings().repo) && checkoutTrusted(settings().repo)) {
        if (after) {
            after();
        }
        return true;
    }
    auto go = [path, after] {
        auto use = [path, after] {
            switchRepo(path);
            if (after) {
                after();
            }
        };
        if (!checkoutTrusted(path)) {
            askTrust(path, use);
        } else {
            use();
        }
    };
    // Switching stops what runs for the checkout now: ask first.
    std::vector<std::string> work = runningWork();
    if (!work.empty()) {
        desk::confirm("Switch the checkout?",
                      joinAnd(work) + " would stop.",
                      "Stop and switch", go, true);
        return true;
    }
    go();
    return true;
}
} // namespace o2n::gui
