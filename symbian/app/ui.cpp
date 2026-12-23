// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui.h"
#include "paths.h"
#include <algorithm>
#include <cmath>
#include <f32file.h>
#include <ft2build.h>
#include FT_FREETYPE_H

namespace belle::ui {
namespace {
FT_Library library;

// Glyphs are read from the font file on demand. The Chinese font alone is
// several megabytes, which the running game can put to better use.
struct Font {
    RFile file;
    FT_StreamRec stream{};
    FT_Face face = nullptr;
    bool open = false;

    static unsigned long Read(FT_Stream s, unsigned long offset, unsigned char *out,
                              unsigned long count) {
        if (!count) return offset > s->size; // a seek: nonzero is an error
        TPtr8 bytes(out, TInt(count));
        auto &file = *static_cast<RFile *>(s->descriptor.pointer);
        return file.Read(TInt(offset), bytes, TInt(count)) ? 0 : bytes.Length();
    }
    bool Open(RFs &fs, const TDesC &name) {
        TInt size;
        if (file.Open(fs, name, EFileRead | EFileShareReadersOnly)) return false;
        open = true;
        if (file.Size(size) == KErrNone && size > 0) {
            stream.size = size;
            stream.descriptor.pointer = &file;
            stream.read = Read;
            FT_Open_Args args{};
            args.flags = FT_OPEN_STREAM;
            args.stream = &stream;
            if (!FT_Open_Face(library, &args, 0, &face)) return true;
        }
        face = nullptr;
        Close();
        return false;
    }
    void Close() {
        if (face) FT_Done_Face(face);
        if (open) file.Close();
        face = nullptr;
        open = false;
    }
};
Font regular, heavy, chinese;

FT_GlyphSlot glyph(char16_t ch, int size, bool bold) {
    FT_Face face = bold && heavy.face ? heavy.face : regular.face;
    if (ch > 127 && chinese.face && !FT_Get_Char_Index(face, ch)) face = chinese.face;
    if (!face) return nullptr;
    if (face->size->metrics.y_ppem != size) FT_Set_Pixel_Sizes(face, 0, size);
    return FT_Load_Char(face, ch, FT_LOAD_RENDER | FT_LOAD_NO_BITMAP) ? nullptr : face->glyph;
}
unsigned coverage(float distance) {
    return unsigned(std::clamp(.5f - distance, 0.f, 1.f) * 256.f);
}
} // namespace

bool Open(RFs &fs) {
    if (FT_Init_FreeType(&library)) return false;
    if (!regular.Open(fs, _L("Z:\\resource\\Fonts\\nosnr60.ttf")))
        regular.Open(fs, _L("Z:\\resource\\Fonts\\arial.ttf"));
    heavy.Open(fs, _L("Z:\\resource\\Fonts\\nssb60.ttf"));
    if (!chinese.Open(fs, _L("Z:\\resource\\Fonts\\S60SC_C.ttf")))
        chinese.Open(fs, paths::Data(_L("font.ttf")));
    return regular.face;
}
void Close() {
    for (Font *f : {&regular, &heavy, &chinese}) f->Close();
    if (library) FT_Done_FreeType(library);
    library = nullptr;
}

String Ascii(const char *s) {
    String t;
    while (*s) t += char16_t(static_cast<unsigned char>(*s++));
    return t;
}
int Width(int size, const String &s, bool bold) {
    int x = 0;
    for (auto ch : s)
        if (auto *g = glyph(ch, size, bold)) x += g->advance.x >> 6;
    return x;
}

void Canvas::Clear(Color c) { std::fill(pixels.begin(), pixels.end(), c); }
void Canvas::Blend(int x, int y, Color c, unsigned a) {
    if (unsigned(x) >= unsigned(w) || unsigned(y) >= unsigned(h) || !a) return;
    auto &dst = Row(y)[x];
    a += a == 255;
    auto mix = [&](unsigned mask) {
        return (((c & mask) * a + (dst & mask) * (256 - a)) >> 8) & mask;
    };
    const unsigned alpha = ((c >> 24) * a + (dst >> 24) * (256 - a)) >> 8;
    dst = a >= 256 ? c : alpha << 24 | mix(0xff) | mix(0xff00) | mix(0xff0000);
}
void Canvas::Fill(int x, int y, int width, int height, Color c) {
    const int l = std::max(0, x), r = std::min(w, x + width);
    for (int j = std::max(0, y); j < std::min(h, y + height) && l < r; ++j)
        std::fill(Row(j) + l, Row(j) + r, c);
}
void Canvas::Round(float x, float y, float width, float height, float r, Color c) {
    const float cx = x + width / 2, cy = y + height / 2;
    for (int j = int(y) - 1; j <= int(y + height) + 1; ++j)
        for (int i = int(x) - 1; i <= int(x + width) + 1; ++i) {
            const float dx = std::fabs(i + .5f - cx) - width / 2 + r;
            const float dy = std::fabs(j + .5f - cy) - height / 2 + r;
            const float d = dx > 0 && dy > 0 ? std::sqrt(dx * dx + dy * dy) : std::max(dx, dy);
            Blend(i, j, c, coverage(d - r));
        }
}
void Canvas::Line(float x0, float y0, float x1, float y1, float thickness, Color c) {
    const float dx = x1 - x0, dy = y1 - y0, len = dx * dx + dy * dy, r = thickness / 2;
    for (int j = int(std::min(y0, y1) - r) - 1; j <= int(std::max(y0, y1) + r) + 1; ++j)
        for (int i = int(std::min(x0, x1) - r) - 1; i <= int(std::max(x0, x1) + r) + 1; ++i) {
            const float px = i + .5f - x0, py = j + .5f - y0;
            const float t = len > 0 ? std::clamp((px * dx + py * dy) / len, 0.f, 1.f) : 0.f;
            const float ex = px - t * dx, ey = py - t * dy;
            Blend(i, j, c, coverage(std::sqrt(ex * ex + ey * ey) - r));
        }
}
int Canvas::Text(int x, int baseline, int size, const String &s, Color c, int width, bool bold) {
    String cut;
    const String *text = &s;
    if (width < 4096 && ui::Width(size, s, bold) > width) {
        const int room = width - ui::Width(size, u"...", bold);
        int used = 0;
        for (auto ch : s) {
            auto *g = glyph(ch, size, bold);
            used += g ? g->advance.x >> 6 : 0;
            if (used > room) break;
            cut += ch;
        }
        while (!cut.empty() && cut.back() == u' ') cut.pop_back();
        cut += u"...";
        text = &cut;
    }
    for (auto ch : *text) {
        auto *g = glyph(ch, size, bold);
        if (!g) continue;
        for (unsigned j = 0; j < g->bitmap.rows; ++j)
            for (unsigned i = 0; i < g->bitmap.width; ++i)
                Blend(x + g->bitmap_left + int(i), baseline - g->bitmap_top + int(j), c,
                      g->bitmap.buffer[j * g->bitmap.pitch + i]);
        x += g->advance.x >> 6;
    }
    return x;
}
void Canvas::Centered(int cx, int baseline, int size, const String &s, Color c, bool bold) {
    Text(cx - ui::Width(size, s, bold) / 2, baseline, size, s, c, 4096, bold);
}
} // namespace belle::ui
