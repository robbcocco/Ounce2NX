// Settings: how shader packs are built (threads, memory for compiles, the
// better of two versions of each shader, what a rebuild writes). Each value
// goes to the engine as it starts a build (O2N_SHADER_JOBS,
// O2N_SHADER_MEM_GIB, O2N_SHADER_BEST_OF_TWO, O2N_SHADER_FIX_PACK); empty
// means the builder's default.
#include <algorithm>
#include <string>
#include <thread>

#include "desk.hpp"
#include "engine.hpp"
#include "screens.hpp"
#include "widgets.hpp"

namespace o2n::gui
{
namespace
{
using namespace o2n::desk;

const float LABEL_W = 112;

brls::Box* formRow(const std::string& label, brls::View* v)
{
    auto r = hbox();
    r->setMarginTop(gap::m);
    auto l = text(label, size::body, color::text2());
    l->setWidth(LABEL_W);
    l->setShrink(0);
    r->addView(l);
    r->addView(v);
    return r;
}

int cpuThreads()
{
    return std::max(1, (int)std::thread::hardware_concurrency());
}

// The builder's default (o2n_shbuild.py default_jobs): every thread but two.
int defaultThreads()
{
    return std::max(1, cpuThreads() - 2);
}

// A whole number from lo to hi, else -1.
int number(const std::string& v, int lo, int hi)
{
    if (v.empty() || v.size() > 6 ||
        !std::all_of(v.begin(), v.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return -1;
    }
    int n = std::stoi(v);
    return n >= lo && n <= hi ? n : -1;
}

class SettingsTab : public brls::Box
{
  public:
    SettingsTab()
        : Box(brls::Axis::COLUMN)
    {
        Page p = page();
        p.root->setGrow(1);
        addView(p.root);
        pageHead(p.header, "Settings");

        auto t = heading("Shader packs");
        t->setMarginBottom(gap::m);
        p.column->addView(t);
        auto c = panel();

        int most = cpuThreads();
        threads  = numberRow(c, "Threads", std::to_string(defaultThreads()), "", &settings().threads,
                             1, most, "1 to " + std::to_string(most));
        memory   = numberRow(c, "Memory", "Auto", "GiB", &settings().memory, 1, 4096, "Whole GiB");

        bestOfTwo = new Segmented({ "On", "Off" }, settings().bestOfTwo == "on" ? 0 : 1, [](int i) {
            settings().bestOfTwo = i == 0 ? "on" : "";
            saveSettings();
        });
        c->addView(formRow("Best of two", bestOfTwo));

        // Full pack: a rebuild writes the whole pack again (less room on the
        // card, a longer copy). Fix pack: only the changed shaders, in a
        // file beside the pack that alone is copied.
        rebuilds = new Segmented({ "Full pack", "Fix pack" }, settings().fixPack == "on" ? 1 : 0,
                                 [](int i) {
                                     settings().fixPack = i == 1 ? "on" : "";
                                     saveSettings();
                                 });
        c->addView(formRow("Rebuilds", rebuilds));
        p.column->addView(c);

        // Games whose profile is still being made: hidden from the Games
        // list unless asked for.
        auto g = heading("Games");
        g->setMarginTop(gap::xl);
        g->setMarginBottom(gap::m);
        p.column->addView(g);
        auto gp = panel();
        experimental = new Segmented({ "Hidden", "Shown" }, settings().experimental == "off" ? 0 : 1,
                                     [](int i) {
                                         settings().experimental = i == 1 ? "on" : "off";
                                         saveSettings();
                                         gamesChanged();
                                     });
        auto er = formRow("Experimental", experimental);
        er->setMarginTop(0);
        gp->addView(er);
        p.column->addView(gp);
    }

  private:
    TextField* threads;
    TextField* memory;
    Segmented* bestOfTwo;
    Segmented* rebuilds;
    Segmented* experimental;

    // A row with a number field (empty: the default the placeholder shows),
    // an optional unit, and beside them what a refused value should be.
    TextField* numberRow(brls::Box* panel, const std::string& label, const std::string& placeholder,
                         const std::string& unit, std::string* value, int lo, int hi,
                         const std::string& rule)
    {
        auto f = new TextField(placeholder);
        f->setGrow(0);
        f->setWidth(120);
        f->setText(*value);
        auto row = hbox();
        row->addView(f);
        if (!unit.empty()) {
            auto u = text(unit, size::body, color::text2());
            u->setMarginLeft(gap::s);
            u->setShrink(0);
            row->addView(u);
        }
        auto why = text("", size::body, color::bad());
        why->setMarginLeft(gap::m);
        why->setShrink(0);
        row->addView(why);
        f->onCommit([f, why, value, lo, hi, rule](const std::string& v) {
            if (!v.empty() && number(v, lo, hi) < 0) {
                why->setText(rule);
                f->setText(*value);
                return;
            }
            why->setText("");
            *value = v;
            saveSettings();
        });
        auto r = formRow(label, row);
        if (panel->getChildren().empty()) {
            r->setMarginTop(0);
        }
        panel->addView(r);
        return f;
    }
};
} // namespace

brls::View* makeSettingsTab()
{
    return new SettingsTab();
}
} // namespace o2n::gui
