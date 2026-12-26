// SPDX-License-Identifier: GPL-3.0-or-later
#include "library.h"
#include "layout.h"
#include "metadata.h"
#include "display.h"
#include "pad.h"
#include "paths.h"
#include "ui.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <vector>
#include <e32debug.h>
#include <png.h>
#include <setjmp.h>
extern "C" {
#include <jpeglib.h>
}

namespace belle {
namespace {
using Bytes = std::vector<std::uint8_t>;
struct Reader {
    Reader() {}
    RFile f;
    ~Reader() { f.Close(); }
    bool Read(unsigned offset, void *dst, unsigned n) {
        TPtr8 data(static_cast<TUint8 *>(dst), n);
        return !f.Read(offset, data, n) && data.Length() == TInt(n);
    }
    bool Load(RFs &fs, const TDesC &name, Bytes &buffer, int limit) {
        TInt size;
        if (f.Open(fs, name, EFileRead | EFileShareReadersOnly) || f.Size(size) || size < 1 ||
            size > limit)
            return false;
        buffer.resize(size);
        return Read(0, buffer.data(), size);
    }
};
struct Image {
    std::vector<ui::Color> pixels;
    unsigned w = 0, h = 0;
    bool Resize(unsigned width, unsigned height) {
        if (!width || !height || width > 2048 || height > 2048 || width * height > 2097152) return false;
        w = width;
        h = height;
        pixels.resize(w * h);
        return true;
    }
    bool Png(const Bytes &bytes) {
        png_image image{};
        image.version = PNG_IMAGE_VERSION;
        if (!png_image_begin_read_from_memory(&image, bytes.data(), bytes.size())) return false;
        image.format = PNG_FORMAT_RGBA;
        bool ok = Resize(image.width, image.height) &&
                  png_image_finish_read(&image, nullptr, pixels.data(), 0, nullptr);
        png_image_free(&image);
        return ok;
    }
    struct JpegError {
        jpeg_error_mgr base;
        jmp_buf jump;
    };
    bool Jpeg(const Bytes &bytes) {
        jpeg_decompress_struct j{};
        JpegError error{};
        j.err = jpeg_std_error(&error.base);
        error.base.error_exit = [](j_common_ptr c) {
            longjmp(reinterpret_cast<JpegError *>(c->err)->jump, 1);
        };
        if (setjmp(error.jump)) {
            jpeg_destroy_decompress(&j);
            return false;
        }
        jpeg_create_decompress(&j);
        jpeg_mem_src(&j, const_cast<unsigned char *>(bytes.data()), bytes.size());
        jpeg_read_header(&j, TRUE);
        if (!Resize(j.image_width, j.image_height)) {
            jpeg_destroy_decompress(&j);
            return false;
        }
        j.out_color_space = JCS_RGB;
        jpeg_start_decompress(&j);
        JSAMPLE line[2048 * 3];
        JSAMPROW ptr = line;
        for (unsigned y = 0; y < h; ++y) {
            jpeg_read_scanlines(&j, &ptr, 1);
            for (unsigned x = 0; x < w; ++x)
                pixels[y * w + x] =
                    0xff000000u | line[3 * x] | (line[3 * x + 1] << 8) | (line[3 * x + 2] << 16);
        }
        jpeg_finish_decompress(&j);
        jpeg_destroy_decompress(&j);
        return true;
    }
    bool Cover(RFs &fs, const TDesC &path) {
        if (path.Length() > KMaxFileName - 1) return false;
        for (auto ext : {u".png", u".jpg", u".jpeg"}) {
            TFileName name(path.Left(path.Length() - 4));
            name.Append(TPtrC(reinterpret_cast<const TUint16 *>(ext)));
            Bytes data;
            TEntry entry;
            if (fs.Entry(name, entry) == KErrNone && Reader{}.Load(fs, name, data, 4 << 20) &&
                (ext[1] == 'p' ? Png(data) : Jpeg(data)))
                return true;
        }
        return false;
    }
};

constexpr int RowHeight = 80, Icon = 64, Margin = 20, TextLeft = Margin + Icon;

struct Game {
    TFileName path;
    Metadata meta;
    TInt64 played = 0; // the last time its save was written
    Sprite picture, text; // the two parts of its row
    bool cover = false; // looked for a picture beside the file
};

// Average over the area of each target pixel, cropped to a square
void picture(ui::Canvas &c, int left, int top, const Image &image) {
    const unsigned side = std::min(image.w, image.h), x0 = (image.w - side) / 2,
                   y0 = (image.h - side) / 2;
    for (int y = 0; y < Icon; ++y)
        for (int x = 0; x < Icon; ++x) {
            unsigned sum[4]{}, n = 0;
            const unsigned bottom = std::max(y * side / Icon + 1, (y + 1) * side / Icon),
                           right = std::max(x * side / Icon + 1, (x + 1) * side / Icon);
            for (unsigned v = y * side / Icon; v < bottom; ++v)
                for (unsigned u = x * side / Icon; u < right; ++u, ++n) {
                    const auto p = image.pixels[(y0 + v) * image.w + x0 + u];
                    for (int k = 0; k < 4; ++k) sum[k] += p >> (8 * k) & 255;
                }
            c.Blend(left + x, top + y,
                    0xff000000 | sum[0] / n | sum[1] / n << 8 | sum[2] / n << 16, sum[3] / n);
        }
}

void paintPicture(ui::Canvas &c, const Game &game, const Image *cover) {
    c.Clear();
    const int top = (RowHeight - Icon) / 2;
    if (cover)
        picture(c, Margin, top, *cover);
    else {
        // Banners are drawn for the white menu of the DS
        c.Fill(Margin, top, Icon, Icon, game.meta.hasIcon ? ui::White : ui::Raised);
        if (!game.meta.hasIcon)
            c.Centered(Margin + Icon / 2, top + 40, 22, u"DS", ui::Quiet, true);
        else
            for (int y = 0; y < Icon; ++y)
                for (int x = 0; x < Icon; ++x)
                    if (const auto p = game.meta.icon[y / 2 * 32 + x / 2]) c.Row(top + y)[Margin + x] = p;
    }
    // Round the corners off by painting the outside black
    for (int y = 0; y < Icon; ++y)
        for (int x = 0; x < Icon; ++x) {
            const float dx = std::fabs(x + .5f - Icon / 2) - Icon / 2 + 12,
                        dy = std::fabs(y + .5f - Icon / 2) - Icon / 2 + 12;
            if (dx > 0 && dy > 0)
                c.Blend(Margin + x, top + y, ui::Black,
                        unsigned(std::clamp(std::sqrt(dx * dx + dy * dy) - 11.5f, 0.f, 1.f) * 256));
        }
}

void paintText(ui::Canvas &c, const Game &game) {
    c.Clear();
    // A banner has one or two lines of title and then the publisher. The
    // second line says more than the publisher does.
    constexpr auto slash = paths::FolderLength;
    const ui::String file(reinterpret_cast<const char16_t *>(game.path.Ptr() + slash),
                          game.path.Length() - slash - 4);
    ui::String title = game.meta.title, detail;
    if (const auto end = title.find(u'\n'); end != ui::String::npos) {
        detail = title.substr(end + 1);
        title.resize(end);
        detail.resize(std::min(detail.size(), detail.find(u'\n')));
    }
    // A file named in Chinese knows better what its owner calls the game
    const bool named = std::any_of(file.begin(), file.end(),
                                   [](auto ch) { return ch >= 0x4e00 && ch < 0xa000; });
    if (named || title.find_first_not_of(u' ') == ui::String::npos) {
        title = file;
        detail.clear();
    }
    const int x = 16, width = c.w - Margin - x;
    c.Text(x, detail.empty() ? 47 : 38, 20, title, ui::White, width);
    c.Text(x, 60, 15, detail, ui::Quiet, width);
}

struct List {
    Display &display;
    std::vector<std::unique_ptr<Game>> games;
    Sprite header, empty, bar;
    ui::Canvas picture{TextLeft, RowHeight}, text{1, RowHeight};
    layout::Point size{};
    int top = 0; // height of the header

    explicit List(Display &d) : display(d) {
        Fit();
        ui::Canvas mark(3, RowHeight - 32);
        mark.Clear(ui::White);
        display.Upload(bar, mark);
    }
    ~List() {
        Clear();
        for (Sprite *s : {&header, &empty, &bar}) display.Release(*s);
    }
    void Clear() {
        for (auto &g : games) {
            display.Release(g->picture);
            display.Release(g->text);
        }
        games.clear();
    }
    // Takes the shape of the window. Only the pictures stay.
    void Fit() {
        const auto now = layout::Size(display.Landscape());
        if (now.x == size.x) return;
        size = now;
        top = display.Landscape() ? 64 : 84;
        text = ui::Canvas(size.x - TextLeft, RowHeight);
        for (auto &g : games) display.Release(g->text);
        ui::Canvas c(size.x, top);
        const int right = size.x - Margin, y = top / 2 + 3;
        c.Text(Margin, top / 2 + 12, 30, u"Games", ui::White, 4096, true);
        c.Line(right - 14, y - 7, right, y + 7, 2, ui::Quiet);
        c.Line(right, y - 7, right - 14, y + 7, 2, ui::Quiet);
        display.Upload(header, c);
    }
    void Scan(RFs &fs) {
        Clear();
        TDriveList drives;
        if (!fs.DriveList(drives))
            for (TInt drive = EDriveC; drive < EDriveZ; ++drive)
                if (drives[drive]) Scan(fs, drive);
        // Recently played first, the rest by name
        auto before = [](const Game &a, const Game &b) {
            if (a.played != b.played) return a.played > b.played;
            return a.path.Mid(paths::FolderLength).CompareF(b.path.Mid(paths::FolderLength)) < 0;
        };
        for (std::size_t i = 1; i < games.size(); ++i)
            for (std::size_t j = i; j && before(*games[j], *games[j - 1]); --j)
                std::swap(games[j], games[j - 1]);
        if (games.empty() && !empty.id) {
            const TPtrC name(paths::Data(KNullDesC).Left(paths::FolderLength - 1));
            const ui::String folder(reinterpret_cast<const char16_t *>(name.Ptr()), name.Length());
            ui::Canvas c(layout::Width, 100);
            c.Centered(c.w / 2, 30, 20, u"No games yet", ui::White);
            c.Centered(c.w / 2, 62, 16, (u"Copy .nds files to " + folder).c_str(), ui::Quiet);
            display.Upload(empty, c);
        }
        RDebug::Printf("melonDS library %d games", TInt(games.size()));
    }
    // A drive without a card or without the folder has no games
    void Scan(RFs &fs, TInt drive) {
        CDir *dir = nullptr;
        const TInt err = fs.GetDir(paths::Games(drive, _L("*.nds")), KEntryAttNormal, ESortNone, dir);
        std::unique_ptr<CDir> owned(dir);
        for (int i = 0; !err && dir && i < dir->Count(); ++i) {
            const auto &f = (*dir)[i];
            if (f.IsDir() || f.iName.Length() < 5 ||
                f.iName.Length() + paths::FolderLength > KMaxFileName ||
                f.iName.Right(4).CompareF(_L(".nds")))
                continue;
            auto game = std::make_unique<Game>();
            game->path.Copy(paths::Games(drive, f.iName));
            Reader file;
            if (!file.f.Open(fs, game->path, EFileRead | EFileShareReadersOnly))
                game->meta.Read(file, f.iSize);
            TFileName save(paths::Games(drive, KNullDesC));
            save.AppendFormat(_L("%08x.sav"), game->meta.code);
            TEntry entry;
            if (!fs.Entry(save, entry)) game->played = entry.iModified.Int64();
            games.push_back(std::move(game));
        }
    }
    int Limit() const {
        return std::max(0, top + int(games.size()) * RowHeight + 12 - size.y);
    }
    bool Visible(int i, float scroll) const {
        const float y = top + i * RowHeight - scroll;
        return y > top - RowHeight && y < size.y;
    }
    // Pictures may take a while to decode, so one at a time and not while
    // the list moves
    bool LoadCover(RFs &fs, float scroll) {
        for (int i = 0; i < int(games.size()); ++i) {
            Game &g = *games[i];
            if (g.cover || !Visible(i, scroll)) continue;
            g.cover = true;
            Image image;
            if (!image.Cover(fs, g.path)) continue;
            paintPicture(picture, g, &image);
            display.Upload(g.picture, picture);
            return true;
        }
        return false;
    }
    // others: brightness of everything but the row that is pressed
    bool Draw(float scroll, int pressed, int focus, float others, float row) {
        for (int i = 0; i < int(games.size()); ++i) {
            if (!Visible(i, scroll)) continue;
            Game &g = *games[i];
            if (!g.picture.id) {
                paintPicture(picture, g, nullptr);
                display.Upload(g.picture, picture);
            }
            if (!g.text.id) {
                paintText(text, g);
                display.Upload(g.text, text);
            }
        }
        display.Begin();
        for (int i = 0; i < int(games.size()); ++i) {
            if (!Visible(i, scroll)) continue;
            const float y = top + i * RowHeight - std::round(scroll), gain = i == pressed ? row : others;
            display.Put(games[i]->picture, 0, y, gain);
            display.Put(games[i]->text, TextLeft, y, gain);
            if (i == focus) display.Put(bar, 0, y + 16, others);
        }
        display.Put(header, 0, 0, others);
        if (games.empty()) display.Put(empty, (size.x - empty.w) / 2, (size.y - empty.h) / 2);
        return display.End();
    }
};
} // namespace

TInt Library(RFs &fs, Display &display, TFileName &chosen) {
    List list(display);
    Input input;
    input.page = true;
    display.ResetInput();
    input.returned = true; // the first look at the folder
    float scroll = 0, speed = 0, from = 0;
    int pressed = -1, focus = -1, startY = 0, lastY = 0;
    bool redraw = true, dragging = false, closing = false;
    unsigned held = 0;
    for (;;) {
        if (!display.Poll(input)) return KErrCancel;
        if (!input.focused) {
            User::After(80000);
            continue;
        }
        if (input.returned) { // from the file manager, perhaps
            input.returned = false;
            input.refresh = true;
            list.Scan(fs);
            focus = -1;
        }
        if (input.refresh) { // or the window turned
            input.refresh = false;
            list.Fit();
            pressed = -1;
            speed = 0;
            redraw = true;
        }
        const int count = int(list.games.size());
        const float limit = list.Limit();
        scroll = std::clamp(scroll, 0.f, limit);
        int start = -1;
        const auto &t = input.touch;
        if (t.began) {
            closing = t.x >= list.size.x - 60 && t.y < list.top;
            const int row = int((t.y - list.top + scroll) / RowHeight);
            // A touch on a moving list only stops it
            pressed = t.y >= list.top && row < count && std::fabs(speed) < 2 ? row : -1;
            startY = lastY = t.y;
            from = scroll;
            speed = 0;
            dragging = false;
            focus = -1;
            redraw = true;
        }
        if (t.down || t.ended) {
            if (!dragging && std::abs(t.y - startY) > 10) {
                dragging = true;
                closing = false;
                pressed = -1;
                startY = t.y;
            }
            if (dragging) {
                scroll = std::clamp(from + startY - t.y, 0.f, limit);
                speed = speed * .4f + (lastY - t.y) * .6f;
                redraw = true;
            }
            lastY = t.y;
        }
        if (t.ended) {
            if (closing) return KErrCancel;
            start = pressed;
            pressed = -1;
            redraw = true;
        }
        if (!t.down && std::fabs(speed) >= .5f) {
            scroll = std::clamp(scroll + speed, 0.f, limit);
            speed = scroll > 0 && scroll < limit ? speed * .94f : 0;
            redraw = true;
        }
        const unsigned keys = input.buttons & ~held;
        held = input.buttons;
        if (keys & pad::B) return KErrCancel;
        if (count && (keys & (pad::Up | pad::Down))) {
            focus = focus < 0 ? 0 : (focus + (keys & pad::Down ? 1 : count - 1)) % count;
            const float y = focus * RowHeight;
            scroll = std::clamp(scroll, y + list.top + RowHeight - list.size.y, y);
            redraw = true;
        }
        if ((keys & (pad::A | pad::Start)) && count) start = std::max(0, focus);
        if (start >= 0) {
            chosen = list.games[start]->path;
            // Only the chosen game stays while it loads
            for (int i = 7; i >= 0; --i) {
                if (!list.Draw(scroll, start, -1, i / 8.f, 1)) return KErrGeneral;
                User::After(16000);
            }
            return KErrNone;
        }
        const bool moving = t.down || std::fabs(speed) >= .5f;
        if (!redraw && !moving && list.LoadCover(fs, scroll)) redraw = true;
        if (redraw && !list.Draw(scroll, pressed, focus, 1, .55f)) return KErrGeneral;
        redraw = false;
        User::After(moving ? 12000 : 30000);
    }
}
} // namespace belle
