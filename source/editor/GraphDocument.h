// source/editor/GraphDocument.h
// GraphDocument: the IDocument backed by engine::graph. Topology (nodes, sockets, links, type rules, cycle check) and its
// undo/redo live in graph::Graph; what the graph does not store yet (position, flags, titles, socket defaults, frames)
// lives in a UI sidecar indexed by handle slot. One timeline of undo entries joins both: an entry is one graph command
// group, one sidecar snapshot, or both.
#pragma once

#include <string>
#include <vector>

#include <editor/Document.h>
#include <editor/MockDocument.h>
#include <editor/NodeSettings.h>
#include <editor/NodeFieldEdit.h>
#include <graph/Graph.h>

namespace editor
{
class GraphDocument : public IDocument
{
public:
    // `kinds` (default: the mock catalogue) must outlive the document; `rules` are the socket type rules of the graph
    // (default: every pair ui::AreSocketsCompatible allows, type id = ui::SocketType).
    explicit GraphDocument
    (
        const char* name,
        const std::vector<NodeType>* kinds = nullptr,
        const graph::TypeRules* rules = nullptr
    );
    // Builds the graph from the rows of a mock scene (same indices), then forgets the history.
    GraphDocument(const char* name, const MockGraphRows& source);
    ~GraphDocument() override;
    GraphDocument(const GraphDocument&) = delete;
    GraphDocument& operator=(const GraphDocument&) = delete;

    ui::GraphView View() const override;
    const char* Name() const override
    {
        return m_Name;
    }
    u32 NodeTypeIndex(u32 node) const override;
    const std::vector<NodeType>& NodeTypes() const override
    {
        return *m_Types;
    }

    u32 AddNode(u32 kind, ui::Vec2 pos) override;
    u32 AddReroute(ui::Vec2 pos, ui::SocketType type) override;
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
        return m_Undo.empty() ? "" : LabelOf(m_Undo.back());
    }
    const char* RedoLabel() const override
    {
        return m_Redo.empty() ? "" : LabelOf(m_Redo.back());
    }
    bool Undo() override;
    bool Redo() override;
    u32 Revision() const override
    {
        return m_Revision;
    }

    // Settings of the node at view index `node` as stored (not the decorated row the canvas draws), for saving a document.
    NodeSettings StoredNodeSettings(u32 node) const;
    // The same by node slot (the handle index of the graph node), which does not move when the view list has nodes the
    // description skips (a reroute has no catalogue kind).
    NodeSettings StoredNodeSettingsOfSlot(u32 slot) const;
    // Writes the settings of a node without an undo entry (loading a document; follow with ResetHistory).
    void SetStoredNodeSettings(u32 node, const NodeSettings& settings);

    // The engine graph (read only), for tests and tools.
    const graph::Graph& Graph() const
    {
        return m_Graph;
    }

protected:
    struct Sidecar
    {
        std::vector<ui::NodeRow> m_Nodes;  // by node slot
        std::vector<u32> m_NodeTypes;  // by node slot: catalogue index or ui::NONE
        std::vector<ui::SocketRow> m_Sockets;  // by socket slot
        std::vector<ui::FrameRow> m_Frames;
        std::vector<std::string> m_FrameTitles;
    };

    struct UndoEntry
    {
        const char* m_Label = "";
        bool m_HasGraphStep = false;  // one graph::Undo / Redo
        bool m_HasUiSnapshot = false;  // swap m_Side with m_Snapshot
        Sidecar m_Snapshot;
        NodeFieldChanges m_Fields;  // field-level node edits: the bytes of each changed field, no sidecar copy
        std::string m_FieldLabel;  // label of a field-level entry (m_Label is a literal)
    };

    static const char* LabelOf(const UndoEntry& entry)
    {
        return entry.m_FieldLabel.empty() ? entry.m_Label : entry.m_FieldLabel.c_str();
    }

    void EnsureView() const;
    void PushEntry(const char* label, bool hasGraphStep, bool hasUiSnapshot);
    void RebindFrameTitles();
    void BumpRevision()
    {
        ++m_Revision;
    }
    void GrowSidecar(u32 nodeSlots, u32 socketSlots);
    u32 CreateNode
    (
        const ui::NodeRow& row,
        u32 kind,
        const std::vector<ui::SocketRow>& outputs,
        const std::vector<ui::SocketRow>& inputs,
        const std::vector<graph::SocketTypeId>* outputTypes = nullptr,
        const std::vector<graph::SocketTypeId>* inputTypes = nullptr
    );
    // Subclass hook: adjust the row the canvas sees (thumbnail, error flag) without touching the stored sidecar.
    virtual void DecorateViewNode(u32 viewIndex, graph::NodeHandle node, ui::NodeRow& row) const;
    graph::NodeHandle NodeAt(u32 viewIndex) const;

    const char* m_Name;
    const std::vector<NodeType>* m_Types;
    graph::Graph m_Graph;
    Sidecar m_Sidecar;
    std::vector<UndoEntry> m_Undo;
    std::vector<UndoEntry> m_Redo;
    u32 m_Revision = 1;
    u32 m_CoalesceKey = 0xffffffffu;
    u64 m_FieldCoalesceKey = 0;  // key of the newest field-level undo step, 0 = none (NodeFieldChanges::m_CoalesceKey)

    // View cache, rebuilt when m_Revision changed.
    mutable u32 m_BuiltRevision = 0;
    mutable std::vector<ui::NodeRow> m_ViewNodes;
    mutable std::vector<ui::SocketRow> m_ViewSockets;
    mutable std::vector<ui::LinkRow> m_ViewLinks;
    mutable std::vector<graph::NodeHandle> m_NodeHandles;
    mutable std::vector<graph::SocketHandle> m_SocketHandles;
    mutable std::vector<graph::LinkHandle> m_LinkHandles;
    mutable std::vector<u32> m_ViewNodeTypes;
};
}  // namespace editor
