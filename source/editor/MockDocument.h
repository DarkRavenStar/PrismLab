// source/editor/MockDocument.h
// MockDocument: plain arrays behind IDocument, snapshot undo. Used by the demo scenes (DemoScenes.cpp).
#pragma once

#include <string>
#include <vector>

#include <editor/Document.h>
#include <editor/NodeFieldEdit.h>
#include <editor/MockNodeTypes.h>

namespace editor
{
    // Frame titles need stable storage because FrameRow holds a const char*.
struct MockGraphRows
{
    std::vector<ui::NodeRow> m_Nodes;
    std::vector<u32> m_NodeTypes;
    std::vector<ui::SocketRow> m_Sockets;
    std::vector<ui::LinkRow> m_Links;
    std::vector<ui::FrameRow> m_Frames;
    std::vector<std::string> m_FrameTitles;
};

class MockDocument final : public IDocument
{
public:
    explicit MockDocument(const char* name)
        : m_Name(name)
    {
    }

    ui::GraphView View() const override;
    const char* Name() const override
    {
        return m_Name;
    }
    u32 NodeTypeIndex(u32 node) const override
    {
        return m_Rows.m_NodeTypes[node];
    }
    const std::vector<NodeType>& NodeTypes() const override
    {
        return MockNodeTypes();
    }

    u32 AddNode(u32 kind, ui::Vec2 position) override;
    u32 AddReroute(ui::Vec2 position, ui::SocketType type) override;
    void MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta) override;
    bool Connect(u32 outputSocket, u32 inputSocket) override;
    void Disconnect(u32 link) override;
    void DeleteSelection(std::span<const u8> nodes, std::span<const u8> frames) override;
    void ToggleFlag(std::span<const u8> nodes, u32 flag) override;
    void SetActiveNode(u32 node) override;
    void SetNodeWidth(u32 node, f32 width) override;
    void EditNodeFields(u32 node, std::span<const u8> selection, std::span<const ui::FieldEdit> edits) override;
    void SetSocketValue(u32 socket, f32 value) override;
    void SetSocketColor(u32 socket, const ui::ColorRgba& color) override;
    void WrapInFrame(std::span<const u8> nodes, const char* title) override;

    bool CanUndo() const override
    {
        return !m_Undo.empty();
    }
    bool CanRedo() const override
    {
        return !m_Redo.empty();
    }
    const char* UndoLabel() const override
    {
        return m_Undo.empty() ? "" : m_Undo.back().m_Label;
    }
    const char* RedoLabel() const override
    {
        return m_Redo.empty() ? "" : m_Redo.back().m_Label;
    }
    bool Undo() override;
    bool Redo() override;
    u32 Revision() const override
    {
        return m_Revision;
    }

    // Scene building (no undo entry, no revision bump semantics beyond the bump).
    u32 AddFrame(const char* title, ui::Vec2 position, ui::Vec2 size, u8 level);
    void ResetHistory();  // forget undo history after building a scene
    MockGraphRows& Rows()
    {
        return m_Rows;
    }

private:
    struct Snapshot
    {
        MockGraphRows m_Data;
        const char* m_Label = "";
    };

    void PushUndo(const char* label);
    void RebindFrameTitles();  // FrameRow titles point into m_FrameTitles; fix them after copies

    const char* m_Name;
    MockGraphRows m_Rows;
    std::vector<Snapshot> m_Undo;
    std::vector<Snapshot> m_Redo;
    u32 m_Revision = 0;
    u32 m_CoalesceKey = 0xffffffffu;  // socket whose value edit started the newest undo step
};
}  // namespace editor
