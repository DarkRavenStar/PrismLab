// Source/Editor/Document.h
// The graph document the editor edits. IDocument is the seam: GraphDocument implements it on Source/Graph, MockDocument
// (MockDocument.cpp) with plain arrays for comparison and tests. Both keep an undo tree (Source/Undo).

#pragma once

#include <array>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "Core/BasicTypes.h"
#include "Editor/NodeSettings.h"
#include "Material/IR.h"
#include "Render/MaterialCompile.h"
#include "Render/ModelMaterial.h" // AlphaMode
#include "UI/GraphView.h"
#include "UI/Inspector.h"
#include "UI/SelectionBitset.h"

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
		// a new number whenever a successful compile changed the HLSL text or m_AlphaMode (other value edits only change
		// m_Parameters)
		u64 m_Version = 0;
		// The newest edit compiled. When false the fields below are the last good result, or still the defaults if no compile
		// has succeeded (HasGoodCompile).
		bool m_IsOk = false;
		// the graph has no node at all: nothing to compile, which the user sees as a hint and not as an error
		bool m_IsEmptyGraph = false;
		u32 m_ErrorCount = 0; // diagnostics of the newest edit
		u32 m_InstructionCount = 0;
		f32 m_CompileMs = 0.0f;
		std::string m_Hlsl;
		std::vector<f32> m_Parameters; // 4 floats per slot
		std::vector<material::ParameterPlace> m_ParameterPlaces; // one per slot, belongs to m_Hlsl
		// BLEND when the surface's geometry_opacity can be below 1 (material::IsSurfaceOpaque): the previews then blend it
		render::AlphaMode m_AlphaMode = render::AlphaMode::OPAQUE_SURFACE;
		// CPU interpreter, centre of the surface (placeholder viewport, tests)
		f32 m_BaseColor[3] = {};
		f32 m_Metalness = 0.0f;
		f32 m_Roughness = 0.0f;
		f32 m_Emission[3] = {};
	};

	// What the Viewport and the status bar say about an empty graph.
	inline constexpr const char* EMPTY_GRAPH_HINT = "Add a surface node and connect it to the output to see a preview";

	inline constexpr const char* RENDERER_PICTURE_TITLE = "renderer";

	// Whether any compile of the document succeeded: m_Version stays 0 until the first one.
	inline bool HasGoodCompile(const MaterialResult& result)
	{
		return result.m_Version != 0;
	}

	// Title of the viewport's CPU placeholder: which compile its sphere shows.
	inline const char* MaterialPreviewTitle(const MaterialResult& result)
	{
		if (result.m_IsEmptyGraph)
		{
			return EMPTY_GRAPH_HINT;
		}

		if (result.m_IsOk)
		{
			return "material result";
		}

		return HasGoodCompile(result)
			? "material (last good compile)"
			: "material (does not compile)";
	}

	inline const char* MaterialGPUPreviewTitle
	(
		const MaterialResult& result,
		render::MaterialProgramState state,
		bool hasPipeline
	)
	{
		if (result.m_IsEmptyGraph)
		{
			return EMPTY_GRAPH_HINT;
		}

		if (state == render::MaterialProgramState::COMPILING)
		{
			return "shader compiling";
		}

		if (state == render::MaterialProgramState::FAILED)
		{
			return hasPipeline ? "shader failed (showing the last good one)" : "shader failed";
		}

		return MaterialPreviewTitle(result);
	}

	// Title of the picture in the Viewport. `material` is null for a document without a material. The stress scene does
	// not show the document.
	inline const char* ViewportPictureTitle
	(
		const MaterialResult* material,
		render::MaterialProgramState state,
		bool hasPipeline,
		bool isStressPicture
	)
	{
		const bool isShaderNotReady =
			state == render::MaterialProgramState::COMPILING || state == render::MaterialProgramState::FAILED;

		if (material == nullptr || isStressPicture)
		{
			return RENDERER_PICTURE_TITLE;
		}

		if (isShaderNotReady || material->m_IsEmptyGraph)
		{
			return MaterialGPUPreviewTitle(*material, state, hasPipeline);
		}

		return RENDERER_PICTURE_TITLE;
	}

	// `material` is null for a document without a material, which has no material preview on any GPU. Empty when no
	// compile ever succeeded: there is no shader to show, the title says why, and the GPU preview may well work.
	inline const char* MaterialPlaceholderFooter(const MaterialResult* material, render::MaterialProgramState state)
	{
		if (material == nullptr)
		{
			return "Not a material graph: no material preview";
		}

		if (!HasGoodCompile(*material))
		{
			return "";
		}

		if (state == render::MaterialProgramState::COMPILING)
		{
			return "CPU placeholder (shader compiling)";
		}

		if (state == render::MaterialProgramState::FAILED)
		{
			return "CPU placeholder (shader failed)";
		}

		return "CPU placeholder (no GPU preview available)";
	}

	// IDocument::TypeName of a node graph that is not a material.
	inline constexpr const char* NODE_GRAPH_DOCUMENT_TYPE = "graph";
	// Names of the undo steps that remove and add nodes.
	inline constexpr const char* DELETE_STEP_LABEL = "Delete";
	inline constexpr const char* CUT_STEP_LABEL = "Cut";
	inline constexpr const char* PASTE_STEP_LABEL = "Paste";
	inline constexpr const char* DUPLICATE_STEP_LABEL = "Duplicate";
	inline constexpr const char* DELETE_AND_RECONNECT_STEP_LABEL = "Delete and reconnect";

	// One new node of a NodeInsertion: a node of the document's NodeTypes() or a reroute.
	struct InsertedNode
	{
		bool m_IsReroute = false;
		u32 m_NodeTypeIndex = 0; // into NodeTypes(); not read for a reroute
		ui::SocketType m_RerouteType = ui::SocketType::FLOAT; // read for a reroute only
		ui::Vec2 m_Position; // world position of the top-left corner
		NodeSettings m_Settings; // m_Width 0: the default width
	};

	// What one input of a new node holds in place of its declared default (ui::SocketRow::m_Value, m_Color and m_Vector).
	// How many components a vector has comes from the node type (ui::SocketRow::m_ComponentCount).
	struct InsertedValue
	{
		u32 m_Node = 0; // index into NodeInsertion::m_Nodes
		u32 m_Input = 0; // input position within the node
		f32 m_Value = 0.0f;
		ui::ColorRGBA m_Color;
		std::array<f32, ui::MAX_VECTOR_COMPONENTS> m_Vector{};
	};

	// A link between two new nodes.
	struct InsertedLink
	{
		u32 m_FromNode = 0; // index into NodeInsertion::m_Nodes
		u32 m_FromOutput = 0; // output position within the node
		u32 m_ToNode = 0;
		u32 m_ToInput = 0; // input position within the node
	};

	// New nodes with their values and the links among them, as plain rows (paste and duplicate, NodeClipboard.h).
	struct NodeInsertion
	{
		std::vector<InsertedNode> m_Nodes;
		std::vector<InsertedValue> m_Values;
		std::vector<InsertedLink> m_Links;
	};

	struct InsertionResult
	{
		// view indices of the new nodes, in the order of NodeInsertion::m_Nodes
		std::vector<u32> m_Nodes;
		// links the document did not take (a missing socket, a type rule, a cycle)
		u32 m_RefusedLinkCount = 0;
	};

	class IDocument
	{
	public:
		virtual ~IDocument() = default;

		// What the nodes of the document are, so that nodes go only into a document of the same type.
		virtual const char* TypeName() const
		{
			return NODE_GRAPH_DOCUMENT_TYPE;
		}

		// The application's job system, handed to the document before each Update (documents that do parallel work keep it).
		virtual void SetJobSystem(jobs::JobSystem*) {}

		// The application's memory (persistent heap and per-thread scratch arenas), handed down like the job system.
		virtual void SetMemory(const core::MemoryContext*) {}

		// Rows for the canvas; valid until the next mutating call.
		virtual ui::GraphView View() const = 0;

		virtual const char* Name() const = 0;

		virtual u32 NodeTypeIndex(u32 node) const = 0; // catalogue index

		// the node types this document can add (library, search)
		virtual const std::vector<NodeType>& NodeTypes() const = 0;

		virtual void Update() {} // once per frame: recompile and refresh derived data

		virtual const char* NodeDiagnostic(u32) const
		{
			return nullptr;
		} // compile diagnostic of a node, or nullptr

		virtual const MaterialResult* Material() const
		{
			return nullptr;
		}

		virtual u32 AddNode(u32 nodeType, ui::Vec2 pos) = 0; // returns the new node index

		// AddNode for a link dragged from `fromSocket` and dropped on empty canvas: the node and its link (FindLinkToNode) are
		// one undo step. When no socket fits, or `fromSocket` is no socket (ui::INVALID_INDEX), the node is added alone.
		virtual u32 AddLinkedNode(u32 nodeType, ui::Vec2 pos, u32 fromSocket) = 0;

		virtual u32 AddReroute(ui::Vec2 pos, ui::SocketType type) = 0;

		// False for a document whose graph has no reroute node.
		virtual bool CanAddReroute() const
		{
			return true;
		}

		// Adds the nodes, values and links of `insertion` as one undo step named `undoLabel` (a string literal). Existing
		// nodes and links stay as they are. With no node, or with one CanInsertNodes refuses, nothing changes.
		virtual InsertionResult InsertNodes(const NodeInsertion& insertion, const char* undoLabel) = 0;

		virtual void MoveSelection(std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta) = 0;

		// Moves a node by `delta` and puts it into a link (a node dropped on a link): the link gives way to one from its
		// output into the node and one from the node to its input, all as one undo step ("Insert node"). A refused insert
		// (a row that does not exist, type rules, cycle) changes nothing, the node's position included. Returns whether it
		// happened.
		virtual bool InsertNodeInLink(const ui::LinkInsert& insert, ui::Vec2 delta) = 0;

		// Replaces a link already feeding the input. A refused link (type rules, cycle) changes nothing.
		virtual bool Connect(u32 outputSocket, u32 inputSocket) = 0;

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

		// Removes the marked nodes with their links, and the marked frames, as one undo step named `undoLabel` (a string
		// literal). With nothing marked there is no step.
		virtual void RemoveSelection
		(
			const ui::SelectionBitset& nodes,
			const ui::SelectionBitset& frames,
			const char* undoLabel
		) = 0;

		void DeleteSelection(const ui::SelectionBitset& nodes, const ui::SelectionBitset& frames)
		{
			RemoveSelection(nodes, frames, DELETE_STEP_LABEL);
		}

		// Removes the marked nodes with their links and adds the links of PlanReconnections, all as one undo step
		// (DELETE_AND_RECONNECT_STEP_LABEL). Frames stay. With nothing marked there is no step.
		virtual void DeleteAndReconnect(const ui::SelectionBitset& nodes) = 0;

		virtual void ToggleFlag(const ui::SelectionBitset& nodes, u32 flag) = 0;

		virtual void SetActiveNode(u32 node) = 0;

		virtual void SetNodeWidth(u32 node, f32 width) = 0; // one undo step per drag

		// Field-level edits of the settings of `node` (editor::NodeSettings, as ui::FieldEdit byte records from the inspector):
		// one undo step per call, merged with the previous step while the same field is dragged. Flags (bool fields) also reach
		// the nodes marked in `selection`. See NodeFieldEdit.h.
		virtual void EditNodeFields(u32 node, const ui::SelectionBitset& selection, std::span<const ui::FieldEdit> edits) = 0;

		// Writes one number of an input's value: component `component` of a vector input, the number or on/off state of any
		// other input (component 0). A component the socket does not have, a number that is not finite, or the number it
		// already holds, changes nothing. The writes of one drag of one field are one undo step.
		virtual void SetSocketComponent(u32 socket, u32 component, f32 value) = 0;

		void SetSocketValue(u32 socket, f32 value)
		{
			SetSocketComponent(socket, 0, value);
		}

		virtual void SetSocketColor(u32 socket, const ui::ColorRGBA& color) = 0;

		// Puts the inputs in `sockets` back to the defaults of their node types: one undo step. Sockets CanResetSocket
		// refuses are skipped; with nothing to change there is no step.
		virtual void ResetSocketsToDefault(std::span<const u32> sockets) = 0;

		// The same for one component of a vector input (for any other input, component 0 is its whole value): one undo
		// step, and none when CanResetSocketComponent refuses it.
		virtual void ResetSocketComponent(u32 socket, u32 component) = 0;

		virtual void WrapInFrame(const ui::SelectionBitset& nodes, const char* title) = 0;

		virtual bool CanUndo() const = 0;

		virtual bool CanRedo() const = 0;

		virtual const char* UndoLabel() const = 0; // what Undo would revert, or ""

		virtual const char* RedoLabel() const = 0;

		virtual bool Undo() = 0; // to the parent state

		virtual bool Redo() = 0; // down the branch undone last

		virtual u32 Revision() const = 0; // increases with every change

		// The undo tree (Source/Undo), read only: the History panel draws it. Every state in it can be reached with JumpToStep.
		virtual const undo::UndoHistory* History() const = 0;

		// false when the step does not exist or a domain refused
		virtual bool JumpToStep(u32 step) = 0;

		// A drag ended: the next edit of the same field is a new step, and a drag that ended on its starting value leaves
		// none (undo::DropUnchangedStep).
		virtual void EndCoalescing() = 0;

		// Saved state: MarkSaved after a successful save; IsModified tells whether the current state differs from it.
		virtual bool IsModified() const = 0;

		virtual void MarkSaved() = 0;
	};

	// What the node type of an input declares for it (its default value or colour), or nullptr: an output, a socket
	// without a value, or a node without a known type. `view` is document.View().
	const SocketDeclaration* FindInputDefault(const IDocument& document, const ui::GraphView& view, u32 socket);

	// An input of the view and the default its node type declares for it.
	struct SocketDefault
	{
		u32 m_Socket = 0xffffffffu; // no socket
		const SocketDeclaration* m_Declaration = nullptr;
	};

	// The inputs of `sockets` that CanResetSocket accepts, in the order given, with their declared defaults. One search per
	// socket for its node and a single pass over the links for the whole batch: O(K log N + L log K), not the O(K (N + L)) of
	// calling FindInputDefault and CanResetSocket for each. `resettable` is cleared first; its capacity is reused.
	void FindResettableSockets
	(
		const IDocument& document,
		const ui::GraphView& view,
		std::span<const u32> sockets,
		std::vector<SocketDefault>& resettable
	);

	// True when the input is unlinked and holds something else than that default.
	bool CanResetSocket(const IDocument& document, const ui::GraphView& view, u32 socket);

	// True when CanResetSocket accepts the input and this component of a vector differs from its default (for any other
	// input: component 0).
	bool CanResetSocketComponent(const IDocument& document, const ui::GraphView& view, u32 socket, u32 component);

	// Writes the declared default into the row's value: the colour of a colour input, the components of a vector, the
	// number of every other input.
	void ApplyDefaultValue(const SocketDeclaration& declaration, ui::SocketRow& row);

	// The same for one component of a vector; any other input gets its whole value.
	void ApplyDefaultComponent(const SocketDeclaration& declaration, u32 component, ui::SocketRow& row);

	// Per input of view node `node`: 1 when a link ends on it. One pass over the links.
	std::vector<u8> FindLinkedInputs(const ui::GraphView& view, u32 node);

	// The inputs of view node `node` that CanResetSocket accepts, as view socket indices in order. `linkedInputs` is
	// FindLinkedInputs of that node. For callers that ask every frame: no search through all nodes and links per input.
	std::vector<u32> FindResettableInputs
	(
		const IDocument& document,
		const ui::GraphView& view,
		u32 node,
		std::span<const u8> linkedInputs
	);

	// The same two searches into caller-owned vectors (cleared first), so a per-frame caller reuses their memory and a warm
	// frame allocates nothing.
	void FindLinkedInputs(const ui::GraphView& view, u32 node, std::vector<u8>& linkedInputs);

	void FindResettableInputs
	(
		const IDocument& document,
		const ui::GraphView& view,
		u32 node,
		std::span<const u8> linkedInputs,
		std::vector<u32>& sockets
	);

	// The link from `fromSocket` to view node `node`: to its first socket on the other side that fits. False when none
	// does, or when `fromSocket` is not a socket of another node.
	bool FindLinkToNode(const ui::GraphView& view, u32 node, u32 fromSocket, ui::LinkRow& link);

	// The links that keep the chains through the marked nodes when those go: one at most for each link from a marked node
	// to an unmarked one, into the same input. Its output belongs to an unmarked node found upstream of the marked node,
	// through further marked nodes: the inputs are tried in socket order, and the first output whose type may feed that
	// input wins. A link for which none does gets no entry. Indices of `view`; the added links close no cycle.
	std::vector<ui::LinkRow> PlanReconnections(const ui::GraphView& view, const ui::SelectionBitset& removedNodes);

	// The rows of one node that is not in a document yet: its row, without a socket offset and a key, and its sockets.
	struct NodeRows
	{
		ui::NodeRow m_Node;
		std::vector<ui::SocketRow> m_Outputs;
		std::vector<ui::SocketRow> m_Inputs;
	};

	// A new node of `nodeType` with the declared defaults.
	NodeRows BuildNodeRows(const NodeType& nodeType, ui::Vec2 position);

	NodeRows BuildRerouteRows(ui::Vec2 position, ui::SocketType type);

	// The nodes of `insertion` with their settings and values, in order; `insertion` passed CanInsertNodes. A value for a
	// node or input that does not exist is left out.
	std::vector<NodeRows> BuildInsertedRows(const std::vector<NodeType>& nodeTypes, const NodeInsertion& insertion);

	// False when a node of `insertion` is of a type the document cannot add.
	bool CanInsertNodes(const IDocument& document, const NodeInsertion& insertion);

	// Bounding rectangle of a frame wrapping `nodes` in `view` (padded, including header height); false when none are selected.
	bool ComputeWrapFrameBounds(const ui::GraphView& view, const ui::SelectionBitset& nodes, ui::Rect& bounds);

	// The scene of File > New document: a surface linked to the material output (MakeNewMaterialDocument), which can be
	// saved. The plain-array backend and a build without the material catalogue give the "empty" scene.
	inline constexpr const char* NEW_DOCUMENT_SCENE = "untitled";

	// Demo scenes by name: "material", "stress", "showcase", "empty". Returns nullptr for an unknown name.
	std::unique_ptr<IDocument> MakeScene(const char* name); // backed by engine::graph

	// useGraph false: the plain-array MockDocument (comparison and tests).
	std::unique_ptr<IDocument> MakeSceneWithBackend(const char* name, bool useGraph);

	// The returned array and its strings have static lifetime; `count` receives the number of entries.
	const char* const* SceneNames(u32& count);
} // namespace editor
