/*
    Copyright 2016-2026 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

#ifndef GPU3D_H
#define GPU3D_H

#include <array>
#include <vector>
#include <memory>

#include "Savestate.h"
#include "FIFO.h"

namespace melonDS
{
class GPU;

struct Vertex
{
    s32 Position[4];
    s32 Color[3];
    s16 TexCoords[2];

    bool Clipped;
    u8 Outside; // one bit for each plane of the view volume

    // final vertex attributes.
    // allows them to be reused in polygon strips.

    s32 FinalPosition[2];
    s32 FinalColor[3];

    // hi-res position (4-bit fractional part)
    // TODO maybe: hi-res color? (that survives clipping)
    // The NDS_ONLY build has no renderer for it and keeps the depth of
    // Z-buffered polygons in the first word instead.
    s32 HiresPosition[2];

    void DoSavestate(Savestate* file) noexcept;
};

struct Polygon
{
    Vertex* Vertices[10];
    u32 NumVertices;

    s32 FinalZ[10];
    s32 FinalW[10];
    bool WBuffer;

    u32 Attr;
    u32 TexParam;
    u32 TexPalette;

    bool Degenerate;

    bool FacingView;
    bool Translucent;

    bool IsShadowMask;
    bool IsShadow;

    int Type; // 0=regular 1=line

    u32 VTop, VBottom; // vertex indices
    s32 YTop, YBottom; // Y coords
    s32 XTop, XBottom; // associated X coords

    u32 SortKey;

    void DoSavestate(Savestate* file) noexcept;
};

class Renderer3D;
class NDS;

#ifdef MELONDS_NDS_ONLY
// Vertex and polygon RAM. Cache misses cost more than anything else on the
// phone, so it only holds what the GPU needs. GPU3D::Expand() makes the
// structures above from it for the software renderer.
struct GeoVertex
{
    s16 X, Y;
    s32 W;
    u8 Color[3]; // 6 bits each
    bool Clipped;
    s32 Z; // not valid with a W buffer
    s16 S, T;
};

struct GeoPolygon
{
    enum : u8 { WBuffer = 1, Degenerate = 2, FacingView = 4, Translucent = 8, ShadowMask = 16, Shadow = 32,
                SolidTexels = 64 }; // translucent only by its texture

    u32 Attr, TexParam, TexPalette, SortKey;
    u8 NumVertices, Type, Flags, Unused;
    u16 Base;     // the vertices are at Base + Offset[i]
    s8 Offset[10];
};
static_assert(sizeof(GeoVertex) == 20 && sizeof(GeoPolygon) == 32);

// What the polygons of a frame have in common
struct GeoSummary
{
    u32 Kinds = 0;             // Flags of all
    u32 Modes = 0;             // a bit for each value of the polygon mode
    u32 NearW = 0xFFFFFFFF;    // least W of the W-buffered ones
    s32 FoggyDepth = -1;       // greatest depth of those with fog
    u32 Opaque = 0;            // this many at least come first in the order
};

// A display list that comes again without a change. The renderer keeps its
// vertices and lets the GPU transform and light them, so the geometry engine
// only notes where it goes in a frame.
struct GeoMesh
{
    enum : u8 { Fixed, Lit, Inherited }; // where the color comes from
    struct Point
    {
        s16 X, Y, Z, S, T;
        u16 Color;
        s8 Normal[3];
        u8 Kind : 2, Place : 6; // which of the matrices
        u8 Light;               // the one that was there with the normal
        u8 Unused;
    };
    // Matrices that a list takes from the stack, and the one it starts with
    static constexpr u32 MaxPlaces = 16;
    // A copy in the vertex buffer of the renderer
    struct Copy
    {
        u32 TexParam, TexPalette, Attr, Place, Wrap;
        s32 Tex[6];
        u32 Base, Frame, Epoch;
        u8 Slots[MaxPlaces]; // in the uniforms, for each matrix
    };
    std::vector<Point> Points;
    std::vector<u16> Indices; // triangles as seen from the front
    std::vector<Copy> Copies;
    u32 Frame = 0;     // last use
    u32 Places = 0;
    u32 Polygons = 0;
    u8 Kinds = 0;      // a bit for each kind
    bool Textured = false; // has texture coordinates from the first vertex on
};
// What meshes with the same place and light have in common
struct GeoState
{
    s32 Rows[4][4]; // like GPU3D::ClipRows
    static constexpr u32 MaxLights = 2;
    s32 Base[3], Diffuse[MaxLights][3], Vector[MaxLights][3];
    s32 X, Y, Width, Height;
};
struct GeoInstance
{
    GeoMesh* Mesh;
    u32 First; // of the numbers in GeoFrame::Places
    u32 Attr, TexParam, TexPalette;
    s32 Tex[6]; // of the texture matrix if it applies to the coordinates
};
struct GeoFrame
{
    std::vector<GeoState> States;
    std::vector<GeoInstance> Instances;
    std::vector<u16> Places; // states of the matrices of each instance
    void Clear() noexcept { States.clear(); Instances.clear(); Places.clear(); }
};
#endif

class GPU3D
{
public:
    GPU3D(melonDS::GPU& gpu) noexcept;
    ~GPU3D() noexcept = default;
    void Reset() noexcept;

    void DoSavestate(Savestate* file) noexcept;

    void SetEnabled(bool geometry, bool rendering) noexcept;

#ifdef MELONDS_NDS_ONLY
    // The engine is infinitely fast: a command runs as soon as its last
    // parameter arrives. Only commands that follow a buffer swap wait in
    // the FIFO, until the swap takes place at VBlank.
    // Takes a stream of packed commands and returns the words consumed,
    // fewer than count once the FIFO has filled up.
    u32 Feed(const u32* words, u32 count) noexcept;
    // Same for a transfer from memory, which is often a display list that
    // comes again in every frame. Lists outside the view are skipped.
    u32 FeedList(const u32* words, u32 count) noexcept;
    void Command(u32 cmd, u32 param) noexcept;
    void Run() noexcept {}
    void Drain() noexcept;
#else
    s32 CyclesToRunFor() const noexcept;
    void Run() noexcept;
#endif
    void CheckFIFOIRQ() noexcept;
    void CheckFIFODMA() noexcept;

    void VBlank() noexcept;

    void SetRenderXPos(u16 xpos, u16 mask) noexcept;
    [[nodiscard]] u16 GetRenderXPos() const noexcept { return RenderXPos; }

    void WriteToGXFIFO(u32 val) noexcept;

    u8 Read8(u32 addr) noexcept;
    u16 Read16(u32 addr) noexcept;
    u32 Read32(u32 addr) noexcept;
    void Write8(u32 addr, u8 val) noexcept;
    void Write16(u32 addr, u16 val) noexcept;
    void Write32(u32 addr, u32 val) noexcept;

private:

    typedef union
    {
        u64 _contents;
        struct
        {
            u32 Param;
            u8 Command;
        };

    } CmdFIFOEntry;

    void UpdateClipMatrix() noexcept;
    void ResetRenderingState() noexcept;
#ifdef MELONDS_NDS_ONLY
    void Execute(u32 cmd, const u32* params) noexcept;
    void Accept(u32 cmd, u32 param) noexcept;
    void Enqueue(u32 cmd, u32 param) noexcept;
    struct DisplayList;
    bool SkipList(DisplayList& list) noexcept;
    bool CanKeep(DisplayList& list) noexcept;
    bool NoteBox(const DisplayList& list, u32 part, GeoState& state, u32& nearW, s32& depth) noexcept;
    static DisplayList* Lists() noexcept;
    void ForgetLists() noexcept;
    void SweepMeshes() noexcept;
    void SubmitPolygon(Vertex* const* source, u32 beyond) noexcept;
    void SortPolygons() noexcept;
    void SelectBank() noexcept;
    void DoSavestateGeometry(Savestate* file) noexcept;
    void CompletePrimitive() noexcept;
    void SubmitVertex(u32 xy, u32 z) noexcept;
    void LatchAttributes() noexcept;
    void PrepareLights() noexcept;
    void PrepareLightVectors() noexcept;
    void Light(u32 normal) noexcept;
    void ProjectSlowly(Vertex* v, u32 xy, u32 z) noexcept;
    void DirtyClipMatrix() noexcept { ClipMatrixDirty = VertexSlow = LightVectorsDirty = true; }
    void SetLatchColor(u32 color) noexcept
    {
        Latch.Color[0] = ((color & 0x1F) << 12) + 0xFFF;
        Latch.Color[1] = ((color & 0x3E0) << 7) + 0xFFF;
        Latch.Color[2] = ((color & 0x7C00) << 2) + 0xFFF;
    }
    void AddCycles(s32) noexcept {}
    void StallPolygonPipeline(s32, s32) noexcept {}
#else
    void DirtyClipMatrix() noexcept { ClipMatrixDirty = true; }
    void AddCycles(s32 num) noexcept;
    void NextVertexSlot() noexcept;
    void StallPolygonPipeline(s32 delay, s32 nonstalldelay) noexcept;
#endif
#ifndef MELONDS_NDS_ONLY
    void SubmitPolygon() noexcept;
    void CalculateLighting() noexcept;
#endif
    void SubmitVertex() noexcept;
    void BoxTest(const u32* params) noexcept;
    void PosTest() noexcept;
    void VecTest(u32 param) noexcept;
#ifdef MELONDS_NDS_ONLY
    void VertexPipelineSubmitCmd() noexcept {}
    void VertexPipelineCmdDelayed6() noexcept {}
    void VertexPipelineCmdDelayed8() noexcept {}
    void VertexPipelineCmdDelayed4() noexcept {}
#else
    void ExecuteCommand() noexcept;
    void CmdFIFOWrite(const CmdFIFOEntry& entry) noexcept;
    CmdFIFOEntry CmdFIFORead() noexcept;
    void FinishWork(s32 cycles) noexcept;
    void VertexPipelineSubmitCmd() noexcept
    {
        // vertex commands 0x24, 0x25, 0x26, 0x27, 0x28
        if (!(VertexSlotsFree & 0x1)) NextVertexSlot();
        else                          AddCycles(1);
        NormalPipeline = 0;
    }

    void VertexPipelineCmdDelayed6() noexcept
    {
        // commands 0x20, 0x30, 0x31, 0x72 that can run 6 cycles after a vertex
        if (VertexPipeline > 2) AddCycles((VertexPipeline - 2) + 1);
        else                    AddCycles(NormalPipeline + 1);
        NormalPipeline = 0;
    }

    void VertexPipelineCmdDelayed8() noexcept
    {
        // commands 0x29, 0x2A, 0x2B, 0x33, 0x34, 0x41, 0x60, 0x71 that can run 8 cycles after a vertex
        if (VertexPipeline > 0) AddCycles(VertexPipeline + 1);
        else                    AddCycles(NormalPipeline + 1);
        NormalPipeline = 0;
    }

    void VertexPipelineCmdDelayed4() noexcept
    {
        // all other commands can run 4 cycles after a vertex
        // no need to do much here since that is the minimum
        AddCycles(NormalPipeline + 1);
        NormalPipeline = 0;
    }
#endif

public:
    melonDS::NDS& NDS;
    melonDS::GPU& GPU;

    FIFO<CmdFIFOEntry, 256> CmdFIFO {};
    FIFO<CmdFIFOEntry, 4> CmdPIPE {};

    FIFO<CmdFIFOEntry, 64> CmdStallQueue {};
#ifdef MELONDS_NDS_ONLY
    // Commands of a block that keeps storing after the FIFO has filled up
    std::vector<CmdFIFOEntry> CmdOverflow;
#endif

    u32 ZeroDotWLimit = 0xFFFFFF;

    u32 GXStat = 0;

    u32 ExecParams[32] {};
    u32 ExecParamCount = 0;

    s32 CycleCount = 0;
    s32 VertexPipeline = 0;
    s32 NormalPipeline = 0;
    s32 PolygonPipeline = 0;
    s32 VertexSlotCounter = 0;
    u32 VertexSlotsFree = 0;

    u32 NumPushPopCommands = 0;
    u32 NumTestCommands = 0;


    u32 MatrixMode = 0;

    s32 ProjMatrix[16] {};
    s32 PosMatrix[16] {};
    s32 VecMatrix[16] {};
    s32 TexMatrix[16] {};

    s32 ClipMatrix[16] {};
    bool ClipMatrixDirty = false;
#ifdef MELONDS_NDS_ONLY
    // One row for each result: three factors with 16 fractional bits and
    // the translation. Not valid if a factor is too large for that.
    s32 ClipRows[4][4] {};
    // Attributes of the next vertex in the layout of Vertex
    struct
    {
        s32 Color[3];
        alignas(4) s16 TexCoords[2];
    } Latch {};
    // Project() needs the two above side by side. What each vertex needs
    // follows, within the reach of short offsets.
    bool ClipRowsValid = false;
    bool TexGenVertex = false; // texture coordinates from the position
    bool VertexSlow = true;    // not just a product with ClipRows
    bool LightsDirty = true;
    bool LightVectorsDirty = true;
    bool ScreenDirty = true;
    u32 PolygonMode = 0;
    u32 VertexNumInPoly = 0;
    // Order of the vertices, so that strips do not have to copy them
    Vertex* TempVertices[4] {&TempVertexBuffer[0], &TempVertexBuffer[1], &TempVertexBuffer[2], &TempVertexBuffer[3]};
    u32 TexParam = 0;
    alignas(4) s16 RawTexCoords[2] {};
    alignas(4) s16 CurVertex[3] {};
    // Products of the lights that are on with the material
    struct
    {
        s32 Base[3];
        u32 Count;
        struct { s32 Diffuse[3], Vector[3], Specular[3], Recip, Index; } On[4];
        bool Shiny;
        // The last normal and what came out, for games that repeat it
        u32 Normal;
        s32 Color[3];
    } Lights {};
    // Viewport transform. The members are in the order of FinishVertex.
    struct Screen
    {
        double One, Bias, Width, Height, Depth;
        s32 X, Y;
        u32 WBuffer;
    } CurScreen {};
#endif

    u32 Viewport[6] {};

    s32 ProjMatrixStack[16] {};
    s32 PosMatrixStack[32][16] {};
    s32 VecMatrixStack[32][16] {};
    s32 TexMatrixStack[16] {};
    s32 ProjMatrixStackPointer = 0;
    s32 PosMatrixStackPointer = 0;
    s32 TexMatrixStackPointer = 0;

    u32 NumCommands = 0;
    u32 CurCommand = 0;
    u32 ParamCount = 0;
    u32 TotalParams = 0;
    // The port of VTX_16 has got the first of its two words
    u32 PortHalf = 0;

    bool GeometryEnabled = false;
    bool RenderingEnabled = false;

    u32 DispCnt = 0;
    u8 AlphaRefVal = 0;
    u8 AlphaRef = 0;

    u16 ToonTable[32] {};
    u16 EdgeTable[8] {};

    u32 FogColor = 0;
    u32 FogOffset = 0;
    u8 FogDensityTable[32] {};

    u32 ClearAttr1 = 0;
    u32 ClearAttr2 = 0;

    u32 RenderDispCnt = 0;
    u8 RenderAlphaRef = 0;

    u16 RenderToonTable[32] {};
    u16 RenderEdgeTable[8] {};

    u32 RenderFogColor = 0;
    u32 RenderFogOffset = 0;
    u32 RenderFogShift = 0;
    u8 RenderFogDensityTable[34] {};

    u32 RenderClearAttr1 = 0;
    u32 RenderClearAttr2 = 0;

    bool RenderFrameIdentical = false; // not part of the hardware state, don't serialize

    u16 RenderXPos = 0;

    bool AbortFrame = false;

    u64 Timestamp = 0;


#ifndef MELONDS_NDS_ONLY
    u32 PolygonMode = 0;
    s16 CurVertex[3] {};
    s16 RawTexCoords[2] {};
#endif
    u8 VertexColor[3] {}; // Latch holds these two with MELONDS_NDS_ONLY
    s16 TexCoords[2] {};
    s16 Normal[3] {};

    s16 LightDirection[4][3] {};
    s32 SpecRecip[4] {};
    u8 LightColor[4][3] {};
    u8 MatDiffuse[3] {};
    u8 MatAmbient[3] {};
    u8 MatSpecular[3] {};
    u8 MatEmission[3] {};

    bool UseShininessTable = false;
    u8 ShininessTable[128] {};

    u32 PolygonAttr = 0;
    u32 CurPolygonAttr = 0;

#ifndef MELONDS_NDS_ONLY
    u32 TexParam = 0;
#endif
    u32 TexPalette = 0;

    s32 PosTestResult[4] {};
    s16 VecTestResult[3] {};

    Vertex TempVertexBuffer[4] {};
#ifdef MELONDS_NDS_ONLY
    // The display list that is being sent
    DisplayList* CurList = nullptr;
    const u32* ListEnd = nullptr;
    u32 ListLength = 0;
    // Rest of a list that has been found to be invisible
    const u32* HiddenNext = nullptr;
    u32 HiddenWords = 0;
#else
    u32 VertexNumInPoly = 0;
#endif
    u32 VertexNum = 0;
    u32 NumConsecutivePolygons = 0;
#ifdef MELONDS_NDS_ONLY
    const GeoPolygon* LastStripPolygon = nullptr;
    GeoVertex* CurVertexRAM = nullptr;
    GeoPolygon* CurPolygonRAM = nullptr;
    GeoSummary Summary {};
    // Polygons and vertices of the frame to draw, and the order of the polygons
    const GeoVertex* RenderVertices = nullptr;
    const GeoPolygon* RenderPolygons = nullptr;
    GeoSummary RenderSummary {};
    // Display lists that the renderer has a copy of, apart from the polygons
    // above. KeepMeshes tells whether the renderer can draw them.
    GeoFrame Frames[2];
    GeoFrame* CurFrame = &Frames[0];
    const GeoFrame* RenderFrame = &Frames[1];
    bool KeepMeshes = false;
    u32 MeshFrame = 0, MeshPolygons = 0, MeshPoints = 0;
    u16 RenderOrder[2048] {};
    // Fills RenderPolygonRAM
    void Expand() noexcept;
#else
    Polygon* LastStripPolygon = nullptr;
    Vertex VertexRAM[6144 * 2] {};
    Polygon PolygonRAM[2048 * 2] {};

    Vertex* CurVertexRAM = nullptr;
    Polygon* CurPolygonRAM = nullptr;
#endif
    u32 NumOpaquePolygons = 0;
    u32 NumVertices = 0;
    u32 NumPolygons = 0;
    u32 CurRAMBank = 0;

    std::array<Polygon*,2048> RenderPolygonRAM {};
    u32 RenderNumPolygons = 0;

    u32 FlushRequest = 0;
    u32 FlushAttributes = 0;
};

class Renderer3D
{
public:
    explicit Renderer3D(melonDS::GPU3D& gpu3D) : GPU(gpu3D.GPU), GPU3D(gpu3D) {}
    virtual ~Renderer3D() = default;

    Renderer3D(const Renderer3D&) = delete;
    Renderer3D& operator=(const Renderer3D&) = delete;
    virtual bool Init() { return true; }
    virtual void Reset() = 0;

    virtual void RenderFrame() = 0;
    virtual void FinishRendering() {}
    virtual void RestartFrame() {};

    // return one scanline of the framebuffer, with X scroll applied
    // this is used in software renderers
    virtual u32* GetLine(int line) = 0;

    virtual bool NeedsShaderCompile() { return false; }
    virtual void ShaderCompileStep(int& current, int& count) {}

protected:
    melonDS::GPU& GPU;
    melonDS::GPU3D& GPU3D;
};

}

#endif
