// Games: the game profiles of the checkout, and for one game the steps from
// its dump to a title on the console. Every step stays open; the one to do
// now has the page's one primary button.
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <thread>
#include <vector>

#include <yoga/Yoga.h>

#include "desk.hpp"
#include "engine.hpp"
#include "icon.hpp"
#include "pick.hpp"
#include "screens.hpp"
#include "widgets.hpp"

namespace o2n::gui
{
namespace
{
using namespace o2n::desk;

// The Games page at most this wide (the list and a game's steps, with the
// header): a step's icon, line buttons and copy states stay near their
// text, and the page stays centred on a wide window.
constexpr float STEPS_MAX_WIDTH = 880;

std::string folderOf(const std::string& key)
{
    size_t c = key.find(':');
    if (c == std::string::npos) {
        return "";
    }
    std::string rest = key.substr(c + 1);
    size_t c2        = rest.find(':');
    return c2 == std::string::npos ? rest : rest.substr(0, c2);
}

// After a step changed something, the game's state again.
std::function<void(const Task&)> thenRefresh(const std::string& folder)
{
    return [folder](const Task&) { refreshGame(folder); };
}

// The local.ini changes of each game still to save, and the one saving:
// one at a time, since each run reads and writes the whole file.
std::map<std::string, std::vector<std::pair<std::string, std::string>>> g_setQueue;
std::map<std::string, std::string> g_setNow;
// The value last given for each "folder:key", shown by a choice at once
// (shownChoice) while the save and the state read after it run.
std::map<std::string, std::string> g_wanted;

void nextSet(const std::string& folder)
{
    auto& q = g_setQueue[folder];
    if (q.empty() || running(g_setNow[folder])) {
        return;
    }
    auto [key, value] = q.front();
    q.erase(q.begin());
    std::vector<std::string> args = { "set-local", folder, key + "=" + value };
    std::string id                = key;
    if (key == "dump-root") {
        // A dump folder: the engine chooses the exefs of the profile's
        // version in it (it writes local.ini too, so it waits its turn).
        args = { "dump-root", folder, value };
        id   = "exefs";
    }
    // One task per key, shown on its own step (stepTask).
    g_setNow[folder] = "set:" + folder + ":" + id;
    startTask(g_setNow[folder], args,
              [folder](const Task&) {
                  refreshGame(folder);
                  nextSet(folder);
              });
}

// A path or choice of local.ini; an empty one removes it (a cancelled
// picker gives "": callers only pass that for a removal). A newer value of
// a key still waiting replaces it.
void setLocal(const std::string& folder, const std::string& key, const std::string& path)
{
    auto& q = g_setQueue[folder];
    bool queued = false;
    for (auto& kv : q) {
        if (kv.first == key) {
            kv.second = path;
            queued    = true;
        }
    }
    if (!queued) {
        q.emplace_back(key, path);
    }
    g_wanted[folder + ":" + key] = path;
    nextSet(folder);
}

// The value a choice of local.ini shows: the one just given while it is
// saved and the game's state read again after it, else the saved one (also
// after a failed save, which its step explains).
std::string shownChoice(const std::string& folder, const std::string& key, const std::string& saved)
{
    auto it = g_wanted.find(folder + ":" + key);
    if (it == g_wanted.end()) {
        return saved;
    }
    const Task& set   = task("set:" + folder + ":" + key);
    const Task& state = task("state:" + folder);
    bool queued       = false;
    for (const auto& kv : g_setQueue[folder]) {
        queued = queued || kv.first == key;
    }
    if (queued || set.running || (set.ok && (state.running || state.finished < set.finished))) {
        return it->second;
    }
    g_wanted.erase(it);
    return saved;
}

void pickedLocal(const std::string& folder, const std::string& key, const std::string& path)
{
    if (!path.empty()) {
        setLocal(folder, key, path);
    } else {
        refreshGame(folder); // an emptied field clears nothing: it shows the choice again
    }
}

// Where the app keeps the icons it made: <data folder>/icons.
std::string iconDir()
{
    return dataDir() + "/icons";
}

// A picture chosen as the icon: one the title builder takes goes in as it
// is, any other is made into one first (icon.cpp), shown on the title step
// while it runs.
void pickedIcon(const std::string& folder, const std::string& path)
{
    if (path.empty()) {
        refreshGame(folder);
        return;
    }
    std::string key        = "set:" + folder + ":icon";
    unsigned long long run = beginLocalTask(key, "Converting the picture…");
    if (!run) {
        return;
    }
    std::string keep = task("state:" + folder).result["game"]["local"]["icon"].str();
    std::string dir  = iconDir();
    std::thread([folder, path, keep, dir, key, run] {
        std::string why;
        std::string file = icon::fileFor(path, dir, folder, keep, why);
        brls::sync([folder, key, run, file, why] {
            if (endLocalTask(key, run, file.empty() ? "bad_icon" : "", why) && !file.empty()) {
                setLocal(folder, "icon", file);
            }
        });
    }).detach();
}

// The dump picked: its dump folder (base/, updates/<version>/) or anything
// in it, from which the engine takes the profile's version; an older engine
// takes only the exefs folder itself.
bool dumpFolders()
{
    return protocolMinor() >= 8;
}

void pickedDump(const std::string& folder, const std::string& path)
{
    pickedLocal(folder, dumpFolders() ? "dump-root" : "exefs", path);
}

// Copies what is not on the card as it is here (the engine's record).
void copyChanged(const std::string& folder)
{
    startTask("push:" + folder + ":changed", { "push", folder, "changed" }, thenRefresh(folder));
}

// Copies everything again: the game (code, title, game.ini, packs),
// then its data.
void copyAll(const std::string& folder)
{
    startTask("push:" + folder + ":game", { "push", folder, "game" }, [folder](const Task& t) {
        if (t.ok) {
            startTask("push:" + folder + ":romfs", { "push", folder, "romfs" },
                      thenRefresh(folder));
        } else {
            refreshGame(folder);
        }
    });
}

std::vector<std::string> copyKeys(const std::string& folder)
{
    return { "push:" + folder + ":changed", "push:" + folder + ":game",
             "push:" + folder + ":romfs" };
}

// Work of the game that reads its chosen dump while it runs: its copies,
// its modules fetch, its shader build and its movie re-encode.
bool dumpInUse(const std::string& folder)
{
    bool on = running("shaders:" + folder) || running("watch:" + folder) ||
              running("movies:" + folder) || running("pull:" + folder + ":modules");
    for (const auto& k : copyKeys(folder)) {
        on = on || running(k);
    }
    return on;
}

// The running task of `keys`, else the one that ended last.
std::string latest(const std::vector<std::string>& keys)
{
    std::string best = keys.empty() ? "" : keys[0];
    unsigned long long at = 0;
    for (const auto& k : keys) {
        if (running(k)) {
            return k;
        }
        if (task(k).ran && task(k).finished > at) {
            at   = task(k).finished;
            best = k;
        }
    }
    return best;
}

std::string stepName(const std::string& id, const std::string& fallback)
{
    if (id == "dump") {
        return "Game dump";
    }
    if (id == "nsp") {
        return "Title (NSP)";
    }
    if (id == "modules") {
        return "Game modules";
    }
    if (id == "shaders") {
        return "Shader pack";
    }
    if (id == "copy") {
        return "Copy to the console";
    }
    return fallback;
}

std::string dirName(const std::string& p)
{
    std::string s = p;
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) {
        s.pop_back();
    }
    size_t at = s.find_last_of("/\\");
    return at == std::string::npos ? "" : at == 0 ? s.substr(0, 1) : s.substr(0, at);
}

// The last name of a path ("327680" of .../updates/327680).
std::string baseName(const std::string& p)
{
    std::string s = p;
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) {
        s.pop_back();
    }
    size_t at = s.find_last_of("/\\");
    return at == std::string::npos ? s : s.substr(at + 1);
}

// A version for people: the base game or the number the console knows the
// update by, after the game's own name of it when the profile has one
// (game_version, protocol 1.13): "Version 1.1.1 (update 327680)".
std::string versionLabel(const json::Value& game, long long v)
{
    std::string name = game["version_names"][std::to_string(v)].str();
    std::string num  = v == 0 ? "base game" : "update " + std::to_string(v);
    if (!name.empty()) {
        return "Version " + name + " (" + num + ")";
    }
    return v == 0 ? "Base game" : "Update " + std::to_string(v);
}

std::string version(const json::Value& game)
{
    // A profile whose version cannot be read, or one of several versions
    // before a dump is chosen (none of them is chosen yet).
    if (game["version"].isNull() ||
        (game["several_versions"].truthy() && game["local"]["exefs"].str().empty())) {
        return "";
    }
    return versionLabel(game, (long long)game["version"].num());
}

const json::Value* findStep(const json::Value& st, const std::string& id)
{
    for (size_t i = 0; i < st["steps"].size(); i++) {
        if (st["steps"][i]["id"].str() == id) {
            return &st["steps"][i];
        }
    }
    return nullptr;
}

bool stepDone(const json::Value& st, const std::string& id)
{
    const json::Value* s = findStep(st, id);
    return s && (*s)["status"].str() == "done";
}

// The movie step counts as done: its pack holds every movie that needs it,
// or none needs one (state's "movies", protocol 1.13).
bool moviesDone(const json::Value& st)
{
    std::string ms = st["movies"]["status"].str();
    return ms == "complete" || ms == "not_needed";
}

// The movie checks started in this session, by game, dump and pack: each
// once (Refresh forgets them, so a pack replaced in place is checked again).
std::map<std::string, bool>& askedChecks()
{
    static std::map<std::string, bool> m;
    return m;
}

// Starts the engine's movie check (movies-check) for a game whose state does
// not know yet whether its movie pack is complete, once it can run: the
// dump, the modules of a game that loads them, ffprobe.
void checkMoviesFor(const std::string& folder, const json::Value& st)
{
    if (protocolMinor() < 13 || st["movies"]["status"].str() != "unknown" || !stepDone(st, "dump")) {
        return;
    }
    const json::Value* mods = findStep(st, "modules");
    if (mods && (*mods)["status"].str() != "done") {
        return;
    }
    // ffmpeg is known only once the doctor answered: before, a check would
    // fail for want of it and not run again.
    if (!task("doctor").ran) {
        return;
    }
    const json::Value& checks = task("doctor").result["checks"];
    for (size_t i = 0; i < checks.size(); i++) {
        if (checks[i]["id"].str() == "ffmpeg" && checks[i]["status"].str() != "ok") {
            return;
        }
    }
    std::string check = "movies-check:" + folder;
    if (running(check) || running("movies:" + folder)) {
        return;
    }
    // The engine's short id of what a check holds for (the pack file, the
    // dump, its RomFS, the tool): a change checks again without Refresh.
    const json::Value& local = st["game"]["local"];
    std::string key = folder + "\n" + local["exefs"].str() + "\n" + local["movie_pack"].str() +
                      "\n" + st["movies"]["check"].str();
    if (askedChecks()[key]) {
        return;
    }
    askedChecks()[key] = true;
    startTask(check, { "movies-check", folder }, thenRefresh(folder));
}

// "5 min ago", "3 hours ago", "on 2026-11-30".
std::string whenText(double t)
{
    if (t <= 0) {
        return "";
    }
    std::time_t now = std::time(nullptr);
    double d        = std::difftime(now, (std::time_t)t);
    if (d < 90) {
        return "just now";
    }
    if (d < 3600) {
        return std::to_string((int)(d / 60)) + " min ago";
    }
    if (d < 86400) {
        int h = (int)(d / 3600);
        return std::to_string(h) + (h == 1 ? " hour ago" : " hours ago");
    }
    std::time_t tt = (std::time_t)t;
    char b[32];
    std::strftime(b, sizeof(b), "%Y-%m-%d", std::localtime(&tt));
    return std::string("on ") + b;
}

// The engine's copy record for the game: each part copied, changed since,
// never copied, or missing (nothing to copy yet).
struct CopyState
{
    bool known = false; // the engine records copies (protocol 1.2)
    bool any = false;   // something was copied from here
    bool all = false;   // every part is on the card as it is here
    bool game = false;  // what a first start needs: code, title, game.ini, data
    std::vector<std::string> stale; // titles of the parts to copy again
    int sendable = 0;   // parts other than the title that a copy would send now
};

CopyState copyState(const json::Value& st)
{
    CopyState c;
    c.known = st.has("copy");
    const json::Value& parts = st["copy"]["parts"];
    c.all  = c.known && parts.size() > 0;
    c.game = c.known;
    for (size_t i = 0; i < parts.size(); i++) {
        std::string s  = parts[i]["status"].str();
        std::string id = parts[i]["id"].str();
        if (s == "copied" || s == "changed") {
            c.any = true;
        }
        if (s != "copied") {
            c.all = false;
            if (id == "code" || id == "title" || id == "ini" || id == "romfs") {
                c.game = false;
            }
        }
        if (s == "changed" || s == "removed") {
            c.stale.push_back(parts[i]["title"].str());
        }
        if ((s == "never" || s == "changed" || s == "removed") && id != "title") {
            c.sendable++;
        }
    }
    return c;
}

// The console connection is not set up (Console page).
bool needsConnection(const json::Value& st)
{
    return st["copy"]["needs"].size() > 0;
}

std::string joined(const std::vector<std::string>& items, const std::string& sep)
{
    std::string out;
    for (const auto& s : items) {
        out += (out.empty() ? "" : sep) + s;
    }
    return out;
}

// Remove… on a game's page: the game's parts on the console and the files
// the app made for it on this computer (engine protocol 1.12, remove and
// remove-local). The game's dump and profile are never offered.
void openRemove(const std::string& folder)
{
    const json::Value& st = task("state:" + folder).result;
    const json::Value& rm = st["remove"];
    std::string name      = st["game"]["name"].str(folder);
    bool noConsole        = needsConnection(st);
    bool console          = !noConsole && !cardBusy();
    // Not while the game's title or packs are made or copied.
    bool here = !running("nsp:" + folder) && !running("movies:" + folder) &&
                !anyRunning("push:" + folder + ":") && st["job"]["state"].str() != "running";
    struct Choice
    {
        std::string id, title;
        Check* check;
    };
    auto onCard   = std::make_shared<std::vector<Choice>>();
    auto onPc     = std::make_shared<std::vector<Choice>>();
    auto all      = std::make_shared<Check*>(nullptr);
    auto chosen   = std::make_shared<std::vector<Choice>>(); // read on close
    auto everyone = std::make_shared<bool>(false);

    auto column = [](const std::string& head) {
        auto c = vbox();
        c->setWidth(250);
        auto h = text(head, size::body, color::text2(), Face::SemiBold);
        h->setMarginBottom(gap::xs);
        c->addView(h);
        return c;
    };
    auto left = column("On the console");
    for (size_t i = 0; i < rm["card"].size(); i++) {
        auto c = new Check(rm["card"][i]["title"].str(), false);
        c->setEnabled(console);
        left->addView(c);
        onCard->push_back({ rm["card"][i]["id"].str(), rm["card"][i]["title"].str(), c });
    }
    *all = new Check("Uninstall game", false, [onCard](bool on) {
        for (auto& c : *onCard) {
            c.check->setEnabled(!on);
        }
    });
    (*all)->setEnabled(console);
    (*all)->setMarginTop(gap::s);
    left->addView(*all);
    if (!console) {
        auto n = caption(noConsole ? "Needs the console connection." : "SD card busy.");
        n->setMarginTop(gap::s);
        left->addView(n);
    }
    auto right = column("On this computer");
    right->setMarginLeft(gap::xl);
    for (size_t i = 0; i < rm["local"].size(); i++) {
        const json::Value& p = rm["local"][i];
        auto c               = new Check(p["title"].str(), false);
        std::vector<std::string> paths;
        for (size_t k = 0; k < p["paths"].size(); k++) {
            paths.push_back(homeShort(p["paths"][k].str()));
        }
        c->tip = joined(paths, "\n");
        c->setEnabled(here);
        right->addView(c);
        onPc->push_back({ p["id"].str(), p["title"].str(), c });
    }
    if (rm["local"].size() == 0) {
        auto n = caption("Nothing made by the app.");
        n->setMarginTop(gap::s);
        right->addView(n);
    } else if (!here) {
        auto n = caption("Waits for the game's build or copy.");
        n->setMarginTop(gap::s);
        right->addView(n);
    }
    auto content = hbox();
    content->setAlignItems(brls::AlignItems::FLEX_START);
    content->addView(left);
    content->addView(right);

    auto collect = [onCard, onPc, all, chosen, everyone] {
        chosen->clear();
        *everyone = (*all)->isEnabled() && (*all)->isChecked();
        for (auto* list : { onCard.get(), onPc.get() }) {
            for (auto& c : *list) {
                if (c.check->isEnabled() && c.check->isChecked()) {
                    chosen->push_back({ (list == onCard.get() ? "card:" : "pc:") + c.id, c.title,
                                        nullptr });
                }
            }
        }
    };
    auto go = [folder, name, chosen, everyone] {
        std::vector<std::string> card, pc, cardNames, pcNames;
        for (const auto& c : *chosen) {
            bool isCard = c.id.rfind("card:", 0) == 0;
            (isCard ? card : pc).push_back(c.id.substr(isCard ? 5 : 3));
            (isCard ? cardNames : pcNames).push_back(c.title);
        }
        if (*everyone) {
            card      = { "all" };
            cardNames = { "every file of the game" };
        }
        if (card.empty() && pc.empty()) {
            return;
        }
        std::string list;
        if (!card.empty()) {
            list += "On the console: " + joined(cardNames, ", ");
        }
        if (!pc.empty()) {
            list += std::string(list.empty() ? "" : "\n") +
                    "On this computer: " + joined(pcNames, ", ");
        }
        bool uninstall = *everyone;
        confirm(uninstall ? "Uninstall " + name + "?" : "Remove from " + name + "?", list,
                uninstall ? "Uninstall" : "Remove",
                [folder, card, pc, uninstall] {
                    if (!pc.empty()) {
                        startTask("remove-local:" + folder, { "remove-local", folder, joined(pc, ",") },
                                  [folder](const Task& t) {
                                      refreshGame(folder);
                                      if (!t.ok) {
                                          alert("Couldn't remove everything", errorText(t));
                                      }
                                  });
                    }
                    if (!card.empty()) {
                        startTask("remove:" + folder, { "remove", folder, joined(card, ",") },
                                  [folder, uninstall](const Task& t) {
                                      refreshGame(folder);
                                      if (t.ok && uninstall) {
                                          alert("Uninstalled", "Delete the title in System "
                                                               "Settings > Data Management.");
                                      }
                                  });
                    }
                },
                true);
    };
    form("Remove from " + name, content, 250 * 2 + gap::xl * 3, "Remove", Kind::Danger, collect, go);
}

// A small round status light.
class Dot : public brls::View
{
  public:
    Dot()
    {
        setWidth(8);
        setHeight(8);
        setShrink(0);
    }
    void setColor(NVGcolor c) { col = c; }
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style,
              brls::FrameContext*) override
    {
        nvgBeginPath(vg);
        nvgCircle(vg, x + width / 2, y + height / 2, width / 2);
        nvgFillColor(vg, a(col));
        nvgFill(vg);
    }

  private:
    NVGcolor col{};
};

enum class Mark
{
    Done,
    Now,
    Later,
    Busy,
    Problem,
};

// The step's circle on the rail: a tick, its number, a spinner, a "!". A
// step without a number (0: a choice, or a step a game may not need) has a
// dot in its place.
class StepMarker : public brls::View
{
  public:
    explicit StepMarker(int n)
        : number(n)
    {
        setWidth(24);
        setHeight(24);
        setShrink(0);
    }
    void set(Mark m) { mark = m; }
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style,
              brls::FrameContext*) override
    {
        float cx = x + width / 2, cy = y + height / 2, r = width / 2;
        auto circle = [&](NVGcolor fill, NVGcolor stroke, float sw) {
            nvgBeginPath(vg);
            nvgCircle(vg, cx, cy, r - sw / 2);
            if (fill.a > 0) {
                nvgFillColor(vg, a(fill));
                nvgFill(vg);
            }
            if (stroke.a > 0) {
                nvgStrokeColor(vg, a(stroke));
                nvgStrokeWidth(vg, sw);
                nvgStroke(vg);
            }
        };
        auto num = [&](NVGcolor c) {
            if (number <= 0) {
                nvgBeginPath(vg);
                nvgCircle(vg, cx, cy, 3);
                nvgFillColor(vg, a(c));
                nvgFill(vg);
                return;
            }
            std::string s = std::to_string(number);
            nvgFontFaceId(vg, fontId(Face::SemiBold));
            nvgFontSize(vg, 12);
            nvgTextAlign(vg, NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
            nvgFillColor(vg, a(c));
            nvgText(vg, cx, cy + 0.5f, s.c_str(), nullptr);
        };
        NVGcolor none = nvgRGBA(0, 0, 0, 0);
        switch (mark) {
        case Mark::Done:
            circle(color::alpha(color::ok(), 0.16f), none, 0);
            drawGlyph(vg, glyph::TICK, cx, cy, 16, a(color::ok()));
            break;
        case Mark::Now:
            circle(color::text(), none, 0);
            num(color::window());
            break;
        case Mark::Later:
            circle(none, color::line(), 1.5f);
            num(color::text3());
            break;
        case Mark::Problem:
            circle(color::alpha(color::bad(), 0.16f), none, 0);
            drawGlyph(vg, glyph::BANG, cx, cy, 16, a(color::bad()));
            break;
        case Mark::Busy: {
            circle(none, color::line(), 2);
            double t = std::fmod(brls::getCPUTimeUsec() / 1e6, 1.2) / 1.2;
            float a0 = (float)(t * 2 * NVG_PI);
            nvgBeginPath(vg);
            nvgArc(vg, cx, cy, r - 1, a0, a0 + NVG_PI * 0.6f, NVG_CW);
            nvgStrokeColor(vg, a(color::accent()));
            nvgStrokeWidth(vg, 2);
            nvgLineCap(vg, NVG_ROUND);
            nvgStroke(vg);
            num(color::text2());
            brls::Application::setActiveEvent(true);
            break;
        }
        }
    }

  private:
    int number;
    Mark mark = Mark::Later;
};

// The steps' panel: draws the rail from each circle to the next one.
class StepsPanel : public brls::Box
{
  public:
    StepsPanel()
        : Box(brls::Axis::COLUMN)
    {
    }
    std::vector<StepMarker*> markers;
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style style,
              brls::FrameContext* ctx) override
    {
        for (size_t i = 0; i + 1 < markers.size(); i++) {
            brls::Rect a = markers[i]->getFrame(), b = markers[i + 1]->getFrame();
            float cx = a.getMidX();
            nvgBeginPath(vg);
            nvgRect(vg, cx - 1, a.getMaxY() + 4, 2, b.getMinY() - a.getMaxY() - 8);
            nvgFillColor(vg, this->a(color::line()));
            nvgFill(vg);
        }
        Box::draw(vg, x, y, width, height, style, ctx);
    }
};

// A line of a list inside a step: a mark, a text, a state at the right and
// an optional button (the modules step's first start, the copy step's parts).
struct ListLine
{
    brls::Box* box = nullptr;
    Icon* mark = nullptr;
    Text* label = nullptr;
    Text* state = nullptr;
    Button* button = nullptr;
    Button* stop = nullptr; // in the button's place while its task runs
};

ListLine listLine(const std::string& label)
{
    ListLine l;
    l.box = hbox();
    l.box->setAlignItems(brls::AlignItems::FLEX_START);
    l.box->setMarginTop(gap::s);
    l.mark = new Icon(glyph::TODO, 18, color::text3());
    l.mark->setMarginTop(1);
    l.box->addView(l.mark);
    l.label = text(label, size::body, color::text());
    l.label->setMarginLeft(gap::s);
    l.label->setGrow(1);
    l.label->setShrink(1);
    l.box->addView(l.label);
    l.state = text("", 13, color::text3());
    l.state->setMarginLeft(gap::l);
    l.state->setShrink(0);
    l.state->setVisibility(brls::Visibility::GONE);
    l.box->addView(l.state);
    return l;
}

// The state at the right of a line; an empty label is hidden (borealis
// lays out an empty label badly).
void lineState(ListLine& l, const std::string& s, NVGcolor c)
{
    l.state->setText(s);
    l.state->setTextColor(c);
    l.state->setVisibility(s.empty() ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
}

// A line's mark: done, the one to do now, or later.
void markLine(ListLine& l, bool done, bool now)
{
    l.mark->setIcon(done ? glyph::CHECK : now ? glyph::NEXT : glyph::TODO,
                    done ? color::ok() : now ? color::accent() : color::text3());
    l.label->setTextColor(done || now ? color::text() : color::text2());
}

struct StepView
{
    std::string id;
    StepMarker* marker = nullptr;
    Text* title = nullptr;
    brls::Box* content = nullptr;
    Text* detail = nullptr;
    brls::Image* icon = nullptr;
    std::string iconFor;
    std::vector<ListLine> lines; // modules: the first start
    brls::Box* parts = nullptr;  // copy: what was copied
    std::vector<ListLine> partLines;
    std::string partsFor;
    Problem* error = nullptr;
    // Under the buttons: progress, then what a finished task means
    // ("Copied. Install …").
    StatusLine* status = nullptr;
    PathField field{};
    ButtonRow* buttonRow = nullptr;
    brls::View* first    = nullptr; // the button shown in the first slot
    std::vector<Button*> buttons; // the step's actions, the main one first
    Button* setup = nullptr;      // Open Setup, or Open Console
    Button* show = nullptr;       // Show in folder
    Button* remove = nullptr;     // Remove the icon
    Button* work = nullptr;       // Change the work folder…
    Button* stop = nullptr;
    std::shared_ptr<std::string> stopKey = std::make_shared<std::string>();
    std::shared_ptr<std::string> showPath = std::make_shared<std::string>();
    std::string task;     // the task the step's buttons start, for progress
    std::string busyText; // progress text while the engine sends none
};

// The game shown, kept while another tab is open (a tab's page is made
// again each time it is shown).
std::string g_shown;

// A home-screen icon into `img`, read again when the file changes (`stamp`
// remembers which); without one the image is hidden but keeps its place.
void loadIcon(brls::Image* img, const std::string& path, std::string& stamp)
{
    std::string now;
    std::error_code ec;
    if (!path.empty()) {
        auto sz = std::filesystem::file_size(path, ec);
        auto mt = std::filesystem::last_write_time(path, ec);
        if (!ec) {
            now = path + ":" + std::to_string(sz) + ":" +
                  std::to_string((long long)mt.time_since_epoch().count());
        }
    }
    if (now != stamp) {
        stamp = now;
        if (!now.empty()) {
            std::ifstream f(path, std::ios::binary);
            std::vector<unsigned char> data((std::istreambuf_iterator<char>(f)),
                                            std::istreambuf_iterator<char>());
            img->setImageFromMem(data.data(), (int)data.size());
        } else {
            img->clear();
        }
    }
    img->setVisibility(now.empty() ? brls::Visibility::INVISIBLE : brls::Visibility::VISIBLE);
}

// A game's steps in the list, as small bars: done, the one to do now,
// later (the copy last).
class StepTrack : public brls::View
{
  public:
    static constexpr float BAR = 18, GAP = 4;
    std::vector<NVGcolor> marks;
    void draw(NVGcontext* vg, float x, float y, float width, float height, brls::Style,
              brls::FrameContext*) override
    {
        float h  = 6;
        float by = y + std::floor((height - h) / 2);
        for (size_t i = 0; i < marks.size(); i++) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, x + i * (BAR + GAP), by, BAR, h, h / 2);
            nvgFillColor(vg, a(marks[i]));
            nvgFill(vg);
        }
    }
};

struct GameRow
{
    std::string folder;
    brls::View* row = nullptr;
    brls::Image* icon = nullptr;
    std::string iconFor;
    Text* sub = nullptr;
    StepTrack* track = nullptr;
    Dot* dot = nullptr;
    Text* status = nullptr;
};

class GamesTab;
GamesTab* g_live = nullptr; // the Games page while it is shown

class GamesTab : public brls::Box
{
  public:
    GamesTab()
        : Box(brls::Axis::COLUMN)
        , listener([this](const std::string& key) { changed(key); })
    {
        Page p = page(false, STEPS_MAX_WIDTH);
        p.root->setGrow(1);
        addView(p.root);
        header   = p.header;
        col      = p.column;
        scroller = p.scroller;
        showGame(g_shown);
        g_live = this;
    }
    ~GamesTab() override
    {
        if (g_live == this) {
            g_live = nullptr;
        }
    }

    void showList()
    {
        if (!open.empty()) {
            showGame("");
        }
    }

    void openGame(const std::string& folder)
    {
        showGame(folder);
    }

    // The Settings page changed which games are listed.
    void listChanged()
    {
        rowsFor.clear();
        if (open.empty()) {
            fillList();
        }
    }

  private:
    TaskListener listener;
    brls::Box* header;
    brls::Box* col;
    brls::ScrollingFrame* scroller = nullptr;
    std::string open; // the game shown; empty: the list
    Button* refresh = nullptr;
    Button* removeGame = nullptr; // a game's Remove…
    brls::Box* body = nullptr;
    std::vector<GameRow> rows;
    std::string rowsFor;
    std::vector<StepView> steps;
    std::string stepsFor;
    // The step whose button started each game's last copy: its progress
    // shows there (the modules step copies for the first start, the last
    // step after). Kept when the page is left and opened again.
    static std::map<std::string, std::string>& copyFroms()
    {
        static std::map<std::string, std::string> m;
        return m;
    }
    // The NUP file and the folder it went into, last chosen per game: for
    // another folder after a failure, or going on after a stop.
    struct NupRun {
        std::string nup, parent;
    };
    static std::map<std::string, NupRun>& lastNups()
    {
        static std::map<std::string, NupRun> m;
        return m;
    }
    // Writes the profile's update out of a NUP as a dump folder named like
    // the file (beside it, or in `parent`), which becomes the game's dump.
    static void extractNup(const std::string& folder, const std::string& nup,
                           const std::string& parent)
    {
        lastNups()[folder] = { nup, parent };
        std::vector<std::string> args = { "nup", folder, nup };
        if (!parent.empty()) {
            args.push_back(parent);
        }
        startTask("nup:" + folder, args, thenRefresh(folder));
    }
    static bool nupStopped(const std::string& folder)
    {
        const Task& t = task("nup:" + folder);
        return t.ran && !t.ok && !t.running && t.code == "stopped";
    }
    Text* title = nullptr;
    Text* meta  = nullptr;
    // The choices in the clocks step (local.ini handheld_clocks, protocol
    // 1.4) and the movie pack step (local.ini movie_size, movie_fps;
    // protocol 1.6).
    Segmented* clocks    = nullptr;
    // The versions of a profile of several that the dump folder holds, one
    // choice each (rebuilt when they change).
    brls::Box* versionBox  = nullptr;
    Segmented* versionRow  = nullptr;
    std::string versionKey;
    // Above the steps: what the game needs to run that is not there yet
    // (the state's "warnings", protocol 1.13), one line each.
    brls::Box* warnBox = nullptr;
    std::string warnKey;

    void showGame(const std::string& folder)
    {
        std::string from = open;
        open    = folder;
        g_shown = folder;
        rows.clear();
        rowsFor.clear();
        steps.clear();
        stepsFor.clear();
        forgetSections();
        clear(col);
        clear(header);
        // A new page starts at its top (the list was blank below a long
        // game page's offset).
        if (scroller) {
            scroller->setContentOffsetY(0, false);
        }
        // The name from the list until the game's state is read.
        std::string name = folder.empty() ? "Games" : folder;
        const json::Value& games = task("games").result["games"];
        for (size_t i = 0; i < games.size(); i++) {
            if (games[i]["folder"].str() == folder) {
                name = games[i]["name"].str(folder);
            }
        }
        std::function<void()> goBack;
        if (!folder.empty()) {
            goBack = [this] { showGame(""); };
        }
        PageHead h = pageHead(header, name, !folder.empty(), goBack, "Games");
        title      = h.title;
        meta       = h.meta;
        brls::View* back = h.back;
        refresh = button("Refresh", Kind::Secondary, [this] {
            // The tools too: a page waits on Setup's checks (ffmpeg for
            // the movies, the keyset for the title).
            refreshDoctor();
            askedChecks().clear();
            if (open.empty()) {
                refreshGames();
            } else {
                refreshGame(open);
            }
        });
        removeGame = nullptr;
        if (!folder.empty()) {
            removeGame = button("Remove…", Kind::Secondary, [this] { openRemove(open); });
            removeGame->setMarginRight(gap::s);
            showIf(removeGame, protocolMinor() >= 12);
            enable(removeGame, false); // until the state is read
            h.actions->addView(removeGame);
        }
        h.actions->addView(refresh);
        body = vbox();
        col->addView(body);
        if (folder.empty()) {
            fillList();
        } else {
            fillGame();
            // Read again: a drive may have been connected since.
            if (!running("state:" + folder)) {
                refreshGame(folder);
            }
        }
        // With the keyboard, focus stays in the page: on "Games" after
        // opening a game, on the game's row after coming back.
        if (focusVisible()) {
            brls::View* to = back;
            for (const auto& r : rows) {
                if (!to && r.folder == from) {
                    to = r.row;
                }
            }
            if (to) {
                brls::Application::giveFocus(to);
            }
        }
    }

    static Text* body_(const std::string& s) { return o2n::desk::body(s); }

    void changed(const std::string& key)
    {
        if (key.empty()) {
            // Another checkout: its games.
            showGame("");
            return;
        }
        if (open.empty()) {
            if (key == "games" || key == "doctor" || key.rfind("state:", 0) == 0 ||
                key.rfind("watch:", 0) == 0 ||
                key.rfind("push:", 0) == 0 || key.rfind("pull:", 0) == 0) {
                fillList();
            }
        } else if (folderOf(key) == open || key == "doctor" || key == "build-app" ||
                   isCardTask(key)) {
            // Another game's copy, or a card task of the Console page:
            // the card is busy, so this game's card buttons wait.
            fillGame();
        }
    }

    // --- the list -----------------------------------------------------

    void notice(const std::string& head, const std::string& text_, NVGcolor c,
                Button* action = nullptr)
    {
        auto p = panel();
        p->setPadding(gap::xl, gap::xl, gap::xl, gap::xl);
        p->addView(text(head, size::lead, c, Face::SemiBold));
        if (!text_.empty()) {
            auto b = o2n::desk::body(text_);
            b->setMarginTop(gap::s);
            p->addView(b);
        }
        if (action) {
            action->setAlignSelf(brls::AlignSelf::FLEX_START);
            action->setMarginTop(gap::l);
            p->addView(action);
        }
        body->addView(p);
    }

    void fillList()
    {
        const Task& t = task("games");
        enable(refresh, !t.running);
        const json::Value& games = t.result["games"];
        // "ok:" first: an empty list must differ from the reset value
        // (showGame clears rowsFor), or the page would stay blank.
        std::string ids = showExperimental() ? "ok:+," : "ok:";
        for (size_t i = 0; i < games.size(); i++) {
            if (listed(games[i])) {
                ids += games[i]["folder"].str() + (games[i]["overclocking"].truthy() ? "!," : ",");
            }
        }
        ids += protocolMinor() >= 13 ? "13" : "";
        if (t.ran && !t.ok) {
            ids = "!" + t.error;
        } else if (!t.ran) {
            ids = "?";
        }
        if (ids != rowsFor) {
            buildList(t, games);
            rowsFor = ids;
        }
        for (auto& r : rows) {
            const Task& s       = task("state:" + r.folder);
            const json::Value& st = s.result;
            if (s.ok) {
                checkMoviesFor(r.folder, st);
            }
            // The engine's steps, and the movie pack after the shader pack
            // (protocol 1.13), as the game's page numbers them.
            std::vector<std::pair<std::string, bool>> seq; // name, done
            for (size_t i = 0; i < st["steps"].size(); i++) {
                const json::Value& step = st["steps"][i];
                seq.push_back({ stepName(step["id"].str(), step["title"].str()),
                                step["status"].str() == "done" });
                if (step["id"].str() == "shaders" && st.has("movies")) {
                    seq.push_back({ "Movie pack", moviesDone(st) });
                }
            }
            int done = 0, total = 0;
            std::string next;
            for (const auto& q : seq) {
                total++;
                if (q.second) {
                    done++;
                } else if (next.empty()) {
                    next = q.first;
                }
            }
            CopyState copy = copyState(st);
            const Task& watch = task("watch:" + r.folder);
            bool copying = running("pull:" + r.folder + ":modules");
            for (const auto& k : copyKeys(r.folder)) {
                copying = copying || running(k);
            }
            std::string line  = st.has("game") ? version(st["game"]) : "";
            // The steps' bars: done (a quiet green), the one to do now (the
            // bright accent), later; the copy last, amber when something
            // changed since it.
            NVGcolor doneBar = color::alpha(color::ok(), 0.55f);
            r.track->marks.clear();
            if (s.ok) {
                bool nowSeen = false;
                for (const auto& q : seq) {
                    bool isDone = q.second;
                    r.track->marks.push_back(isDone     ? doneBar
                                             : !nowSeen ? color::accent()
                                                        : color::line());
                    nowSeen = nowSeen || !isDone;
                }
                if (total) {
                    r.track->marks.push_back(copy.all    ? doneBar
                                             : copy.any  ? color::warn()
                                             : !nowSeen  ? color::accent()
                                                         : color::line());
                }
            }
            loadIcon(r.icon, st["game"]["local"]["icon"].str(), r.iconFor);
            auto status = [&](bool dot, NVGcolor c, const std::string& s, NVGcolor tc) {
                r.dot->setVisibility(dot ? brls::Visibility::VISIBLE : brls::Visibility::INVISIBLE);
                r.dot->setColor(c);
                r.status->setText(s);
                r.status->setTextColor(tc);
            };
            if (s.running && !s.ran) {
                status(false, color::text3(), "Checking…", color::text3());
            } else if (copying) {
                status(true, color::accent(), "Copying", color::text());
            } else if (watch.running) {
                status(true, color::accent(), "Building shaders", color::text());
                // The row is narrow: with the time left, only that (the
                // game's page has the count).
                line += (line.empty() ? "" : ". ") +
                        (watch.left.empty() ? progressText(watch)
                         : (watch.text.find("translating") != std::string::npos ? "Translating, "
                                                                                : "Compiling, ") +
                               watch.left);
            } else if (s.ran && !s.ok) {
                status(true, color::bad(), "Problem", color::text());
                line = tidy(sentence(s.error));
            } else if (st["warnings"].size() > 0) {
                // A pack the game needs is missing (its step is not done;
                // "Next:" names the first such step).
                status(true, color::warn(), "Pack missing", color::text());
            } else if (total && done == total && copy.all) {
                status(true, color::ok(), "Copied", color::text());
            } else if (total && done == total && copy.any) {
                status(true, color::warn(), "Copy again", color::text());
                std::string what;
                for (const auto& p : copy.stale) {
                    what += (what.empty() ? "" : ", ") + p;
                }
                line += what.empty() ? ""
                                     : (line.empty() ? "" : ". ") + std::string("Changed since the copy: ") +
                                           what + ".";
            } else if (total && done == total) {
                status(true, color::accent(), "Ready to copy", color::text());
            } else if (total) {
                // The copy is the last step of each game.
                status(false, color::text3(),
                       std::to_string(done) + " of " + std::to_string(total + 1) + " done",
                       color::text2());
                line += (line.empty() ? "Next: " : ". Next: ") + next;
            }
            if (s.ran || watch.running) {
                // A space keeps the line's height (and the row's).
                r.sub->setText(line.empty() ? " " : line);
            }
        }
    }

    // Experimental games (profiles still being made) are listed unless
    // Settings hides them (shown by default).
    static bool showExperimental()
    {
        return settings().experimental != "off";
    }
    static bool listed(const json::Value& g)
    {
        return showExperimental() || !g["experimental"].truthy();
    }

    void buildList(const Task& t, const json::Value& games)
    {
        rows.clear();
        clear(body);
        if (t.ran && !t.ok && t.code == "no_repo") {
            // The first start: not an error.
            notice("No checkout yet",
                   "Choose the folder of an Ounce2NX clone under Setup.",
                   color::text(), button("Open Setup", Kind::Primary, [] { goTo(Screen::Setup); }));
            return;
        }
        if (t.ran && !t.ok) {
            notice("The games could not be read", errorText(t), color::bad(),
                   button("Open Setup", Kind::Secondary, [] { goTo(Screen::Setup); }));
            return;
        }
        size_t shown = 0;
        for (size_t i = 0; i < games.size(); i++) {
            shown += listed(games[i]) ? 1 : 0;
        }
        if (games.size() > 0 && shown == 0) {
            notice("No games", "This checkout's games are experimental: Settings can show them.",
                   color::text(), button("Open Settings", Kind::Secondary, [] { goTo(Screen::Settings); }));
            return;
        }
        if (games.size() == 0) {
            if (t.running || !t.ran) {
                notice("Reading the games…", "", color::text2());
            } else {
                notice("No games", "This checkout has no game profiles in games/ (docs/profile.md).",
                       color::text());
            }
            return;
        }
        // Two groups, each under its heading: the games that play well at
        // the console's own clocks, then those that need it overclocked
        // (the profile's overclocking = required, protocol 1.13).
        // An older engine does not say it: one list, no headings.
        bool groups = protocolMinor() >= 13;
        for (int group = 0; group < 2; group++) {
        bool any = false;
        for (size_t i = 0; i < games.size(); i++) {
            any = any || (listed(games[i]) &&
                          (!groups || games[i]["overclocking"].truthy() == (group == 1)));
        }
        if (!any || (!groups && group == 1)) {
            continue;
        }
        if (groups) {
            auto head = heading(group == 0 ? "Overclocking not required" : "Overclocking required");
            head->setMarginBottom(gap::m);
            head->setMarginTop(rows.empty() ? 0 : gap::xl);
            body->addView(head);
        }
        auto list = panel();
        list->setPadding(gap::xs + 2, gap::xs + 2, gap::xs + 2, gap::xs + 2);
        bool firstRow = true;
        for (size_t i = 0; i < games.size(); i++) {
            const json::Value& g = games[i];
            std::string folder   = g["folder"].str();
            if (!listed(g) || g["overclocking"].truthy() != (group == 1)) {
                continue;
            }
            if (!firstRow) {
                auto d = divider();
                d->setMarginLeft(gap::l);
                d->setMarginRight(gap::l);
                list->addView(d);
            }
            auto r = new Row([this, folder] { showGame(folder); });
            r->setPadding(gap::m, gap::l - 2, gap::m, gap::m);
            GameRow gr;
            gr.folder = folder;
            gr.row    = r;
            // The home-screen icon chosen for the title, over a plain tile
            // while there is none.
            auto tile = new brls::Box(brls::Axis::ROW);
            tile->setWidth(48);
            tile->setHeight(48);
            tile->setShrink(0);
            tile->setJustifyContent(brls::JustifyContent::CENTER);
            tile->setAlignItems(brls::AlignItems::CENTER);
            tile->setBackgroundColor(color::field());
            tile->setCornerRadius(CONTROL_RADIUS);
            tile->addView(new Icon(glyph::GAMES, 24, color::text3()));
            gr.icon = new brls::Image();
            gr.icon->setPositionType(brls::PositionType::ABSOLUTE);
            gr.icon->setPositionTop(0);
            gr.icon->setPositionLeft(0);
            gr.icon->setWidth(48);
            gr.icon->setHeight(48);
            gr.icon->setCornerRadius(CONTROL_RADIUS);
            gr.icon->setVisibility(brls::Visibility::INVISIBLE);
            tile->addView(gr.icon);
            r->addView(tile);
            auto texts = vbox();
            texts->setGrow(1);
            texts->setShrink(1);
            texts->setMinWidth(0);
            texts->setMarginLeft(gap::l);
            firstRow = false;
            auto nameRow = hbox();
            nameRow->setAlignItems(brls::AlignItems::CENTER);
            nameRow->addView(text(g["name"].str(folder), size::lead, color::text(), Face::SemiBold));
            if (g["experimental"].truthy()) {
                auto tag = text("Experimental", size::body, color::warn());
                tag->setMarginLeft(gap::m);
                nameRow->addView(tag);
            }
            texts->addView(nameRow);
            // The second line has its height before the game's state is
            // read, so the rows never grow.
            std::string err = tidy(g["error"].str());
            gr.sub          = caption(err.empty() ? " " : err);
            gr.sub->setTextColor(color::text3());
            gr.sub->setSingleLine(true);
            gr.sub->setMarginTop(2);
            texts->addView(gr.sub);
            r->addView(texts);
            // The steps, then the state, each in a box of its own width:
            // nothing in the row moves when they fill.
            gr.track = new StepTrack();
            gr.track->setWidth(6 * (StepTrack::BAR + StepTrack::GAP));
            gr.track->setHeight(LINE_HEIGHT);
            gr.track->setShrink(0);
            gr.track->setMarginLeft(gap::xl);
            r->addView(gr.track);
            auto state = hbox();
            state->setWidth(150);
            state->setShrink(0);
            state->setMarginLeft(gap::l);
            gr.dot = new Dot();
            gr.dot->setVisibility(brls::Visibility::INVISIBLE);
            state->addView(gr.dot);
            gr.status = text(" ", size::body, color::text2());
            gr.status->setMarginLeft(gap::s);
            gr.status->setSingleLine(true);
            gr.status->setShrink(1);
            state->addView(gr.status);
            r->addView(state);
            auto chev = new Icon(glyph::CHEVRON, 20, color::text3());
            chev->setMarginLeft(gap::m);
            r->addView(chev);
            list->addView(r);
            rows.push_back(gr);
        }
        body->addView(list);
        }
    }

    // --- one game -----------------------------------------------------

    std::string currentStep(const json::Value& st)
    {
        std::string n = st["next"].str();
        // The movie pack (after the shader pack, protocol 1.13) is not one
        // of the engine's steps: it is next when the engine's next step
        // comes after it, as the list counts it.
        if (protocolMinor() >= 13 && st.has("movies") && !moviesDone(st)) {
            if (n.empty()) {
                return st["steps"].size() ? "movies" : n;
            }
            bool afterShaders = false;
            for (size_t i = 0; i < st["steps"].size(); i++) {
                std::string id = st["steps"][i]["id"].str();
                if (id == n) {
                    return afterShaders ? "movies" : n;
                }
                afterShaders = afterShaders || id == "shaders";
            }
        }
        return n.empty() && st["steps"].size() ? "copy" : n;
    }

    // The modules step shows the copy while the game has never run.
    bool copyInModules(const json::Value& st)
    {
        const std::string& from = copyFroms()[open];
        if (!from.empty()) {
            return from == "modules";
        }
        return findStep(st, "modules") && !stepDone(st, "modules");
    }

    void fillGame()
    {
        const Task& t = task("state:" + open);
        enable(refresh, !t.running);
        const json::Value& st = t.result;
        showIf(removeGame, protocolMinor() >= 12);
        enable(removeGame, st.has("remove") && !running("remove:" + open) &&
                               !running("remove-local:" + open));
        std::string ids;
        for (size_t i = 0; i < st["steps"].size(); i++) {
            ids += st["steps"][i]["id"].str() + ",";
        }
        if (st["steps"].size()) {
            ids += (st["game"]["local"].has("handheld_clocks") ? "clocks," : "") +
                   std::string(protocolMinor() >= 5 ? "movies," : "");
        }
        if (t.ran && !t.ok) {
            ids = "!";
        }
        if (ids != stepsFor) {
            buildGame(t, st);
            stepsFor = ids;
        }
        if (st.has("game")) {
            title->setText(st["game"]["name"].str(open));
            std::string ver = version(st["game"]);
            meta->setText((ver.empty() ? "" : ver + "      ") + "Profile games/" + open);
        }
        fillWarnings(st);
        std::string now = currentStep(st);
        for (auto& s : steps) {
            fillStep(s, st, s.id == now);
        }
    }

    // The game's missing packs, above its steps: needed, though nothing
    // stops a copy without them.
    void fillWarnings(const json::Value& st)
    {
        if (!warnBox) {
            return;
        }
        const json::Value& w = st["warnings"];
        std::string key;
        for (size_t i = 0; i < w.size(); i++) {
            key += w[i]["text"].str() + "\n";
        }
        if (key == warnKey) {
            return;
        }
        warnKey = key;
        clear(warnBox);
        if (w.size() == 0) {
            warnBox->setMarginBottom(0);
            return;
        }
        auto p = panel();
        p->setPadding(gap::l, gap::l, gap::l, gap::l);
        p->setBorderColor(color::warn());
        for (size_t i = 0; i < w.size(); i++) {
            auto r = hbox();
            r->setAlignItems(brls::AlignItems::FLEX_START);
            if (i) {
                r->setMarginTop(gap::s);
            }
            auto ic = new Icon(glyph::WARN, 18, color::warn());
            ic->setMarginRight(gap::m);
            r->addView(ic);
            auto t = o2n::desk::body(w[i]["text"].str());
            t->setGrow(1);
            t->setShrink(1);
            r->addView(t);
            p->addView(r);
        }
        warnBox->addView(p);
        warnBox->setMarginBottom(gap::l);
    }

    // The movie pack step: the game's movies larger than 1280x720 or faster
    // than 30 fps, re-encoded. The engine checks a pack against the dump
    // (movies-check, protocol 1.13): it runs here by itself once for each
    // pack and dump while the state does not know yet. `t` is the step's
    // task, the re-encode. Returns whether it can run now.
    bool fillMovies(StepView& s, const json::Value& st, const Task& t, bool busy, bool failed,
                    bool stopped, std::string& note, NVGcolor& noteColor, std::string& showPath)
    {
        const json::Value& local = st["game"]["local"];
        std::string pack = local["movie_pack"].str();
        const json::Value* mods = findStep(st, "modules");
        std::string ffmpeg;
        const json::Value& checks = task("doctor").result["checks"];
        for (size_t i = 0; i < checks.size(); i++) {
            if (checks[i]["id"].str() == "ffmpeg") {
                ffmpeg = checks[i]["status"].str();
            }
        }
        // Why the button waits, if it does.
        std::string why = !stepDone(st, "dump")                     ? "Needs the dump."
                          : mods && (*mods)["status"].str() != "done" ? "Needs the game's modules."
                          : !ffmpeg.empty() && ffmpeg != "ok"         ? "Needs ffmpeg with VP9 (Setup)."
                                                                      : "";
        const json::Value& mv = st["movies"];
        std::string status    = mv["status"].str();
        std::string check     = "movies-check:" + open;
        const Task& ct        = task(check);
        // The check, once for each pack and dump the state does not know.
        if (why.empty() && !busy) {
            checkMoviesFor(open, st);
        }
        // After a stop the next run keeps the movies already done: it goes
        // on where it stopped.
        // A run the app was closed on (or that stopped earlier) says so in
        // the state: "unfinished".
        bool unfinished = stopped || mv["unfinished"].truthy();
        s.buttons[0]->setLabel(unfinished               ? "Continue"
                               : pack.empty()           ? "Re-encode movies"
                               : status == "incomplete" ? "Re-encode"
                                                        : "Re-encode again");
        enable(s.buttons[0], !busy && why.empty() && !running(check));
        if (!pack.empty()) {
            showPath = dirName(pack);
        }
        std::string packLine = pack.empty() ? "" : homeShort(pack);
        // The status line: progress, then the result. A failure says it
        // under it; a stop without a pack says "Stopped.".
        noteColor = color::text2();
        bool own  = &t == &task(s.task); // the re-encode's result
        if (busy || failed) {
        } else if (!why.empty()) {
            note = why; // why the button waits, before an old stop
        } else if (running(check)) {
            note = "Checking the movies…";
        } else if (stopped && status != "missing" && status != "incomplete") {
            note = packLine; // with a pack, its line says what stays
        } else if (status == "unknown" && ct.ran && !ct.ok) {
            note      = "The movies could not be checked: " + tidy(sentence(errorText(ct)));
            noteColor = color::bad();
        } else if (status == "missing" || status == "incomplete") {
            note      = mv["text"].str() + (status == "missing" ? " Re-encode them: the game "
                                                                 "needs them to play right."
                                                               : "");
            noteColor = color::warn();
        } else if (status == "no_file") {
            note      = mv["text"].str();
            noteColor = color::bad();
        } else if (status == "not_needed") {
            note = mv["text"].str();
        } else if (status == "complete") {
            note = mv["text"].str();
        } else if (own && t.ran && t.ok && t.result["count"].num() == 0) {
            note = "No movie of this game needs re-encoding.";
        } else {
            note = packLine;
        }
        return why.empty();
    }

    // The choices of handheld_clocks, in the engine's words.
    static const std::vector<std::string>& clockIds()
    {
        static const std::vector<std::string> ids = { "", "memory_1600" };
        return ids;
    }

    // The clocks and movie choices are gone with the page body: a failed
    // state read rebuilds it without them, and later fills must not reach
    // the freed views.
    void forgetSections()
    {
        clocks    = nullptr;
        versionBox = nullptr;
        versionRow = nullptr;
        versionKey.clear();
        warnBox = nullptr;
        warnKey.clear();
    }

    // The versions of a profile of several that the dump folder holds: one
    // choice each, the chosen dump's lit; choosing one makes its exefs the
    // dump. Hidden for fewer than two.
    void fillVersions(const json::Value& st, const std::string& exefs, bool busy)
    {
        if (!versionBox) {
            return;
        }
        const json::Value& ch = st["dump_choices"];
        std::vector<std::string> labels, paths;
        std::string key;
        for (size_t i = 0; i < ch.size(); i++) {
            long long v = (long long)ch[i]["version"].num();
            labels.push_back(versionLabel(st["game"], v));
            paths.push_back(ch[i]["exefs"].str());
            key += paths.back() + "\n";
        }
        if (labels.size() < 2) {
            versionBox->setVisibility(brls::Visibility::GONE);
            return;
        }
        if (key != versionKey || !versionRow) {
            clear(versionBox);
            std::string folder = open;
            versionRow = new Segmented(labels, -1, [folder, paths](int i) {
                setLocal(folder, "exefs", paths[i]);
            });
            versionBox->addView(versionRow);
            versionKey = key;
        }
        // The one just chosen shows while it is saved and read again.
        std::string shown = shownChoice(open, "exefs", exefs);
        int at            = -1;
        for (size_t i = 0; i < paths.size(); i++) {
            if (paths[i] == shown) {
                at = (int)i;
            }
        }
        versionRow->setChosen(at);
        versionRow->setEnabled(!busy);
        versionBox->setVisibility(brls::Visibility::VISIBLE);
    }

    void buildGame(const Task& t, const json::Value& st)
    {
        steps.clear();
        forgetSections();
        clear(body);
        if (t.ran && !t.ok) {
            notice("This game's state could not be read", errorText(t), color::bad());
            return;
        }
        if (!st["steps"].size()) {
            notice("Reading the game…", "", color::text2());
            return;
        }
        // The steps on one line: the engine's, the handheld clocks before
        // the title, the movie pack after the shader pack, the copy last.
        // The clocks have no number: the numbers (and the list's count) are
        // the steps every game needs, the movie pack among them since
        // protocol 1.13. An older checkout's engine knows neither of them.
        warnBox = vbox();
        warnBox->setMaxWidth(STEPS_MAX_WIDTH);
        body->addView(warnBox);
        auto p = new StepsPanel();
        p->setBackgroundColor(color::panel());
        p->setBorderColor(color::line());
        p->setBorderThickness(1);
        p->setCornerRadius(RADIUS);
        p->setPadding(gap::s, gap::s, gap::s, gap::s);
        // As wide as text and its buttons read well together.
        p->setMaxWidth(STEPS_MAX_WIDTH);
        std::vector<std::pair<std::string, std::string>> order; // id, name
        bool clocksStep = st["game"]["local"].has("handheld_clocks");
        bool moviesStep = protocolMinor() >= 5;
        for (size_t i = 0; i < st["steps"].size(); i++) {
            std::string id = st["steps"][i]["id"].str();
            if (id == "nsp" && clocksStep) {
                order.push_back({ "clocks", "Handheld clocks" });
                clocksStep = false;
            }
            order.push_back({ id, stepName(id, st["steps"][i]["title"].str()) });
            if (id == "shaders" && moviesStep) {
                order.push_back({ "movies", "Movie pack" });
                moviesStep = false;
            }
        }
        if (clocksStep) {
            order.push_back({ "clocks", "Handheld clocks" });
        }
        if (moviesStep) {
            order.push_back({ "movies", "Movie pack" });
        }
        order.push_back({ "copy", stepName("copy", "") });
        int n = 0;
        for (const auto& o : order) {
            // The movie pack is needed as the shader pack is (protocol
            // 1.13): numbered.
            bool numbered = o.first != "clocks" && (o.first != "movies" || protocolMinor() >= 13);
            addStep(p, numbered ? ++n : 0, o.first, o.second);
        }
        body->addView(p);
    }

    Button* addButton(StepView& s, const std::string& label, Kind kind, std::function<void()> f)
    {
        auto b = button(label, kind, f);
        s.buttonRow->add(b);
        s.buttons.push_back(b);
        return b;
    }

    // Stops the task a step shows (`stopKey`); the shader pack build runs
    // on its own, so the engine is asked to stop it.
    static std::function<void()> stopFor(std::shared_ptr<std::string> stopKey,
                                         const std::string& folder)
    {
        return [stopKey, folder] {
            if (stopKey->rfind("watch:", 0) == 0) {
                startTask("stop:" + folder, { "job-stop", folder });
            } else {
                stopTask(*stopKey);
            }
        };
    }

    void addStep(StepsPanel* p, int n, const std::string& id, const std::string& name)
    {
        StepView s;
        s.id = id;
        auto header = hbox();
        header->setHeight(48);
        header->setPadding(0, gap::m, 0, gap::s);
        s.marker = new StepMarker(n);
        header->addView(s.marker);
        p->markers.push_back(s.marker);
        s.title = text(name, size::lead, color::text(), Face::SemiBold);
        s.title->setMarginLeft(gap::m);
        s.title->setShrink(1);
        header->addView(s.title);
        p->addView(header);

        // Under the header: the step's content, beside the rail.
        auto stepBody = new brls::Box(brls::Axis::ROW);
        stepBody->setAlignItems(brls::AlignItems::STRETCH);
        auto railRoom = new brls::Box();
        railRoom->setWidth(24);
        railRoom->setMarginLeft(gap::s);
        railRoom->setShrink(0);
        stepBody->addView(railRoom);

        s.content = vbox();
        s.content->setGrow(1);
        s.content->setShrink(1);
        s.content->setMinWidth(0);
        s.content->setMarginLeft(gap::m);
        s.content->setPadding(0, gap::m, 0, 0);
        auto top = new brls::Box(brls::Axis::ROW);
        top->setAlignItems(brls::AlignItems::FLEX_START);
        s.detail = o2n::desk::body("");
        s.detail->setGrow(1);
        s.detail->setShrink(1);
        top->addView(s.detail);
        s.content->addView(top);
        if (id == "nsp") {
            // The home-screen icon as chosen, at the top right beside the
            // title and the text (out of the flow: the gap to the buttons
            // is the same as in the other steps).
            s.icon = new brls::Image();
            s.icon->setPositionType(brls::PositionType::ABSOLUTE);
            s.icon->setPositionTop(-40);
            s.icon->setPositionRight(gap::m);
            s.icon->setWidth(64);
            s.icon->setHeight(64);
            s.icon->setCornerRadius(CONTROL_RADIUS);
            s.icon->setVisibility(brls::Visibility::INVISIBLE);
            s.content->addView(s.icon);
            s.detail->setMarginRight(64 + gap::l);
            top->setMinHeight(LINE_HEIGHT + gap::xs);
        }

        std::string folder = open;
        if (id == "modules") {
            for (int i = 0; i < 3; i++) {
                s.lines.push_back(listLine(" "));
                s.content->addView(s.lines.back().box);
            }
            s.lines[0].button = button("Copy to the console", Kind::Secondary, [this, folder] {
                const json::Value& st = task("state:" + folder).result;
                if (needsConnection(st)) {
                    goTo(Screen::Console);
                    return;
                }
                copyFroms()[folder] = "modules";
                if (copyState(st).known) {
                    copyChanged(folder);
                } else {
                    copyAll(folder); // an engine from before the copy record
                }
            });
            s.lines[2].button = button("Fetch the modules", Kind::Secondary, [folder] {
                startTask("pull:" + folder + ":modules", { "pull", folder, "modules" },
                          thenRefresh(folder));
            });
            for (int i : { 0, 2 }) {
                s.lines[i].button->setMarginLeft(gap::l);
                s.lines[i].box->addView(s.lines[i].button);
                s.lines[i].stop = button("Stop", Kind::Danger, stopFor(s.stopKey, folder));
                s.lines[i].stop->setMarginLeft(gap::l);
                s.lines[i].stop->setVisibility(brls::Visibility::GONE);
                s.lines[i].box->addView(s.lines[i].stop);
            }
            // Every line as tall as a button, whether it has one or not.
            for (auto& l : s.lines) {
                l.box->setMinHeight(CONTROL_HEIGHT);
                l.box->setAlignItems(brls::AlignItems::CENTER);
                l.mark->setMarginTop(0);
            }
            s.lines[0].box->setMarginTop(gap::m);
        }
        if (id == "copy") {
            s.parts = vbox();
            s.parts->setMarginTop(gap::m);
            s.content->addView(s.parts);
        }
        if (id == "dump") {
            s.field = pathField(
                dumpFolders() ? "Your dump's folder" : "The exefs folder of your dump",
                [this](std::function<void(const std::string&)> done) {
                    // Opens where the dump chosen now is.
                    const json::Value& game = task("state:" + open).result["game"];
                    std::string root        = game["dump_root"].str();
                    std::string at          = root.empty() ? game["local"]["exefs"].str() : root;
                    pickFolder(dumpFolders() ? "Your dump's folder" : "Your dump's exefs folder", at,
                               done);
                },
                [folder](const std::string& p) { pickedDump(folder, p); });
            s.field.box->setMarginTop(gap::m);
            s.content->addView(s.field.box);
            versionBox = hbox();
            versionBox->setAlignSelf(brls::AlignSelf::FLEX_START);
            versionBox->setMarginTop(gap::s);
            versionBox->setVisibility(brls::Visibility::GONE);
            s.content->addView(versionBox);
            s.task     = "set:" + folder + ":exefs";
            s.busyText = "Checking the dump…";
        }
        if (id == "clocks") {
            // One choice per game, in local.ini; the copy takes it to the
            // console in the game's game.ini.
            // "System Default" is the retail clocks (retail, the default);
            // the system's own clocks (system) are no choice here.
            clocks = new Segmented({ "System Default", "Default RAM 1600" },
                                   0, [folder](int i) {
                                       setLocal(folder, "handheld_clocks",
                                                i == 0 ? "retail" : clockIds()[i]);
                                   });
            clocks->setAlignSelf(brls::AlignSelf::FLEX_START);
            clocks->setMarginTop(gap::xs);
            s.content->addView(clocks);
            s.task = "set:" + folder + ":handheld_clocks";
        }
        // The buttons on one grid (all one width): first a slot for the
        // main action, which Open Setup (Open Console) takes while the step
        // needs setup and Stop while its task runs; then the other actions,
        // the optional ones last. The row keeps the room of its cells, so
        // nothing below moves when a button shows or hides.
        bool nups   = id == "dump" && protocolMinor() >= 7;
        int cells   = id == "nsp" || id == "shaders" ? 4
                      : id == "dump"                 ? (nups ? 3 : 1)
                      : id == "clocks"               ? 0
                                                     : 2;
        s.buttonRow = new ButtonRow(cells);
        s.buttonRow->setMarginTop(gap::m);
        s.stop = button("Stop", Kind::Danger, stopFor(s.stopKey, folder));
        s.stop->setVisibility(brls::Visibility::GONE);
        s.buttonRow->add(s.stop);
        bool console = id == "copy";
        s.setup = button(console ? "Open Console" : "Open Setup", Kind::Secondary,
                         [console] { goTo(console ? Screen::Console : Screen::Setup); });
        s.buttonRow->add(s.setup);
        if (id == "nsp") {
            addButton(s, "Build the title", Kind::Primary, [folder] {
                startTask("nsp:" + folder, { "build-nsp", folder }, thenRefresh(folder));
            });
            addButton(s, "Choose an icon…", Kind::Secondary, [this, folder] {
                // Opens where the icon chosen now is; for one the app made,
                // at the dump's folder (where a dump's own icon often is).
                const json::Value& game = task("state:" + open).result["game"];
                std::string at          = game["local"]["icon"].str();
                if (at.empty() || at.rfind(iconDir(), 0) == 0) {
                    at = game["dump_root"].str();
                    if (at.empty()) {
                        at = game["local"]["exefs"].str();
                    }
                }
                pickFile("The home-screen icon", at,
                         { "Picture", "*.jpg *.jpeg *.png *.bmp *.gif *.psd *.JPG *.JPEG *.PNG *.BMP "
                                      "*.GIF *.PSD" },
                         [folder](const std::string& p) { pickedIcon(folder, p); });
            });
            s.remove = button("Remove the icon", Kind::Secondary,
                              [folder] { setLocal(folder, "icon", ""); });
            s.buttonRow->add(s.remove);
            s.task     = "nsp:" + folder;
            s.busyText = "Building the title…";
        } else if (nups) {
            addButton(s, "Extract a NUP…", Kind::Secondary, [this, folder] {
                // Where the last NUP was, else next to the dump.
                const std::string& last = lastNups()[folder].nup;
                std::string at = dirName(last.empty()
                                             ? task("state:" + open).result["game"]["local"]["exefs"].str()
                                             : last);
                pickFile("Your dump's NUP file", at, { "NUP file", "*.nup" },
                         [folder](const std::string& p) {
                             if (!p.empty()) {
                                 extractNup(folder, p, "");
                             }
                         });
            });
            // After a stop it goes on; after a failure another folder may
            // help (no room, one there, or one that cannot be written).
            addButton(s, "Extract to…", Kind::Secondary, [folder] {
                NupRun last = lastNups()[folder];
                if (last.nup.empty()) {
                    return;
                }
                if (nupStopped(folder)) {
                    extractNup(folder, last.nup, last.parent);
                    return;
                }
                pickFolder("Where to extract the NUP", dirName(last.nup), [folder, last](const std::string& p) {
                    if (!p.empty()) {
                        extractNup(folder, last.nup, p);
                    }
                });
            });
        } else if (id == "modules") {
            addButton(s, "Fetch again", Kind::Secondary, [folder] {
                startTask("pull:" + folder + ":modules", { "pull", folder, "modules" },
                          thenRefresh(folder));
            });
            s.task     = "pull:" + folder + ":modules";
            s.busyText = "Fetching the modules…";
        } else if (id == "shaders") {
            addButton(s, "Build the pack", Kind::Primary, [folder] { buildShaders(folder); });
            addButton(s, "Choose a pack…", Kind::Secondary, [this, folder] {
                const json::Value& st = task("state:" + open).result;
                std::string at        = st["game"]["local"]["shader_pack"].str();
                pickFile("The game's shader pack", at.empty() ? st["work"].str() : at,
                         { "Shader pack", "*.pack" },
                         [folder](const std::string& p) { pickedLocal(folder, "shader_pack", p); });
            });
            // Where the pack is built: a roomy drive.
            s.work = button("Change the work folder…", Kind::Secondary, [folder] {
                std::string at = settings().work.empty()
                                     ? dirName(task("state:" + folder).result["work"].str())
                                     : settings().work;
                pickFolder("Where shader packs are built", at, [folder](const std::string& p) {
                    if (!p.empty()) {
                        settings().work = p;
                        saveSettings();
                        refreshDoctor();
                        refreshGame(folder);
                    }
                });
            });
            s.buttonRow->add(s.work);
            s.task     = "watch:" + folder;
            s.busyText = "Building…";
        } else if (id == "movies") {
            addButton(s, "Re-encode movies", Kind::Secondary, [folder] {
                startTask("movies:" + folder, { "movies", folder }, thenRefresh(folder));
            });
            s.task = "movies:" + folder;
        } else if (id == "copy") {
            addButton(s, "Copy what changed", Kind::Primary, [this, folder] {
                copyFroms()[folder] = "copy";
                copyChanged(folder);
            });
            addButton(s, "Copy everything again", Kind::Secondary, [this, folder] {
                copyFroms()[folder] = "copy";
                copyAll(folder);
            });
            s.task     = "push:" + folder;
            s.busyText = "Copying…";
        }
        auto showPath = s.showPath;
        s.show = button(id == "shaders" ? "Show the work folder" : "Show in folder", Kind::Secondary,
                        [showPath] { openFolder(*showPath); });
        s.buttonRow->add(s.show);
        if (cells == 0) {
            s.buttonRow->setVisibility(brls::Visibility::GONE);
        }
        s.content->addView(s.buttonRow);
        // Progress, then the result: two lines that are always there (a
        // copy's note says what to do on the console, a pack's path is
        // long). They also part each step from the next by the same room.
        s.status = new StatusLine(2);
        s.status->setMarginTop(gap::s);
        s.content->addView(s.status);
        // A failure under it (it pushes only the steps below).
        s.error = new Problem();
        s.error->setMarginTop(gap::s);
        s.error->setMarginBottom(gap::l);
        s.content->addView(s.error);
        stepBody->addView(s.content);
        p->addView(stepBody);
        steps.push_back(s);
    }

    // The task a step shows: its own, or for copying whichever part runs.
    std::string stepTask(const StepView& s, const json::Value& st)
    {
        // A path chosen on this step (the icon, a pack) that was refused
        // shows until the step's own task ends again.
        // The step's own task, while it runs, comes first (its last end is
        // older than the refused path's).
        std::vector<std::string> paths;
        if (s.id == "nsp") {
            paths = { "icon" };
        } else if (s.id == "shaders") {
            paths = { "shader_pack" };
        }
        bool choice = false;
        for (const auto& path : paths) {
            std::string set = "set:" + open + ":" + path;
            const Task& t   = task(set);
            bool refused    = t.ran && !t.ok && t.finished > task(s.task).finished;
            if (!running(s.task) &&
                (choice ? refused && !running(set) : running(set) || refused)) {
                return set;
            }
        }
        if (s.id == "shaders") {
            // Starting (a moment), then following the build; a refused
            // start shows until the next follow ends.
            std::string start = "shaders:" + open;
            const Task& t     = task(start);
            return running(start) || (t.ran && !t.ok && t.finished > task(s.task).finished)
                       ? start
                       : s.task;
        }
        if (s.id == "modules") {
            std::vector<std::string> keys = { s.task };
            if (copyInModules(st)) {
                for (const auto& k : copyKeys(open)) {
                    keys.push_back(k);
                }
            }
            return latest(keys);
        }
        if (s.id == "copy") {
            // A removal from the console shows here too.
            std::vector<std::string> keys = copyKeys(open);
            keys.push_back("remove:" + open);
            return latest(keys);
        }
        if (s.id == "dump") {
            return latest({ s.task, "nup:" + open });
        }
        return s.task;
    }

    static void showIf(brls::View* v, bool on)
    {
        v->setVisibility(on ? brls::Visibility::VISIBLE : brls::Visibility::GONE);
    }

    // After a copy: what to do on the console.
    std::string copiedText(const std::string& key, const std::string& nsp)
    {
        const json::Value& r = task(key).result;
        if (r.has("pushed") && r["pushed"].size() == 0) {
            return "Nothing to copy.";
        }
        // Copy everything ends with the game data; the title went with the
        // game just before.
        const json::Value& g = task(copyKeys(open)[1]).result;
        bool chain = key == copyKeys(open)[2];
        std::string s = "Copied.";
        if (r["reinstall"].truthy() || (chain && g["reinstall"].truthy())) {
            bool first = r["first_title"].truthy() || (chain && g["first_title"].truthy());
            s += " Install " + nsp + (first ? "" : " again") +
                 " on the console (from /switch/ounce2nx/install).";
        }
        if (r["icon_changed"].truthy() || (chain && g["icon_changed"].truthy())) {
            s += " Icon changed: empty the icon cache (settings app, System), then restart the "
                 "console.";
        }
        return s;
    }

    static std::string removedText(const Task& t)
    {
        if (t.result["removed"].size() == 0) {
            return "None of these were on the console.";
        }
        return t.result["title_note"].truthy() ? "Uninstalled from the console."
                                               : "Removed from the console.";
    }

    void fillStep(StepView& s, const json::Value& st, bool isNow)
    {
        const json::Value* step = findStep(st, s.id);
        std::string key         = stepTask(s, st);
        const Task& t           = task(key);
        // The copy shows on the modules step while the game never ran (a
        // removal from the console on the copy step all the same).
        bool hidden = s.id == "copy" && copyInModules(st) && key.rfind("remove:", 0) != 0;
        // Saving a choice is no work to show: the choice shows at once.
        bool busy = t.running && !hidden && s.id != "clocks";
        // A stop asked for is no failure (the shader step says it stopped).
        bool stopped = t.ran && !t.ok && !busy && !hidden && t.code == "stopped";
        bool failed  = t.ran && !t.ok && !busy && !hidden && t.code != "job_stopped" && !stopped;
        std::string status = step ? (*step)["status"].str() : "";
        bool done = status == "done";
        bool blocked = status == "blocked";
        // A step done before whose tools are gone since (a keyset moved):
        // building it again waits, and says for what.
        bool rebuildBlocked = done && step && (*step)["needs"].size() > 0;
        bool card = cardBusy(); // one card task at a time
        std::string detail, note, showPath;
        NVGcolor noteColor = color::ok();
        std::string waits;   // a passing wait, in the status line ("SD card busy.")
        std::string warning; // after the progress ("Little free space.")
        const json::Value& local = st["game"]["local"];
        std::string nsp = st["game"]["name"].str(open) + ".nsp";
        CopyState copy  = copyState(st);
        // A built title is enough for a copy (a new title or game.ini
        // needs no dump); the first start needs the dump as well.
        bool canCopy    = stepDone(st, "nsp");
        bool canStart   = canCopy && stepDone(st, "dump");
        bool noConsole  = needsConnection(st);
        // The page's one primary button: the step to do now (for a step
        // that needs setup first, going there).
        int primary = isNow && !done && !blocked ? 0 : -1;
        bool ready  = false; // the movie pack: can run now
        // Which of the step's buttons show, set once at the end (a change
        // lays the page out again; the first slot is shared, below).
        std::vector<bool> want(s.buttons.size(), true);

        if (s.id == "copy") {
            done    = copy.all;
            blocked = noConsole;
            primary = isNow && !done && !blocked ? 0 : -1;
            if (!copy.known) {
                detail = "This checkout does not record copies.";
            } else if (!canCopy && !copy.any && !copy.sendable) {
                detail = "After the title.";
            } else if (!canCopy && copy.any) {
                // What changed can go; all of it waits (the dim button).
                detail = "Copying everything needs the title.";
            } else if (canCopy && !stepDone(st, "dump")) {
                detail = "Code and data need the dump.";
            }
            std::string lack;
            for (size_t i = 0; i < st["warnings"].size(); i++) {
                std::string id = st["warnings"][i]["id"].str();
                std::string what = id == "shaders" ? "the shader pack" : id == "movies" ? "the movie pack" : id;
                lack += (lack.empty() ? "" : " and ") + what;
            }
            if (!lack.empty()) {
                detail += std::string(detail.empty() ? "" : "\n") + "Without " + lack +
                          " the game does not run right.";
            }
            if (noConsole) {
                detail += std::string(detail.empty() ? "" : "\n") + "Needs the console connection.";
            } else if (card && !busy) {
                waits = "SD card busy.";
            }
            fillParts(s, st);
            s.buttons[0]->setLabel(copy.any ? "Copy what changed" : "Copy to the console");
            // A new pack or game.ini can go without a title. With
            // everything copied it stays on: another SD card gets it all
            // (the engine finds out), the same one hears "Nothing to copy."
            enable(s.buttons[0], (canCopy || copy.sendable > 0 || copy.any) && copy.known &&
                                     !card && !noConsole);
            enable(s.buttons[1], canStart && !card && !noConsole); // all of it needs the dump
            want[0] = copy.known;
            want[1] = copy.any || !copy.known;
            if (!copy.known) {
                s.buttons[1]->setLabel("Copy to the console");
                primary = isNow && !blocked ? 1 : -1;
            }
            if (t.ran && t.ok && !busy && !hidden) {
                note = key.rfind("remove:", 0) == 0 ? removedText(t) : copiedText(key, nsp);
            }
        } else if (s.id == "clocks") {
            done          = true; // a choice is always in effect, the default too
            std::string v = shownChoice(open, "handheld_clocks", local["handheld_clocks"].str());
            if (clocks) {
                // A value typed into local.ini by hand (system): none lit.
                clocks->setChosen(v == "memory_1600" ? 1 : v == "system" ? -1 : 0);
            }
        } else if (s.id == "movies") {
            // Checked: all in the pack, or none needs it; an engine before
            // the check: a pack chosen.
            done  = st.has("movies") ? moviesDone(st) : !local["movie_pack"].str().empty();
            ready = fillMovies(s, st, t, busy, failed, stopped, note, noteColor, showPath);
        } else if (step) {
            detail = tidy((*step)["detail"].str());
            if (s.id == "dump") {
                std::string exefs = local["exefs"].str();
                std::string root  = dumpFolders() ? st["game"]["dump_root"].str() : "";
                // An extraction's dump shows at once, before the state is read again.
                const Task& nt = task("nup:" + open);
                if (nt.ran && nt.ok && nt.finished > task("state:" + open).finished &&
                    nt.result.has("exefs")) {
                    exefs = nt.result["exefs"].str();
                    root  = dumpFolders() ? nt.result["root"].str() : "";
                }
                // A profile of several versions: the dump (and with it the
                // version) waits while the game's work reads it, so a copy
                // or a pack is all of one version and its step shows it.
                bool held = st["game"]["several_versions"].truthy() && dumpInUse(open);
                bool wait = busy || held;
                if (s.field.field) {
                    // The dump folder, or an exefs that is in none.
                    s.field.field->setText(root.empty() ? exefs : root);
                    s.field.field->setEnabled(!held);
                    enable(s.field.browse, !wait);
                }
                fillVersions(st, exefs, wait);
                if (done && root.empty()) {
                    detail   = "The exefs folder of your dump; its romfs folder is next to it.";
                    showPath = dirName(exefs);
                } else if (done) {
                    // base/exefs or updates/<version>/exefs of the dump folder.
                    std::string ver = baseName(dirName(exefs));
                    bool digits = !ver.empty() && ver.find_first_not_of("0123456789") == std::string::npos;
                    detail = (ver == "base"   ? std::string("The base game")
                              : digits && ver.size() <= 18 ? versionLabel(st["game"], std::stoll(ver))
                                              : "Update " + ver) +
                             " from your dump's folder.";
                    showPath = root;
                }
                // Browse is the step's primary action; a NUP is the other way.
                primary = -1;
                if (s.buttons.size() >= 2) {
                    enable(s.buttons[0], !wait);
                    enable(s.buttons[1], !wait);
                    bool nup = key.rfind("nup:", 0) == 0;
                    const std::string& code = t.code;
                    bool known  = !lastNups()[open].nup.empty();
                    bool goOn   = nup && stopped && known;
                    s.buttons[1]->setLabel(goOn ? "Continue" : "Extract to…");
                    want[1] = goOn || (nup && failed && known &&
                                       (code == "no_room" || code == "exists" ||
                                        code == "no_write" || code == "io"));
                    if (nup && t.ran && t.ok && !busy) {
                        note = "Extracted.";
                    }
                }
            } else if (s.id == "nsp") {
                std::string icon = local["icon"].str();
                // Building Ounce2NX itself rewrites the runtime the title holds.
                bool building = task("build-app").running;
                enable(s.buttons[0], !busy && !blocked && !rebuildBlocked && !building); // no dump needed
                if (building) {
                    waits = "Waits while Ounce2NX itself is being built under Setup.";
                }
                enable(s.buttons[1], !busy); // an icon needs no tools
                s.buttons[0]->setLabel(done ? "Build again" : "Build the title");
                s.buttons[1]->setLabel(icon.empty() ? "Choose an icon…" : "Change the icon…");
                showIf(s.remove, !icon.empty());
                enable(s.remove, !busy);
                if (done) {
                    showPath = dirName(st["nsp"].str());
                }
                showIcon(s, icon);
            } else if (s.id == "modules") {
                fillModules(s, st, isNow, done, busy, card, canStart, noConsole, copy, nsp,
                            busy && key.rfind("push:", 0) == 0);
                if (done) {
                    showPath = (*step)["detail"].str();
                }
                // While the game never ran, the actions are on the lines.
                primary = -1;
                want[0] = done;
                enable(s.buttons[0], !card && !noConsole);
                if (done && noConsole) {
                    detail += "\nNeeds the console connection.";
                }
                if (t.ran && t.ok && !busy && key == s.task) {
                    long long n = (long long)t.result["count"].num();
                    note = "Fetched " + std::to_string(n) + (n == 1 ? " module." : " modules.");
                } else if (t.ran && t.ok && !busy) {
                    note = copiedText(key, nsp);
                }
            } else if (s.id == "shaders") {
                fillShaders(s, st, *step, done, blocked || rebuildBlocked, busy, detail, showPath,
                            waits, warning);
                if (primary == 0 && (*step)["waits"].size() > 0) {
                    primary = -1;
                }
            }
            if (blocked || rebuildBlocked) {
                std::string needs;
                for (size_t i = 0; i < (*step)["needs"].size(); i++) {
                    needs += (needs.empty() ? "" : ", ") + (*step)["needs"][i].str();
                }
                detail += (rebuildBlocked ? "\nNeeds " + needs + " (Setup)."
                                          : "\nNeeds from Setup first: " + needs + ".");
            }
        }

        s.marker->set(busy ? Mark::Busy : failed ? Mark::Problem : done ? Mark::Done
                      : isNow ? Mark::Now : Mark::Later);
        // The movie pack is lit once it can run.
        bool lit = done || isNow || (s.id == "movies" && ready);
        s.title->setTextColor(lit ? color::text() : color::text2());

        s.detail->setText(detail);
        showIf(s.detail, !detail.empty());
        // A failure stays while the step runs again, until its result: the
        // steps below do not jump up and down.
        if (!busy) {
            s.error->set(failed ? &t : nullptr);
        }
        if (stopped && note.empty()) {
            note      = "Stopped.";
            noteColor = color::text2();
        }
        if (s.id == "shaders" && busy) {
            // A stop the engine could not do (the build goes on).
            const Task& stp = task("stop:" + open);
            if (stp.ran && !stp.ok && !stp.running &&
                stp.finished > task("shaders:" + open).finished) {
                note      = errorText(stp);
                noteColor = color::bad();
            }
        }
        if (busy && note.empty()) {
            std::string p = t.text.empty() && t.total <= 0 ? s.busyText : progressText(t);
            s.status->setProgress(progressFraction(t), (p.empty() ? progressText(t) : p) + warning);
        } else if (note.empty() && !waits.empty()) {
            s.status->setText(waits, color::text2());
        } else {
            s.status->setText(note, noteColor);
        }

        for (size_t i = 0; i < s.buttons.size(); i++) {
            // While the step runs its buttons stay where they are, waiting.
            s.buttons[i]->setKind((int)i == primary ? Kind::Primary : Kind::Secondary);
            if (busy) {
                enable(s.buttons[i], false);
            }
        }
        s.setup->setKind(isNow && blocked ? Kind::Primary : Kind::Secondary);
        if (s.field.browse) {
            s.field.browse->setKind(isNow && !done ? Kind::Primary : Kind::Secondary);
        }
        *s.showPath = showPath;
        showIf(s.show, !showPath.empty());
        // Not while a pack build is starting: stopping the starter would
        // leave the build itself running.
        bool canStop = busy && (s.id != "dump" || key.rfind("nup:", 0) == 0) &&
                       key.rfind("set:", 0) != 0 && key.rfind("shaders:", 0) != 0;
        bool onLines = s.id == "modules" && !done; // the first start: Stop on its line
        // The first slot: Stop while the step's task runs, else Open Setup
        // while it needs setup, else the main action (one width: nothing
        // moves).
        bool stops = canStop && !onLines;
        showIf(s.stop, stops);
        showIf(s.setup, blocked && !stops);
        if ((blocked || stops) && !onLines) {
            for (size_t i = 0; i < want.size(); i++) {
                if (want[i]) {
                    want[i] = false;
                    break;
                }
            }
        }
        for (size_t i = 0; i < want.size(); i++) {
            showIf(s.buttons[i], want[i]);
        }
        if (onLines) {
            // The copy runs on the first line, the fetch on the third.
            for (int i : { 0, 2 }) {
                ListLine& l = s.lines[i];
                bool runs   = canStop && key.rfind(i == 0 ? "push:" : "pull:", 0) == 0;
                bool was    = l.stop->getVisibility() == brls::Visibility::VISIBLE;
                if (i == 2) {
                    showIf(l.button, !runs); // the first line's: fillModules
                }
                showIf(l.stop, runs);
                if (runs != was) {
                    (runs ? (Pressable*)l.stop : l.button)->hold(0.4);
                }
            }
        }
        // A button new in the first slot waits a moment for clicks.
        Pressable* first = nullptr;
        for (auto* v : s.buttonRow->getChildren()) {
            if (v->getVisibility() == brls::Visibility::VISIBLE) {
                first = dynamic_cast<Pressable*>(v);
                break;
            }
        }
        if (first && first != s.first) {
            if (s.first) {
                first->hold(0.4);
            }
            s.first = first;
        }
        // Focus on a button that went away goes to the one in its place
        // (Enter on Start: then Stop), not off the page with the next Tab.
        brls::View* focus = brls::Application::getCurrentFocus();
        auto refocus      = [focus](brls::View* gone, brls::View* to) {
            if (focus == gone && to && gone->getVisibility() == brls::Visibility::GONE &&
                to->getVisibility() == brls::Visibility::VISIBLE) {
                brls::Application::giveFocus(to);
            }
        };
        for (auto* v : s.buttonRow->getChildren()) {
            refocus(v, first);
        }
        if (s.lines.size() == 3) {
            for (int i : { 0, 2 }) {
                ListLine& l = s.lines[i];
                // After a copy the first line's button may stay hidden: then
                // the fetch on the third line is next.
                brls::View* back = l.button->getVisibility() == brls::Visibility::VISIBLE
                                       ? (brls::View*)l.button
                                       : (brls::View*)s.lines[2].button;
                refocus(l.button, onLines ? (brls::View*)l.stop : first);
                refocus(l.stop, onLines ? back : first);
            }
        }
        bool stopping = s.id == "shaders" && running("stop:" + open);
        enable(s.stop, !stopping);
        s.stop->setLabel(stopping ? "Stopping…" : "Stop");
        // The row keeps its room (ButtonRow); not the modules step's while
        // its lines, with their own buttons, take the place.
        s.buttonRow->setVisibility(s.id == "clocks" || onLines ? brls::Visibility::GONE
                                                               : brls::Visibility::VISIBLE);
        *s.stopKey = key;
    }

    // The NSP step's icon preview, read again when the file changes.
    void showIcon(StepView& s, const std::string& path)
    {
        // Its place stays while there is none: the text beside it keeps
        // its width.
        loadIcon(s.icon, path, s.iconFor);
    }

    // The game's first start, for its modules: copy, run it on the console,
    // fetch what it saved.
    // copying: the copy runs (its Stop takes the copy button's place).
    void fillModules(StepView& s, const json::Value& st, bool isNow, bool done, bool busy,
                     bool card, bool canCopy, bool noConsole, const CopyState& copy,
                     const std::string& nsp, bool copying)
    {
        for (auto& l : s.lines) {
            showIf(l.box, !done);
        }
        if (done) {
            return;
        }
        ListLine& c = s.lines[0];
        ListLine& r = s.lines[1];
        ListLine& f = s.lines[2];
        bool copied = copy.known && copy.game;
        c.label->setText("Copy the game to the console.");
        r.label->setText("On the console: install " + nsp +
                         " (/switch/ounce2nx/install), start the game, wait a minute.");
        f.label->setText("Fetch the modules the game saved.");
        markLine(c, copied, isNow && !copied);
        markLine(r, false, isNow && copied);
        markLine(f, false, false);
        std::string cs = copied              ? "Copied"
                         : !canCopy          ? "After the dump and the title"
                         : noConsole         ? "Set up the connection first"
                         : copy.stale.size() ? "Changed since the copy"
                                             : "";
        lineState(c, cs, copied ? color::ok() : color::text3());
        c.button->setLabel(noConsole ? "Open Console" : copied ? "Copy again" : "Copy to the console");
        c.button->setKind(isNow && !copied && canCopy ? Kind::Primary : Kind::Secondary);
        enable(c.button, canCopy && (noConsole || (!card && !busy)));
        c.button->setVisibility(copying ? brls::Visibility::GONE
                                : !copied || copy.stale.size() > 0 || !copy.known
                                    ? brls::Visibility::VISIBLE
                                    : brls::Visibility::INVISIBLE);
        f.button->setKind(isNow && copied ? Kind::Primary : Kind::Secondary);
        enable(f.button, !card && !noConsole && !busy && stepDone(st, "dump"));
    }

    // passing: a wait for the status line; warning: said after the progress.
    void fillShaders(StepView& s, const json::Value& st, const json::Value& step, bool done,
                     bool blocked, bool busy, std::string& detail, std::string& showPath,
                     std::string& passing, std::string& warning)
    {
        int failedShaders = (int)step["failed"].num();
        const json::Value& job = st["job"];
        std::string js         = job["state"].str();
        const Task& watch      = task(s.task);
        std::string work       = tidy(st["work"].str());
        bool waits             = step["waits"].size() > 0;
        s.buttons[0]->setLabel(js == "stopped" || js == "failed" ? "Continue"
                               : done                           ? "Build again"
                                                                : "Build the pack");
        enable(s.buttons[0], !busy && !blocked && !waits);
        enable(s.buttons[1], !busy); // a ready pack needs no tools
        if (!js.empty()) {
            showPath = st["work"].str();
        }
        // The lines here stay while a build runs (it would move the steps
        // below); what is only true for a while goes to the status line.
        if (waits && !done) {
            detail += "\nNeeds the game's modules.";
        }
        if (!busy && js == "stopped") {
            passing = "Stopped.";
        } else if (!busy && js == "failed" && !watch.ran) {
            detail += "\nThe last build stopped: " + tidy(job["error"].str());
        }
        if (job["skipped"].num() > 0) {
            detail += "\n" + std::to_string((long long)job["skipped"].num()) +
                      " skipped while finding shaders (" + work + "/extract/summary.txt).";
        }
        // The work folder: the extraction and the build; the pack goes
        // there too, or into the output folder (Setup).
        std::string target = st["pack_target"].str();
        detail += "\nWork folder: " + work;
        std::string current = st["game"]["local"]["shader_pack"].str();
        if (!target.empty() && tidy(dirName(target)) != work && tidy(target) != tidy(current)) {
            detail += "\nA new pack is written to " + tidy(target) + ".";
        }
        enable(s.work, !busy);
        if (done && failedShaders > 0 && !busy) {
            bool one = failedShaders == 1;
            detail += "\n" + std::to_string(failedShaders) + (one ? " shader" : " shaders") +
                      " failed (" + work + "/build/failed.txt).";
        }
        // Found when the build starts: said after its progress.
        const Task& start = task("shaders:" + open);
        if (start.ok && start.result["low_space"].truthy() && busy) {
            warning += " Little free space.";
        }
        if (start.ok && start.result["low_memory"].truthy() && busy) {
            warning += " Less than 16 GB of memory.";
        }
    }

    // The copy step's list: each part and whether the card has it as here.
    void fillParts(StepView& s, const json::Value& st)
    {
        const json::Value& parts = st["copy"]["parts"];
        std::string ids;
        for (size_t i = 0; i < parts.size(); i++) {
            ids += parts[i]["id"].str() + ",";
        }
        if (ids != s.partsFor) {
            s.partsFor = ids;
            clear(s.parts);
            s.partLines.clear();
            for (size_t i = 0; i < parts.size(); i++) {
                s.partLines.push_back(listLine(parts[i]["title"].str()));
                s.parts->addView(s.partLines.back().box);
            }
            if (!s.partLines.empty()) {
                s.partLines[0].box->setMarginTop(0); // the list's own gap is above it
            }
        }
        for (size_t i = 0; i < parts.size() && i < s.partLines.size(); i++) {
            ListLine& l      = s.partLines[i];
            std::string stat = parts[i]["status"].str();
            std::string id   = parts[i]["id"].str();
            std::string say;
            NVGcolor c = color::text3();
            if (stat == "copied") {
                say = "Copied " + whenText(parts[i]["time"].num());
                c    = color::ok();
                l.mark->setIcon(glyph::CHECK, color::ok());
            } else if (stat == "changed" || stat == "removed") {
                say = stat == "changed" ? "Changed since the copy" : "Removed since the copy";
                c    = color::warn();
                l.mark->setIcon(glyph::WARN, color::warn());
            } else {
                bool dumpSet = !st["game"]["local"]["exefs"].str().empty();
                say = stat == "never"   ? "Not copied yet"
                       : id == "title"   ? "Not built yet"
                       : id == "ini"     ? "The profile cannot be read"
                       : dumpSet         ? "Dump not found"
                                         : "No dump chosen";
                l.mark->setIcon(glyph::TODO, color::text3());
            }
            l.label->setTextColor(stat == "missing" ? color::text2() : color::text());
            lineState(l, say, c);
        }
        showIf(s.parts, parts.size() > 0);
    }
};

} // namespace

brls::View* makeGamesTab()
{
    return new GamesTab();
}

void gamesShowList()
{
    if (g_live) {
        g_live->showList();
    }
}

void gamesChanged()
{
    if (g_live) {
        g_live->listChanged();
    }
}

void gamesForget()
{
    g_shown.clear();
    gamesShowList();
}
} // namespace o2n::gui
