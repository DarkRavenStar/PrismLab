// Source/Editor/Document.h
// The graph document the editor edits. IDocument is the seam: GraphDocument implements it on Engine/Graph, MockDocument
// (MockDocument.cpp) with plain arrays for comparison and tests. Both keep an undo tree (Engine/Undo).
#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Material/Ir.h"
#include "Ui/GraphView.h"
#include "Ui/Inspector.h"

namespace undo
{
	struct UndoHistory;
} // namespace undo

namespace jobs
{
	struct JobSystem;
} // namespace jobs

namespace core
{
	struct MemoryContext;
} // namespace core

namespace ui
{
	struct LinkInsert;
} // namespace ui

namespace editor
{
	struct NodeType;
	struct SocketDeclaration;

	// Result of compiling the document as a material (material documents only). The renderer consumes it: m_Hlsl is the
	// self-contained text of Source/Material (EvaluateMaterial), m_Parameters one float4 per slot, m_ParameterPlaces where
	// the text reads each slot in its constant buffer.
	struct MaterialResult
	{
		u64 m_Version =
			0; // a new number whenever a successful compile changed the HLSL text (value edits only change m_Parameters)
		// The newest edit compiled. When false the fields below are the last good result, or still the defaults if no compile
		// has succeeded (HasGoodCompile).
		bool m_IsOk = false;
		u32 m_ErrorCount = 0; // diagnostics of the newest edit
		u32 m_InstructionCount = 0;
		f32 m_CompileMs = 0.0f;
		std::string m_Hlsl;
		std::vector<f32> m_Parameters; // 4 floats per slot
		std::vector<material::ParameterPlace> m_ParameterPlaces; // one per slot, belongs to m_Hlsl
		f32 m_BaseColor[3] = {}; // CPU interpreter, centre of the surface (placeholder viewport, tests)
		f32 m_Metalness = 0.0f;
		f32 m_Roughness = 0.0f;
		f32 m_Emission[3] = {};
	};

	// Whether any compile of the document succeeded: m_Version stays 0 until the first one.
	inline bool HasGoodCompile(const MaterialResult& result)
	{
		return result.m_Version != 0;
	}

	// Title of the viewport's CPU placeholder: which compile its sphere shows.
	inline const char* MaterialPreviewTitle(const MaterialResult& result)
	{
		if (result.m_IsOk)
		{
			return "material result";
		}
		return HasGoodCompile(result) ? "material (last good compile)" : "material (does not compile)";
	}

	class IDocument
	{
	public:
		virtual ~IDocument() = default;

		// The application's job system, handed to the document before each Update (documents that do parallel work keep it).
		virtual void SetJobSystem(jobs::JobSystem*) {}

		// The application's memory (persistent heap and per-thread scratch arenas), handed down like the job system.
		virtual void SetMemory(const core::MemoryContext*) {}

		// Rows for the canvas; valid until the next mutating call.
		virtual ui::GraphView View() const = 0;
		virtual const char* Name() const = 0;
		virtual u32 NodeTypeIndex(u32 node) const = 0; // catalogue index
		virtual const std::vector<NodeType>& NodeTypes(
		) const = 0; // the node kinds this document can add (library, search)
		virtual void Update() {} // once per frame: recompile and refresh derived data
		virtual const char* NodeDiagnostic(u32) const
		{
			return nullptr;
		} // compile diagnostic of a node, or nullptr
		virtual const MaterialResult* Material() const
		{
			return nullptr;
		}

		virtual u32 AddNode(u32 kind, ui::Vec2 pos) = 0; // returns the new node index
		// AddNode for a link dragged from `fromSocket` and dropped on empty canvas: the node and its link (FindLinkToNode) are
		// one undo step. When no socket fits, or `fromSocket` is no socket (ui::INVALID_INDEX), the node is added alone.
		virtual u32 AddLinkedNode(u32 kind, ui::Vec2 pos, u32 fromSocket) = 0;
		virtual u32 AddReroute(ui::Vec2 pos, ui::SocketType type) = 0;
		virtual void MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta) = 0;
		// Moves a node by `delta` and puts it into a link (a node dropped on a link): the link gives way to one from its
		// output into the node and one from the node to its input, all as one undo step ("Insert node"). A refused insert
		// (a row that does not exist, type rules, cycle) changes nothing, the node's position included. Returns whether it
		// happened.
		virtual bool InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta) = 0;
		virtual bool Connect(u32 outputSocket, u32 inputSocket) = 0; // replaces a link already feeding the input
		// Removes the links `links`, indices into the current view: one undo step, however many they are. An index past the
		// end or named twice is skipped; with nothing to remove there is no step.
		virtual void DisconnectLinks(std::span<const u32> links) = 0;
		void Disconnect(u32 link)
		{
			DisconnectLinks({ &link, 1 });
		}

		// Moves the link `link` to feed `inputSocket` from `outputSocket` (a link dragged off its input onto another input): one
		// undo step ("Move link"). A refused target (type rules, cycle) changes nothing: the old link stays and the history
		// keeps its length. Returns whether the move happened.
		virtual bool MoveLink(u32 link, u32 outputSocket, u32 inputSocket) = 0;
		virtual void DeleteSelection(std::span<const u8> nodes, std::span<const u8> frames) = 0;
		virtual void ToggleFlag(std::span<const u8> nodes, u32 flag) = 0;
		virtual void SetActiveNode(u32 node) = 0;
		virtual void SetNodeWidth(u32 node, f32 width) = 0; // one undo step per drag
		// Field-level edits of the settings of `node` (editor::NodeSettings, as ui::FieldEdit byte records from the inspector):
		// one undo step per call, merged with the previous step while the same field is dragged. Flags (bool fields) also reach
		// the nodes marked in `selection`. See NodeFieldEdit.h.
		virtual void EditNodeFields(u32 node, std::span<const u8> selection, std::span<const ui::FieldEdit> edits) = 0;
		virtual void SetSocketValue(u32 socket, f32 value) = 0;
		virtual void SetSocketColor(u32 socket, const ui::ColorRgba& color) = 0;
		// Puts the inputs in `sockets` back to the defaults of their node types: one undo step. Sockets CanResetSocket
		// refuses are skipped; with nothing to change there is no step.
		virtual void ResetSocketsToDefault(std::span<const u32> sockets) = 0;
		virtual void WrapInFrame(std::span<const u8> nodes, const char* title) = 0;

		virtual bool CanUndo() const = 0;
		virtual bool CanRedo() const = 0;
		virtual const char* UndoLabel() const = 0; // what Undo would revert, or ""
		virtual const char* RedoLabel() const = 0;
		virtual bool Undo() = 0; // Vim's u: to the parent state
		virtual bool Redo() = 0; // Vim's CTRL-R: down the branch undone last
		virtual u32 Revision() const = 0; // increases with every change

		// The undo tree (Engine/Undo), read only: the History panel draws it. Every state in it can be reached with JumpToStep.
		virtual const undo::UndoHistory* History() const = 0;
		virtual bool JumpToStep(u32 step) = 0; // false when the step does not exist or a domain refused
		virtual void EndCoalescing() = 0; // a drag ended: the next edit of the same field is a new step
		// Saved state: MarkSaved after a successful save; IsModified tells whether the current state differs from it.
		virtual bool IsModified() const = 0;
		virtual void MarkSaved() = 0;
	};

	// What the node type of an input declares for it (its default value or colour), or nullptr: an output, a socket
	// without a value, or a node without a known type. `view` is document.View().
	const SocketDeclaration* FindInputDefault(const IDocument& document, const ui::GraphView& view, u32 socket);

	// True when the input is unlinked and holds something else than that default.
	bool CanResetSocket(const IDocument& document, const ui::GraphView& view, u32 socket);

	// Per input of view node `node`: 1 when a link ends on it. One pass over the links.
	std::vector<u8> FindLinkedInputs(const ui::GraphView& view, u32 node);

	// The inputs of view node `node` that CanResetSocket accepts, as view socket indices in order. `linkedInputs` is
	// FindLinkedInputs of that node. For callers that ask every frame: no search through all nodes and links per input.
	std::vector<u32> FindResettableInputs(
		const IDocument& document,
		const ui::GraphView& view,
		u32 node,
		std::span<const u8> linkedInputs
	);

	// The link from `fromSocket` to view node `node`: to its first socket on the other side that fits. False when none
	// does, or when `fromSocket` is not a socket of another node.
	bool FindLinkToNode(const ui::GraphView& view, u32 node, u32 fromSocket, ui::LinkRow& link);

	// The scene of File > New document: a surface linked to the material output (MakeNewMaterialDocument), which can be
	// saved. The plain-array backend and a build without the material catalogue give the "empty" scene.
	constexpr const char* NEW_DOCUMENT_SCENE = "untitled";

	// Demo scenes by name: "material", "stress", "showcase", "empty". Returns nullptr for an unknown name.
	std::unique_ptr<IDocument> MakeScene(const char* name); // backed by engine::graph
		// useGraph false: the plain-array MockDocument (comparison and tests).
	std::unique_ptr<IDocument> MakeSceneWithBackend(const char* name, bool useGraph);
	const char* const* SceneNames(u32& count);
} // namespace editor
