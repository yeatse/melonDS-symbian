// SPDX-License-Identifier: GPL-3.0-or-later
#include "menu.h"
#include "audio.h"
#include "display.h"
#include "layout.h"
#include "pad.h"
#include "paths.h"
#include "settings.h"
#include <f32file.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace belle {
Settings settings;

namespace {
constexpr unsigned MaxSwapped = 64;
_LIT(SettingsName, "settings.txt");
}

void Settings::Load(RFs &fs) {
    RFile file;
    TBuf8<1024> text;
    if (file.Open(fs, paths::Private(SettingsName), EFileRead | EFileShareReadersOnly)) return;
    if (!file.Read(text, 1023)) {
        const char *p = reinterpret_cast<const char *>(text.PtrZ());
        auto number = [&](const char *key, int fallback, int limit) {
            const char *at = std::strstr(p, key);
            return at ? std::clamp(std::atoi(at + std::strlen(key)), 0, limit) : fallback;
        };
        volume = number("volume=", volume, 10);
        rate = number("fps=", rate, 1);
        landscape = number("landscape=", landscape, 1);
        if (const char *at = std::strstr(p, "swapped=")) {
            char *next = const_cast<char *>(at + 8);
            while (swapped.size() < MaxSwapped) {
                const char *start = next;
                const unsigned code = std::strtoul(start, &next, 16);
                if (next == start) break;
                swapped.push_back(code);
            }
        }
    }
    file.Close();
}
void Settings::Save(RFs &fs) const {
    RFile file;
    if (file.Replace(fs, paths::Private(SettingsName), EFileWrite)) return;
    char text[1024];
    int n = std::snprintf(text, sizeof(text), "volume=%d fps=%d landscape=%d swapped=", volume, rate,
                          landscape);
    for (unsigned code : swapped) n += std::snprintf(text + n, sizeof(text) - n, "%08x ", code);
    n += std::snprintf(text + n, sizeof(text) - n, "\r\n");
    file.Write(TPtrC8(reinterpret_cast<const TUint8 *>(text), n));
    file.Close();
}
bool Settings::Swapped(unsigned game) const {
    return std::find(swapped.begin(), swapped.end(), game) != swapped.end();
}
void Settings::Swap(RFs &fs, unsigned game) {
    const auto at = std::find(swapped.begin(), swapped.end(), game);
    if (at != swapped.end())
        swapped.erase(at);
    else {
        if (swapped.size() == MaxSwapped) swapped.erase(swapped.begin());
        swapped.push_back(game);
    }
    Save(fs);
}
void Settings::Sync(RFs &fs) {
    const int level = belle::volume::Level();
    if (volume == level) return;
    volume = level;
    Save(fs);
}

namespace {
constexpr int RowHeight = 56, Margin = 24, First = 20;
struct Item {
    const char16_t *label;
    bool Settings::*value;
};
constexpr Item items[] = {{u"Resume", nullptr},
                          {u"Landscape", &Settings::landscape},
                          {u"Frame rate", &Settings::rate},
                          {u"Back to library", nullptr}};
constexpr int Count = std::size(items), SheetHeight = First + Count * RowHeight + 16;

void paint(ui::Canvas &c, int pressed, int focus, int level) {
    c.Clear();
    if (level >= 0) pad::Meter(c, c.w / 2, 12, level);
    for (int i = 0; i < Count; ++i) {
        const int y = First + i * RowHeight, middle = y + RowHeight / 2;
        const bool on = items[i].value && settings.*items[i].value;
        if (i == pressed) c.Fill(0, y, c.w, RowHeight, ui::Raised);
        if (i == focus) c.Fill(0, y + 14, 3, RowHeight - 28, ui::White);
        c.Text(Margin, middle + 7, 20, items[i].label, ui::White);
        if (!items[i].value) continue;
        const float x = c.w - Margin - 44;
        c.Round(x, middle - 13, 44, 26, 13, on ? ui::White : ui::Gray(58));
        c.Round(on ? x + 21 : x + 3, middle - 10, 20, 20, 10, on ? ui::Black : ui::Quiet);
    }
}
} // namespace

Choice Menu(RFs &fs, Display &display) {
    ui::Canvas canvas(layout::Width, SheetHeight);
    Sprite sheet;
    Input input;
    input.page = true;
    display.Turn(settings.landscape);
    display.ResetInput();
    int pressed = -1, focus = -1;
    unsigned held = 0;
    bool redraw = true, outside = false;
    int level = -1;
    float shown = 0; // how far the sheet is up
    Choice choice = Choice::Exit;
    while (display.Poll(input)) {
        if (!input.focused) {
            User::After(80000);
            continue;
        }
        if (input.refresh) redraw = true;
        input.refresh = false;
        if (const int now = volume::Shown(); now != level) {
            level = now;
            redraw = true;
        }
        const auto &t = input.touch;
        const auto size = layout::Size(settings.landscape);
        const int left = (size.x - canvas.w) / 2, top = size.y - canvas.h;
        const bool inside = t.y >= top && t.x >= left && t.x < left + canvas.w;
        const int row = inside && t.y >= top + First ? (t.y - top - First) / RowHeight : -1;
        const int hit = row < Count ? row : -1;
        int act = -1;
        if (t.began) {
            pressed = hit;
            outside = !inside;
            focus = -1;
            redraw = true;
        }
        if (pressed >= 0 && (t.down || t.ended) && hit != pressed) {
            pressed = -1;
            redraw = true;
        }
        if (t.ended) {
            act = pressed;
            if (outside && !inside) act = 0;
            pressed = -1;
            redraw = true;
        }
        const unsigned keys = input.buttons & ~held;
        held = input.buttons;
        if (keys & (pad::Up | pad::Down)) {
            focus = focus < 0 ? 0 : (focus + (keys & pad::Down ? 1 : Count - 1)) % Count;
            redraw = true;
        }
        if ((keys & pad::A) && focus >= 0) act = focus;
        if ((keys & (pad::B | pad::Start)) || input.menu) act = 0;
        input.menu = false;
        if (act >= 0 && items[act].value) {
            settings.*items[act].value ^= true;
            settings.Save(fs);
            display.Turn(settings.landscape);
            redraw = true;
            continue; // with the new geometry
        } else if (act >= 0) {
            choice = act ? Choice::Library : Choice::Resume;
            break;
        }
        if (redraw || shown < 1) {
            if (redraw) {
                paint(canvas, pressed, focus, level);
                display.Upload(sheet, canvas);
            }
            redraw = false;
            shown = std::min(1.f, shown + .125f);
            const float below = (1 - shown) * (1 - shown);
            display.Begin();
            display.PutGame(1 - .45f * (1 - below));
            display.Put(sheet, left, top + below * canvas.h);
            if (!display.End()) break;
        }
        User::After(16000);
    }
    display.Release(sheet);
    display.ResetInput();
    return choice;
}

bool Message(Display &display, const char *title, const char *text) {
    ui::Canvas canvas(layout::Width, 120);
    canvas.Centered(canvas.w / 2, 40, 22, ui::Ascii(title), ui::White, true);
    const char *next = std::strchr(text, '\n');
    char line[64];
    std::snprintf(line, sizeof(line), "%.*s", int(next ? next - text : std::strlen(text)), text);
    canvas.Centered(canvas.w / 2, 74, 16, ui::Ascii(line), ui::Quiet);
    if (next) canvas.Centered(canvas.w / 2, 98, 16, ui::Ascii(next + 1), ui::Quiet);
    Sprite page;
    Input input;
    input.page = input.refresh = true;
    display.Turn(false);
    display.ResetInput();
    bool open = true;
    while ((open = display.Poll(input)) && !input.touch.ended && !input.buttons && !input.menu) {
        if (input.focused && input.refresh) {
            input.refresh = false;
            display.Upload(page, canvas);
            display.Begin();
            display.Put(page, 0, (layout::Height - canvas.h) / 2);
            if (!(open = display.End())) break;
        }
        User::After(30000);
    }
    display.Release(page);
    return open;
}

void Notice(Display &display, const char *text) {
    ui::Canvas canvas(layout::Width, 40);
    canvas.Centered(canvas.w / 2, 26, 16, ui::Ascii(text), ui::Quiet);
    Sprite page;
    Input input;
    display.Poll(input);
    display.Upload(page, canvas);
    display.Begin();
    display.Put(page, 0, (layout::Height - canvas.h) / 2);
    display.End();
    display.Release(page);
}
} // namespace belle
