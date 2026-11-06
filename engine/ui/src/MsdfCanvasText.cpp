// engine/ui/src/MsdfCanvasText.cpp
// Dear ImGui adapter of the MSDF text: see ui/MsdfCanvasText.h.
#include <algorithm>

#include <ui/MsdfCanvasText.h>

namespace ui
{
namespace
{
// Cuts an axis-aligned glyph quad (vertices 0 top-left, 2 bottom-right) at a clip rectangle and gives the cut quad's uv with it.
// Returns false when nothing is left.
bool ClipQuad(const TextVertex* quad, const ImVec4& clip, ImVec2 positions[4], ImVec2 uvs[4])
{
    const f32 left = std::max(quad[0].m_X, clip.x);
    const f32 right = std::min(quad[2].m_X, clip.z);
    const f32 top = std::max(quad[0].m_Y, clip.y);
    const f32 bottom = std::min(quad[2].m_Y, clip.w);
    if (left >= right || top >= bottom)
    {
        return false;
    }
    const f32 width = quad[2].m_X - quad[0].m_X;
    const f32 height = quad[2].m_Y - quad[0].m_Y;
    const f32 u0 = quad[0].m_U + (quad[2].m_U - quad[0].m_U) * (left - quad[0].m_X) / width;
    const f32 u1 = quad[0].m_U + (quad[2].m_U - quad[0].m_U) * (right - quad[0].m_X) / width;
    const f32 v0 = quad[0].m_V + (quad[2].m_V - quad[0].m_V) * (top - quad[0].m_Y) / height;
    const f32 v1 = quad[0].m_V + (quad[2].m_V - quad[0].m_V) * (bottom - quad[0].m_Y) / height;
    positions[0] = ImVec2(left, top);
    positions[1] = ImVec2(right, top);
    positions[2] = ImVec2(right, bottom);
    positions[3] = ImVec2(left, bottom);
    uvs[0] = ImVec2(u0, v0);
    uvs[1] = ImVec2(u1, v0);
    uvs[2] = ImVec2(u1, v1);
    uvs[3] = ImVec2(u0, v1);
    return true;
}
}  // namespace

f32 PixelsPerEmForLineHeight(const MsdfAtlas& atlas, f32 lineHeight)
{
    const f32 heightEm = atlas.m_AscentEm - atlas.m_DescentEm;
    return heightEm > 0.0f ? lineHeight / heightEm : lineHeight;
}

f32 MsdfTextWidth(const MsdfTextBackend& backend, f32 lineHeight, const char* text)
{
    return MeasureTextWidth(*backend.m_Atlas, text, PixelsPerEmForLineHeight(*backend.m_Atlas, lineHeight));
}

void AddMsdfText(
    ImDrawList* drawList,
    const MsdfTextBackend& backend,
    f32 lineHeight,
    ImVec2 position,
    u32 color,
    const char* text,
    const ImVec4* clip
)
{
    if (text == nullptr || *text == '\0' || (color >> 24) == 0)
    {
        return;
    }
    const MsdfAtlas& atlas = *backend.m_Atlas;
    const f32 pixelsPerEm = PixelsPerEmForLineHeight(atlas, lineHeight);
    const f32 baseline = position.y + atlas.m_AscentEm * pixelsPerEm;
    std::vector<TextVertex>& quads = backend.m_Scratch;
    quads.clear();
    AppendTextQuads
    (
        atlas,
        text,
        pixelsPerEm,
        position.x,
        baseline,
        color,
        StyleReachEm(ClampTextStyle(atlas, backend.m_Style)),
        quads
    );
    if (quads.empty())
    {
        return;
    }
    drawList->AddCallback(backend.m_BeginCallback, const_cast<MsdfTextBackend*>(&backend));
    drawList->PushTexture(ImTextureRef(backend.m_AtlasTexture));
    drawList->PrimReserve
    (
        static_cast<int>(quads.size() / VERTICES_PER_GLYPH * INDICES_PER_GLYPH),
        static_cast<int>(quads.size())
    );
    for (size_t first = 0; first + VERTICES_PER_GLYPH <= quads.size(); first += VERTICES_PER_GLYPH)
    {
        const TextVertex* quad = &quads[first];
        ImVec2 positions[4];
        ImVec2 uvs[4];
        if (clip != nullptr)
        {
            if (!ClipQuad(quad, *clip, positions, uvs))
            {
                // Keep the reserved geometry valid: an empty quad costs nothing.
                const ImVec2 none(quad[0].m_X, quad[0].m_Y);
                drawList
                    ->PrimQuadUV(none, none, none, none, ImVec2(0, 0), ImVec2(0, 0), ImVec2(0, 0), ImVec2(0, 0), color);
                continue;
            }
        }
        else
        {
            for (u32 i = 0; i < VERTICES_PER_GLYPH; ++i)
            {
                positions[i] = ImVec2(quad[i].m_X, quad[i].m_Y);
                uvs[i] = ImVec2(quad[i].m_U, quad[i].m_V);
            }
        }
        drawList
            ->PrimQuadUV(positions[0], positions[1], positions[2], positions[3], uvs[0], uvs[1], uvs[2], uvs[3], color);
    }
    drawList->PopTexture();
    drawList->AddCallback(backend.m_EndCallback, const_cast<MsdfTextBackend*>(&backend));
}
}  // namespace ui
