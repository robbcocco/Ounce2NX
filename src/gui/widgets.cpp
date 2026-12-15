#include "widgets.hpp"

#include <cstdio>
#include <cstdlib>

namespace o2n::gui
{
namespace
{
std::string mb(double bytes)
{
    char t[32];
    if (bytes >= 1e9) {
        std::snprintf(t, sizeof(t), "%.2f GB", bytes / 1e9);
    } else if (bytes >= 1e6) {
        std::snprintf(t, sizeof(t), "%.0f MB", bytes / 1e6);
    } else {
        // A small file (a game.ini) in KB, not as "0 MB"; one under 1 KB is 1 KB.
        std::snprintf(t, sizeof(t), "%.0f KB", bytes > 0 && bytes < 1e3 ? 1.0 : bytes / 1e3);
    }
    return t;
}
}

std::string progressText(const Task& t)
{
    std::string s = t.text;
    if (t.total > 0) {
        std::string n;
        if (t.unit == "bytes") {
            n = mb(t.done) + " of " + mb(t.total);
        } else {
            char b[64];
            std::snprintf(b, sizeof(b), "%.0f of %.0f", t.done, t.total);
            n = b;
            if (!t.unit.empty()) {
                n += " " + t.unit;
            }
        }
        s = s.empty() ? n : s + ": " + n;
    }
    if (!t.left.empty() && !s.empty()) {
        s += ", " + t.left;
    }
    return s.empty() ? "Working…" : s;
}

float progressFraction(const Task& t)
{
    return t.total > 0 ? (float)(t.done / t.total) : -1.f;
}

std::string tidy(const std::string& text)
{
#ifdef _WIN32
    const char* home = std::getenv("USERPROFILE");
#else
    const char* home = std::getenv("HOME");
#endif
    if (!home || std::string(home).size() < 2) {
        return text;
    }
    std::string h = home, out;
    while (h.size() > 1 && (h.back() == '/' || h.back() == '\\')) {
        h.pop_back();
    }
    size_t i = 0;
    while (i < text.size()) {
        bool start = i == 0 || text[i - 1] == ' ' || text[i - 1] == '\n' || text[i - 1] == '(';
        if (start && text.compare(i, h.size(), h) == 0 &&
            (i + h.size() == text.size() || text[i + h.size()] == '/' ||
             text[i + h.size()] == '\\')) {
            out += "~";
            i += h.size();
        } else {
            out += text[i++];
        }
    }
    return out;
}

std::string errorText(const Task& t)
{
    return tidy(sentence(t.error) + (t.fix.empty() ? "" : "\n" + sentence(t.fix)));
}

std::string sentence(const std::string& in)
{
    std::string s = in;
    while (!s.empty() && (s.back() == ' ' || s.back() == '\n')) {
        s.pop_back();
    }
    if (s.empty()) {
        return s;
    }
    if (s[0] >= 'a' && s[0] <= 'z') {
        s[0] = (char)(s[0] - 'a' + 'A');
    }
    char e = s.back();
    if (e != '.' && e != '?' && e != '!' && e != ':' && e != ')') {
        s += ".";
    }
    return s;
}

std::string capital(const std::string& in)
{
    size_t n = 0;
    while (n < in.size() && in[n] >= 'a' && in[n] <= 'z') {
        n++;
    }
    if (n == 0 || (n < in.size() && in[n] != ' ' && in[n] != ',')) {
        return in;
    }
    std::string s = in;
    s[0]          = (char)(s[0] - 'a' + 'A');
    return s;
}

Problem::Problem()
    : Box(brls::Axis::COLUMN)
{
    using namespace o2n::desk;
    what = body("");
    what->setTextColor(color::bad());
    addView(what);
    fix = body("");
    fix->setTextColor(color::text());
    fix->setMarginTop(gap::xs);
    addView(fix);
    setVisibility(brls::Visibility::GONE);
}

void Problem::set(const Task* t)
{
    if (!t) {
        setText("", "");
    } else {
        setText(t->error, t->fix);
    }
}

void Problem::setText(const std::string& w, const std::string& f)
{
    what->setText(tidy(sentence(w)));
    fix->setText(tidy(sentence(f)));
    fix->setVisibility(f.empty() ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
    setVisibility(w.empty() && f.empty() ? brls::Visibility::GONE : brls::Visibility::VISIBLE);
}
}
