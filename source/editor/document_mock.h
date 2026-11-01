// source/editor/document_mock.h
// MockDocument: plain arrays behind IDocument, snapshot undo. Used by the demo scenes (scenes.cpp).
#pragma once

#include <string>
#include <vector>

#include <editor/catalogue.h>
#include <editor/document.h>

namespace editor
{
    // Frame titles need stable storage because FrameRow holds a const char*.
struct MockData
{
    std::vector<ui::NodeRow> m_Nodes;
    std::vector<u32> m_Kinds;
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
    u32 KindOf(u32 node) const override
    {
        return m_Data.m_Kinds[node];
    }
    const std::vector<NodeKind>& Kinds() const override
    {
        return Catalogue();
    }

    u32 AddNode(u32 kind, ui::Vec2 pos) override;
    u32 AddReroute(ui::Vec2 pos, ui::SocketType type) override;
    void MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta) override;
    bool Connect(u32 outputSocket, u32 inputSocket) override;
    void Disconnect(u32 link) override;
    void DeleteSelection(std::span<const u8> nodes, std::span<const u8> frames) override;
    void ToggleFlag(std::span<const u8> nodes, u32 flag) override;
    void SetActive(u32 node) override;
    void SetNodeWidth(u32 node, f32 width) override;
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
    u32 AddFrame(const char* title, ui::Vec2 pos, ui::Vec2 size, u8 level);
    void Reset();  // forget undo history after building a scene
    MockData& Data()
    {
        return m_Data;
    }

private:
    struct Snapshot
    {
        MockData m_Data;
        const char* m_Label = "";
    };

    void PushUndo(const char* label);
    void Rebind();  // FrameRow titles point into m_FrameTitles; fix them after copies

    const char* m_Name;
    MockData m_Data;
    std::vector<Snapshot> m_Undo;
    std::vector<Snapshot> m_Redo;
    u32 m_Revision = 0;
    u32 m_CoalesceSocket = 0xffffffffu;  // socket whose value edit started the newest undo step
};
}  // namespace editor
