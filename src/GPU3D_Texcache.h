#ifndef GPU3D_TEXCACHE
#define GPU3D_TEXCACHE

#include "types.h"
#include "GPU.h"

#include <algorithm>
#include <assert.h>
#include <deque>
#include <unordered_map>
#include <vector>

#define XXH_STATIC_LINKING_ONLY
#include "xxhash/xxhash.h"

namespace melonDS
{

inline u32 TextureWidth(u32 texparam)
{
    return 8 << ((texparam >> 20) & 0x7);
}

inline u32 TextureHeight(u32 texparam)
{
    return 8 << ((texparam >> 23) & 0x7);
}

enum
{
    outputFmt_RGB6A5,
    outputFmt_RGBA8,
    outputFmt_BGRA8
};

template <int outputFmt>
void ConvertBitmapTexture(u32 width, u32 height, u32* output, u32 addr, GPU& gpu);
// The range of the palette it uses goes to palFirst and palLast, relative to palAddr.
template <int outputFmt>
void ConvertCompressedTexture(u32 width, u32 height, u32* output, u32 addr, u32 addrAux, u32 palAddr, u32& palFirst, u32& palLast, GPU& gpu);
template <int outputFmt, int X, int Y>
void ConvertAXIYTexture(u32 width, u32 height, u32* output, u32 addr, u32 palAddr, GPU& gpu);
template <int outputFmt, int colorBits>
void ConvertNColorsTexture(u32 width, u32 height, u32* output, u32 addr, u32 palAddr, bool color0Transparent, GPU& gpu);

template <typename TexLoaderT, typename TexHandleT>
class Texcache
{
public:
    Texcache(melonDS::GPU& gpu, const TexLoaderT& texloader)
        : GPU(gpu), TexLoader(texloader) // probably better if this would be a move constructor???
    {}

    // Both halves depend on the order of the words. Much cheaper than XXH64
    // on a CPU with registers of 32 bits.
    static u64 Hash(const u8* data, u32 size, u64 seed)
    {
        u32 a = (u32)seed + size, b = (u32)(seed >> 32) ^ 0x9E3779B9;
        const u32* p = (const u32*)data;
        for (u32 count = size >> 4; count; count--, p += 4)
        {
            const u32 w0 = p[0], w1 = p[1], w2 = p[2], w3 = p[3];
            a = (a << 5 | a >> 27) + w0;
            b = (b << 11 | b >> 21) ^ (w1 + a);
            a = (a << 5 | a >> 27) + w2;
            b = (b << 11 | b >> 21) ^ (w3 + a);
        }
        for (u32 rest = size & 15; rest >= 4; rest -= 4)
        {
            a = (a << 5 | a >> 27) + *p++;
            b = (b << 11 | b >> 21) ^ a;
        }
        return (u64)(b * 0x9E3779B1u) << 32 | (a * 0x85EBCA77u);
    }

    u64 MaskedHash(u8* vram, u32 vramSize, u32 addr, u32 size)
    {
        u64 hash = 0;

        while (size > 0)
        {
            u32 pieceSize;
            if (addr + size > vramSize)
                // wraps around, only do the part inside
                pieceSize = vramSize - addr;
            else
                // fits completely inside
                pieceSize = size;

            hash = Hash(&vram[addr], pieceSize, hash);

            addr += pieceSize;
            addr &= (vramSize - 1);
            assert(size >= pieceSize);
            size -= pieceSize;
        }

        return hash;
    }

    bool CheckInvalid(u32 start, u32 size, u64 oldHash, u64* dirty, u8* vram, u32 vramSize)
    {
        u32 startBit = start / VRAMDirtyGranularity;
        u32 bitsCount = ((start + size + VRAMDirtyGranularity - 1) / VRAMDirtyGranularity) - startBit;

        u32 startEntry = startBit >> 6;
        u64 entriesCount = ((startBit + bitsCount + 0x3F) >> 6) - startEntry;
        for (u32 j = startEntry; j < startEntry + entriesCount; j++)
        {
            if (GetRangedBitMask(j, startBit, bitsCount) & dirty[j & ((vramSize / (64*VRAMDirtyGranularity))-1)])
            {
                if (MaskedHash(vram, vramSize, start, size) != oldHash)
                    return true;
            }
        }

        return false;
    }

    bool Update(u8& clrBitmapDirty)
    {
        auto textureDirty = GPU.VRAMDirty_Texture.DeriveState(GPU.VRAMMap_Texture, GPU);
        auto texPalDirty = GPU.VRAMDirty_TexPal.DeriveState(GPU.VRAMMap_TexPal, GPU);

        bool textureChanged = GPU.MakeVRAMFlat_TextureCoherent(textureDirty);
        bool texPalChanged = GPU.MakeVRAMFlat_TexPalCoherent(texPalDirty);

        clrBitmapDirty = 0;

        if (textureChanged || texPalChanged)
        {
            // check if slots 2 and 3 are dirty (for the clear bitmap)
            for (u32 j = (0x40000/(VRAMDirtyGranularity*64)); j < (0x60000/(VRAMDirtyGranularity*64)); j++)
            {
                if (textureDirty.Data[j])
                {
                    clrBitmapDirty |= (1<<0);
                    break;
                }
            }
            for (u32 j = (0x60000/(VRAMDirtyGranularity*64)); j < (0x80000/(VRAMDirtyGranularity*64)); j++)
            {
                if (textureDirty.Data[j])
                {
                    clrBitmapDirty |= (1<<1);
                    break;
                }
            }

            //printf("check invalidation %d\n", TexCache.size());
            for (auto it = Cache.begin(); it != Cache.end();)
            {
                TexCacheEntry& entry = it->second;
                if (textureChanged)
                {
                    for (u32 i = 0; i < 2; i++)
                    {
                        if (CheckInvalid(entry.TextureRAMStart[i], entry.TextureRAMSize[i],
                                entry.TextureHash[i],
                                textureDirty.Data,
                                GPU.VRAMFlat_Texture, sizeof(GPU.VRAMFlat_Texture)))
                            goto invalidate;
                    }
                }

                if (texPalChanged && entry.TexPalSize > 0)
                {
                    if (CheckInvalid(entry.TexPalStart, entry.TexPalSize,
                            entry.TexPalHash,
                            texPalDirty.Data,
                            GPU.VRAMFlat_TexPal, sizeof(GPU.VRAMFlat_TexPal)))
                        goto invalidate;
                }

                it++;
                continue;
            invalidate:
                Retire(entry);

                //printf("invalidating texture %d\n", entry.ImageDescriptor);

                it = Cache.erase(it);
            }

            return true;
        }

        return false;
    }

    void GetTexture(u32 texParam, u32 palBase, TexHandleT& textureHandle, u32& layer, u32*& helper)
    {
        // remove sampling and texcoord gen params
        texParam &= ~0xC00F0000;

        u32 fmt = (texParam >> 26) & 0x7;
        u64 key = texParam;
        if (fmt != 7)
        {
            key |= (u64)palBase << 32;
            if (fmt == 5)
                key &= ~((u64)1 << 29);
        }
        //printf("%" PRIx64 " %" PRIx32 " %" PRIx32 "\n", key, texParam, palBase);

        assert(fmt != 0 && "no texture is not a texture format!");

        auto it = Cache.find(key);

        if (it != Cache.end())
        {
            textureHandle = it->second.Texture.TextureID;
            layer = it->second.Texture.Layer;
            helper = &it->second.LastVariant;
            return;
        }

        u32 widthLog2 = (texParam >> 20) & 0x7;
        u32 heightLog2 = (texParam >> 23) & 0x7;
        u32 width = 8 << widthLog2;
        u32 height = 8 << heightLog2;

        u32 addr = (texParam & 0xFFFF) * 8;

        TexCacheEntry entry = {0};

        entry.TextureRAMStart[0] = addr;
        entry.WidthLog2 = widthLog2;
        entry.HeightLog2 = heightLog2;
        entry.Format = (u32)key & ~0xFFFF;

        if (fmt == 7)
            entry.TextureRAMSize[0] = width*height*2;
        else if (fmt == 5)
        {
            entry.TextureRAMSize[0] = width*height/16*4;
            entry.TextureRAMStart[1] = 0x20000 + ((addr & 0x1FFFC) >> 1) + (addr >= 0x40000 ? 0x10000 : 0);
            entry.TextureRAMSize[1] = width*height/16*2;
        }
        else
            entry.TextureRAMSize[0] = width*height * (fmt == 2 ? 2 : fmt == 3 ? 4 : 8) / 8;
        for (int i = 0; i < 2; i++)
        {
            if (entry.TextureRAMSize[i])
                entry.TextureHash[i] = MaskedHash(GPU.VRAMFlat_Texture, sizeof(GPU.VRAMFlat_Texture),
                    entry.TextureRAMStart[i], entry.TextureRAMSize[i]);
        }
        const u32 palStart = (fmt == 2 ? palBase*8 : palBase*16) & 0x1FFFF;

        if (Revive(entry, palStart))
        {
            textureHandle = entry.Texture.TextureID;
            layer = entry.Texture.Layer;
            helper = &Cache.emplace(std::make_pair(key, entry)).first->second.LastVariant;
            return;
        }

        // apparently a new texture
        if (fmt == 7)
        {
            ConvertBitmapTexture<outputFmt_RGB6A5>(width, height, DecodingBuffer, addr, GPU);
        }
        else if (fmt == 5)
        {
            u32 first, last;
            ConvertCompressedTexture<outputFmt_RGB6A5>(width, height, DecodingBuffer, addr, entry.TextureRAMStart[1], palStart, first, last, GPU);
            entry.TexPalOffset = first;
            entry.TexPalStart = (palStart + first) & 0x1FFFF;
            entry.TexPalSize = last - first;
        }
        else
        {
            u32 palAddr = palStart, numPalEntries;
            switch (fmt)
            {
            case 1: numPalEntries = 32; break;
            case 6: numPalEntries = 8; break;
            case 2: numPalEntries = 4; break;
            case 3: numPalEntries = 16; break;
            case 4: numPalEntries = 256; break;
            }

            /*printf("creating texture | fmt: %d | %dx%d | %08x | %08x\n", fmt, width, height, addr, palAddr);
            svcSleepThread(1000*1000);*/

            entry.TexPalStart = palAddr;
            entry.TexPalSize = numPalEntries*2;

            //assert(entry.TexPalStart+entry.TexPalSize <= 128*1024*1024);

            bool color0Transparent = texParam & (1 << 29);

            switch (fmt)
            {
            case 1: ConvertAXIYTexture<outputFmt_RGB6A5, 3, 5>(width, height, DecodingBuffer, addr, palAddr, GPU); break;
            case 6: ConvertAXIYTexture<outputFmt_RGB6A5, 5, 3>(width, height, DecodingBuffer, addr, palAddr, GPU); break;
            case 2: ConvertNColorsTexture<outputFmt_RGB6A5, 2>(width, height, DecodingBuffer, addr, palAddr, color0Transparent, GPU); break;
            case 3: ConvertNColorsTexture<outputFmt_RGB6A5, 4>(width, height, DecodingBuffer, addr, palAddr, color0Transparent, GPU); break;
            case 4: ConvertNColorsTexture<outputFmt_RGB6A5, 8>(width, height, DecodingBuffer, addr, palAddr, color0Transparent, GPU); break;
            }
        }

        if (entry.TexPalSize)
            entry.TexPalHash = MaskedHash(GPU.VRAMFlat_TexPal, sizeof(GPU.VRAMFlat_TexPal),
                entry.TexPalStart, entry.TexPalSize);

        auto& texArrays = TexArrays[widthLog2][heightLog2];
        auto& freeTextures = FreeTextures[widthLog2][heightLog2];

        if (freeTextures.size() == 0)
        {
            texArrays.resize(texArrays.size()+1);
            TexHandleT& array = texArrays[texArrays.size()-1];

            u32 layers;
            // A loader can pack several textures of one size into a block
            // of a shared atlas, and chooses how many fit.
            if constexpr (requires { TexLoader.Layers(width, height); })
                layers = TexLoader.Layers(width, height);
            else
                layers = std::min<u32>((8*1024*1024) / (width*height*4), 64);

            // allocate new array texture
            //printf("allocating new layer set for %d %d %d %d\n", width, height, texArrays.size()-1, array.ImageDescriptor);
            array = TexLoader.GenerateTexture(width, height, layers);

            for (u32 i = 0; i < layers; i++)
            {
                freeTextures.push_back(TexArrayEntry{array, i});
            }
        }

        TexArrayEntry storagePlace = freeTextures[freeTextures.size()-1];
        freeTextures.pop_back();

        entry.Texture = storagePlace;

        TexLoader.UploadTexture(storagePlace.TextureID, width, height, storagePlace.Layer, DecodingBuffer);
        //printf("using storage place %d %d | %d %d (%d)\n", width, height, storagePlace.TexArrayIdx, storagePlace.LayerIdx, array.ImageDescriptor);

        textureHandle = storagePlace.TextureID;
        layer = storagePlace.Layer;
        helper = &Cache.emplace(std::make_pair(key, entry)).first->second.LastVariant;
    }

    void Reset()
    {
        for (u32 i = 0; i < 8; i++)
        {
            for (u32 j = 0; j < 8; j++)
            {
                for (u32 k = 0; k < TexArrays[i][j].size(); k++)
                    TexLoader.DeleteTexture(TexArrays[i][j][k]);
                TexArrays[i][j].clear();
                FreeTextures[i][j].clear();
            }
        }
        Cache.clear();
        Retired.clear();
        RetiredTexels = 0;
    }

private:
    melonDS::GPU& GPU;

    struct TexArrayEntry
    {
        TexHandleT TextureID;
        u32 Layer;
    };

    struct TexCacheEntry
    {
        u32 LastVariant {}; // very cheap way to make variant lookup faster

        u32 TextureRAMStart[2] {}, TextureRAMSize[2] {};
        u32 TexPalStart {}, TexPalSize {};
        u32 TexPalOffset {}; // from the palette address of the polygon
        u32 Format {}; // the parameters without the address
        u8 WidthLog2 {}, HeightLog2 {};
        TexArrayEntry Texture {};

        u64 TextureHash[2] {};
        u64 TexPalHash {};
    };
    std::unordered_map<u64, TexCacheEntry> Cache;

    // Textures whose memory was overwritten, oldest first. Games stream the
    // pictures of an animation through the same memory, so they come again.
    static constexpr u32 MaxRetired = 256, MaxRetiredTexels = 512*1024;
    std::deque<TexCacheEntry> Retired;
    u32 RetiredTexels = 0;

    static u32 Texels(const TexCacheEntry& entry) { return 64 << (entry.WidthLog2 + entry.HeightLog2); }

    void Retire(const TexCacheEntry& entry)
    {
        Retired.push_back(entry);
        RetiredTexels += Texels(entry);
        while (Retired.size() > MaxRetired || RetiredTexels > MaxRetiredTexels)
        {
            const TexCacheEntry& old = Retired.front();
            RetiredTexels -= Texels(old);
            FreeTextures[old.WidthLog2][old.HeightLog2].push_back(old.Texture);
            Retired.pop_front();
        }
    }

    bool Revive(TexCacheEntry& entry, u32 palStart)
    {
        for (auto it = Retired.rbegin(); it != Retired.rend(); ++it)
        {
            if (it->Format != entry.Format || it->TextureHash[0] != entry.TextureHash[0] ||
                it->TextureHash[1] != entry.TextureHash[1])
                continue;
            const u32 start = (palStart + it->TexPalOffset) & 0x1FFFF;
            if (it->TexPalSize && MaskedHash(GPU.VRAMFlat_TexPal, sizeof(GPU.VRAMFlat_TexPal),
                    start, it->TexPalSize) != it->TexPalHash)
                continue;
            entry.TexPalStart = start;
            entry.TexPalOffset = it->TexPalOffset;
            entry.TexPalSize = it->TexPalSize;
            entry.TexPalHash = it->TexPalHash;
            entry.Texture = it->Texture;
            RetiredTexels -= Texels(entry);
            Retired.erase(std::next(it).base());
            return true;
        }
        return false;
    }

    TexLoaderT TexLoader;

    std::vector<TexArrayEntry> FreeTextures[8][8] {};
    std::vector<TexHandleT> TexArrays[8][8] {};

    u32 DecodingBuffer[1024*1024] {};
};

}

#endif