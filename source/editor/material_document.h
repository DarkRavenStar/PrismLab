// source/editor/material_document.h
// MaterialDocument: the editor's document as a material graph. Node kinds and socket types come from source/material (its
// .meta catalogue), edits go through engine::graph commands (GraphDocument), and every change is compiled again:
// Lower -> Optimize -> HLSL, with diagnostics shown on the offending node and per-node thumbnails computed by the CPU
// interpreter (cached by a content hash of the node's upstream IR, so only dirty nodes are evaluated again).
//
// USAGE (renderer side): `const editor::MaterialResult* m = workspace.m_Doc->Material();` after DrawWorkspace; when
// m->m_Version changed, rebuild the preview pipeline from m->m_Hlsl and upload m->m_Params as the material constant buffer
// (source/material/README.md "Shader API"). While m->m_Ok is false the fields are the last good compile.
#pragma once

#include <array>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <editor/graph_document.h>
#include <material/compiler.h>
#include <ui/Canvas.h>

namespace editor
{
// False in builds without metagen output (cross builds): there is no node catalogue, the material scenes do not exist.
bool MaterialSceneAvailable();
// "pbr": a small OpenPBR material (checker, tint, Fresnel, roughness). "pbr_error": the same with the output unlinked,
// to show a diagnostic on a node. nullptr for other names or when MaterialSceneAvailable() is false.
std::unique_ptr<IDocument> MakeMaterialScene(const char* name);

class MaterialDocument final : public GraphDocument
{
public:
    static constexpr u32 THUMB_SIZE = 12;  // samples per side

    MaterialDocument(const char* name, const std::vector<NodeKind>* kinds, const graph::TypeRules* rules);

    void Update() override;
    const MaterialResult* Material() const override
    {
        return &m_Result;
    }
    const char* NodeMessage(u32 node) const override;
    u32 AddReroute(ui::Vec2, ui::SocketType) override
    {
        return ui::INVALID_INDEX;  // material graphs have no reroute kind yet
    }

    // Scene building helpers (no undo entries when followed by ResetHistory).
    u32 Put(const char* kindName, ui::Vec2 pos);
    bool Link(u32 fromNode, const char* output, u32 toNode, const char* input);
    void SetInput(u32 node, const char* input, f32 value);
    void SetInputColor(u32 node, const char* input, const ui::ColorRgba& color);
    void ResetHistory();

    // Number of thumbnails evaluated by the last Update (tests: unchanged nodes are not evaluated again).
    u32 LastThumbnailEvaluations() const
    {
        return m_LastEvaluations;
    }

protected:
    void DecorateViewNode(u32 viewIndex, graph::NodeHandle node, ui::NodeRow& row) const override;

private:
    using Thumb = std::array<u32, THUMB_SIZE * THUMB_SIZE>;

    u32 FindInput(u32 node, const char* input) const;
    void BuildThumbnails(const material::Ir& ir);

    u32 m_CompiledRevision = 0;
    MaterialResult m_Result;
    std::vector<std::string> m_Messages;  // by node slot
    std::unordered_map<u64, Thumb> m_Cache;  // content hash of a node's result -> its thumbnail
    std::vector<const Thumb*> m_NodeThumb;  // by node slot, null = none
    std::vector<u32> m_NodeSphere;  // by node slot: packed surface colour + 1, 0 = not a surface node
    u32 m_LastEvaluations = 0;
};
}  // namespace editor
