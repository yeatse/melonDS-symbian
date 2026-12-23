#include "GPU3D_Texcache.h"

#include <algorithm>

namespace melonDS
{

inline u16 ColorAvg(u16 color0, u16 color1)
{
    u32 r0 = color0 & 0x001F;
    u32 g0 = color0 & 0x03E0;
    u32 b0 = color0 & 0x7C00;
    u32 r1 = color1 & 0x001F;
    u32 g1 = color1 & 0x03E0;
    u32 b1 = color1 & 0x7C00;

    u32 r = (r0 + r1) >> 1;
    u32 g = ((g0 + g1) >> 1) & 0x03E0;
    u32 b = ((b0 + b1) >> 1) & 0x7C00;

    return r | g | b;
}

inline u16 Color5of3(u16 color0, u16 color1)
{
    u32 r0 = color0 & 0x001F;
    u32 g0 = color0 & 0x03E0;
    u32 b0 = color0 & 0x7C00;
    u32 r1 = color1 & 0x001F;
    u32 g1 = color1 & 0x03E0;
    u32 b1 = color1 & 0x7C00;

    u32 r = (r0*5 + r1*3) >> 3;
    u32 g = ((g0*5 + g1*3) >> 3) & 0x03E0;
    u32 b = ((b0*5 + b1*3) >> 3) & 0x7C00;

    return r | g | b;
}

inline u16 Color3of5(u16 color0, u16 color1)
{
    u32 r0 = color0 & 0x001F;
    u32 g0 = color0 & 0x03E0;
    u32 b0 = color0 & 0x7C00;
    u32 r1 = color1 & 0x001F;
    u32 g1 = color1 & 0x03E0;
    u32 b1 = color1 & 0x7C00;

    u32 r = (r0*3 + r1*5) >> 3;
    u32 g = ((g0*3 + g1*5) >> 3) & 0x03E0;
    u32 b = ((b0*3 + b1*5) >> 3) & 0x7C00;

    return r | g | b;
}

inline u32 ConvertRGB5ToRGB8(u16 val)
{
    return (((u32)val & 0x1F) << 3)
        | (((u32)val & 0x3E0) << 6)
        | (((u32)val & 0x7C00) << 9);
}
inline u32 ConvertRGB5ToBGR8(u16 val)
{
    return (((u32)val & 0x1F) << 9)
        | (((u32)val & 0x3E0) << 6)
        | (((u32)val & 0x7C00) << 3);
}
inline u32 ConvertRGB5ToRGB6(u16 val)
{
    // 2 * c + 1 for each component except zero
    const u32 c = (val & 0x1Fu) | (val & 0x3E0u) << 3 | (val & 0x7C00u) << 6;
    return c * 2 + (((c + 0x1F1F1F) >> 5) & 0x010101);
}

template <int outputFmt>
inline u32 ConvertColor(u16 color)
{
    switch (outputFmt)
    {
    case outputFmt_RGB6A5: return ConvertRGB5ToRGB6(color);
    case outputFmt_RGBA8: return ConvertRGB5ToRGB8(color);
    default: return ConvertRGB5ToBGR8(color);
    }
}
template <int outputFmt>
constexpr u32 Opaque = outputFmt == outputFmt_RGB6A5 ? 0x1F000000 : 0xFF000000;

// A texture as a plain piece of memory. Only those that wrap around at the
// end of the memory have to be copied.
static const u8* Linear(u32 addr, u32 size, std::vector<u8>& copy, GPU& gpu)
{
    addr &= sizeof(gpu.VRAMFlat_Texture) - 1;
    if (addr + size <= sizeof(gpu.VRAMFlat_Texture)) return gpu.VRAMFlat_Texture + addr;
    copy.resize(size);
    for (u32 i = 0; i < size; i++) copy[i] = gpu.ReadVRAMFlat_Texture<u8>(addr + i);
    return copy.data();
}

template <int outputFmt>
void ConvertBitmapTexture(u32 width, u32 height, u32* output, u32 addr, GPU& gpu)
{
    for (u32 i = 0; i < width*height; i++)
    {
        u16 value = gpu.ReadVRAMFlat_Texture<u16>(addr + i * 2);

        switch (outputFmt)
        {
        case outputFmt_RGB6A5:
            output[i] = ConvertRGB5ToRGB6(value) | (value & 0x8000 ? 0x1F000000 : 0);
            break;
        case outputFmt_RGBA8:
            output[i] = ConvertRGB5ToRGB8(value) | (value & 0x8000 ? 0xFF000000 : 0);
            break;
        case outputFmt_BGRA8:
            output[i] = ConvertRGB5ToBGR8(value) | (value & 0x8000 ? 0xFF000000 : 0);
            break;
        }
    }
}

template void ConvertBitmapTexture<outputFmt_RGB6A5>(u32 width, u32 height, u32* output, u32 addr, GPU& gpu);

template <int outputFmt>
void ConvertCompressedTexture(u32 width, u32 height, u32* output, u32 addr, u32 addrAux, u32 palAddr, u32& palFirst, u32& palLast, GPU& gpu)
{
    std::vector<u8> copies[2];
    const u32* data = (const u32*)Linear(addr, width * height / 4, copies[0], gpu);
    const u16* aux = (const u16*)Linear(addrAux, width * height / 8, copies[1], gpu);
    u32 colors[4], last = ~0u;
    u32 first = 0x3FFF, final = 0;
    // we process a whole block at the time
    for (u32 y = 0; y < height; y += 4, output += width * 3)
    {
        for (u32 x = 0; x < width; x += 4, output += 4)
        {
            const u32 auxData = *aux++;
            if (auxData != last)
            {
                last = auxData;
                const u32 entry = auxData & 0x3FFF;
                first = std::min(first, entry);
                final = std::max(final, entry);
                const u32 offset = palAddr + entry * 4;
                const u16 color0 = gpu.ReadVRAMFlat_TexPal<u16>(offset), color1 = gpu.ReadVRAMFlat_TexPal<u16>(offset + 2);
                constexpr u32 opaque = Opaque<outputFmt>;
                colors[0] = ConvertColor<outputFmt>(color0) | opaque;
                colors[1] = ConvertColor<outputFmt>(color1) | opaque;
                switch (auxData >> 14)
                {
                case 0:
                    colors[2] = ConvertColor<outputFmt>(gpu.ReadVRAMFlat_TexPal<u16>(offset + 4)) | opaque;
                    colors[3] = 0;
                    break;
                case 1:
                    colors[2] = ConvertColor<outputFmt>(ColorAvg(color0, color1)) | opaque;
                    colors[3] = 0;
                    break;
                case 2:
                    colors[2] = ConvertColor<outputFmt>(gpu.ReadVRAMFlat_TexPal<u16>(offset + 4)) | opaque;
                    colors[3] = ConvertColor<outputFmt>(gpu.ReadVRAMFlat_TexPal<u16>(offset + 6)) | opaque;
                    break;
                case 3:
                    colors[2] = ConvertColor<outputFmt>(Color5of3(color0, color1)) | opaque;
                    colors[3] = ConvertColor<outputFmt>(Color3of5(color0, color1)) | opaque;
                    break;
                }
            }
            u32 block = *data++;
            u32* row = output;
            for (u32 j = 0; j < 4; j++, block >>= 8, row += width)
            {
                row[0] = colors[block & 3];
                row[1] = colors[(block >> 2) & 3];
                row[2] = colors[(block >> 4) & 3];
                row[3] = colors[(block >> 6) & 3];
            }
        }
    }
    palFirst = first * 4;
    palLast = final * 4 + 8;
}

template void ConvertCompressedTexture<outputFmt_RGB6A5>(u32, u32, u32*, u32, u32, u32, u32&, u32&, GPU&);

template <int outputFmt, int X, int Y>
void ConvertAXIYTexture(u32 width, u32 height, u32* output, u32 addr, u32 palAddr, GPU& gpu)
{
    std::vector<u8> copy;
    const u8* src = Linear(addr, width * height, copy, gpu);
    u32 colors[1 << Y], alphas[1 << X];
    for (u32 i = 0; i < 1 << Y; i++) colors[i] = ConvertColor<outputFmt>(gpu.ReadVRAMFlat_TexPal<u16>(palAddr + i * 2));
    for (u32 i = 0; i < 1 << X; i++)
    {
        const u32 alpha = X != 5 ? i * 4 + i / 2 : i;
        // make sure full alpha == 255
        alphas[i] = outputFmt == outputFmt_RGB6A5 ? alpha << 24 : alpha << 27 | (alpha & 0x1C) << 22;
    }
    for (u32 count = width * height; count; count--)
    {
        const u32 val = *src++;
        *output++ = colors[val & ((1 << Y) - 1)] | alphas[val >> Y];
    }
}

template void ConvertAXIYTexture<outputFmt_RGB6A5, 5, 3>(u32, u32, u32*, u32, u32, GPU&);
template void ConvertAXIYTexture<outputFmt_RGB6A5, 3, 5>(u32, u32, u32*, u32, u32, GPU&);

template <int outputFmt, int colorBits>
void ConvertNColorsTexture(u32 width, u32 height, u32* output, u32 addr, u32 palAddr, bool color0Transparent, GPU& gpu)
{
    const u32 size = width * height * colorBits / 8;
    std::vector<u8> copy;
    const u8* src = Linear(addr, size, copy, gpu);
    u32 colors[1 << colorBits];
    for (u32 i = 0; i < 1 << colorBits; i++)
        colors[i] = ConvertColor<outputFmt>(gpu.ReadVRAMFlat_TexPal<u16>(palAddr + i * 2)) | Opaque<outputFmt>;
    if (color0Transparent) colors[0] &= ~Opaque<outputFmt>;
    for (u32 count = size; count; count--)
    {
        u32 val = *src++;
        for (u32 i = 0; i < 8 / colorBits; i++, val >>= colorBits)
            *output++ = colors[val & ((1 << colorBits) - 1)];
    }
}

template void ConvertNColorsTexture<outputFmt_RGB6A5, 2>(u32, u32, u32*, u32, u32, bool, GPU&);
template void ConvertNColorsTexture<outputFmt_RGB6A5, 4>(u32, u32, u32*, u32, u32, bool, GPU&);
template void ConvertNColorsTexture<outputFmt_RGB6A5, 8>(u32, u32, u32*, u32, u32, bool, GPU&);

}
