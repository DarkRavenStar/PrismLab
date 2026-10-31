// source/editor/document.h
// The graph document the editor edits. IDocument is the seam: MockDocument (document_mock.cpp) implements it with plain
// arrays and snapshot undo until engine/graph lands; the real document then implements the same calls with commands.
#pragma once

#include <memory>
#include <span>

#include <core/types.h>
#include <ui/graph_view.h>

namespace editor
{
class IDocument
{
public:
    virtual ~IDocument() = default;

    // Rows for the canvas; valid until the next mutating call.
    virtual ui::GraphView View() const = 0;
    virtual const char* Name() const = 0;
    virtual u32 KindOf(u32 node) const = 0;  // catalogue index

    virtual u32 AddNode(u32 kind, ui::Vec2 pos) = 0;  // returns the new node index
    virtual u32 AddReroute(ui::Vec2 pos, ui::SocketType type) = 0;
    virtual void MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta) = 0;
    virtual bool Connect(u32 outputSocket, u32 inputSocket) = 0;  // replaces a link already feeding the input
    virtual void Disconnect(u32 link) = 0;
    virtual void DeleteSelection(std::span<const u8> nodes, std::span<const u8> frames) = 0;
    virtual void ToggleFlag(std::span<const u8> nodes, u32 flag) = 0;
    virtual void SetActive(u32 node) = 0;
    virtual void SetNodeWidth(u32 node, f32 width) = 0;  // one undo step per drag
    virtual void SetSocketValue(u32 socket, f32 value) = 0;
    virtual void SetSocketColor(u32 socket, u32 rgb) = 0;
    virtual void WrapInFrame(std::span<const u8> nodes, const char* title) = 0;

    virtual bool CanUndo() const = 0;
    virtual bool CanRedo() const = 0;
    virtual const char* UndoLabel() const = 0;  // what Undo would revert, or ""
    virtual const char* RedoLabel() const = 0;
    virtual bool Undo() = 0;
    virtual bool Redo() = 0;
    virtual u32 Revision() const = 0;  // increases with every change
};

// Demo scenes by name: "material", "stress", "showcase", "empty". Returns nullptr for an unknown name.
std::unique_ptr<IDocument> MakeScene(const char* name);  // backed by engine::graph
    // useGraph false: the plain-array MockDocument (comparison and tests).
std::unique_ptr<IDocument> MakeSceneWithBackend(const char* name, bool useGraph);
const char* const* SceneNames(u32& count);
}  // namespace editor
