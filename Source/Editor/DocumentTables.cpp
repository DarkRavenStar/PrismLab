// Source/Editor/DocumentTables.cpp
// The free functions that read and edit a DocumentTables: the canvas view, the document's undo domain and every edit.
// Each edit is one undo step: BeginStep, the graph edits (they join the open step), the sidecar records, EndStep.

#include "Editor/DocumentTables.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>

#include "Core/Log.h"
#include "Editor/DocumentEditConstants.h"
#include "Editor/MockNodeTypes.h"
#include "Editor/NodeSettingsInspector.h"
#include "UI/Canvas.h"
#include "Undo/UndoRows.h"

namespace
{
	graph::SocketTypeID TypeOf(const ui::SocketRow& row)
	{
		return static_cast<graph::SocketTypeID>(row.m_Type);
	}

	// A reset names a view socket and the declaration its default comes from; the callers check CanResetSocket first, but a
	// stale index or a missing declaration must skip the row instead of reading outside the tables.
	bool IsValidSocketReset(const editor::DocumentTables& tables, const editor::SocketReset& reset)
	{
		const bool isSocketKnown = reset.m_Socket < tables.m_View.m_SocketHandles.size();
		const bool hasDeclaration = reset.m_Declaration != nullptr;

		return isSocketKnown && hasDeclaration;
	}
} // namespace

namespace
{
	const char* const GRAPH_DOCUMENT_OP_NAMES[] =
	{
		"NODE_ROW",
		"SOCKET_ROW",
		"NODE_SETTINGS",
		"FRAMES",
	};

	// FRAMES payload: u32 count, then per frame the FrameRow (title pointer cleared), then per frame u32 length + the title.
	std::vector<u8> EncodeFrames(std::span<const ui::FrameRow> frames, const std::vector<std::string>& titles)
	{
		std::vector<u8> bytes;
		auto append = [&bytes](const void* data, std::size_t size)
		{
			const u8* const begin = static_cast<const u8*>(data);
			bytes.insert(bytes.end(), begin, begin + size);
		};

		const u32 count = static_cast<u32>(frames.size());
		append(&count, sizeof(count));

		for (const ui::FrameRow& frame : frames)
		{
			// The title pointer points into the document's strings: never stored, so its bytes stay zero. A copy of the
			// row by value leaves its padding undefined, and RecordFrames compares these bytes, so the record is zeroed
			// first and only the members are written into it.
			std::array<u8, sizeof(ui::FrameRow)> record{};
			std::memcpy(record.data() + offsetof(ui::FrameRow, m_Position), &frame.m_Position, sizeof(frame.m_Position));
			std::memcpy(record.data() + offsetof(ui::FrameRow, m_Size), &frame.m_Size, sizeof(frame.m_Size));
			std::memcpy
			(
				record.data() + offsetof(ui::FrameRow, m_NestingDepth),
				&frame.m_NestingDepth,
				sizeof(frame.m_NestingDepth)
			);

			append(record.data(), record.size());
		}

		for (u32 i = 0; i < count; ++i)
		{
			const std::string& title = i < titles.size() ? titles[i] : std::string();
			const u32 length = static_cast<u32>(title.size());
			append(&length, sizeof(length));
			append(title.data(), length);
		}

		return bytes;
	}

	bool DecodeFrames(std::span<const u8> bytes, core::StdVector<ui::FrameRow>& frames, std::vector<std::string>& titles)
	{
		std::size_t at = 0;
		auto read = [&](void* data, std::size_t size)
		{
			if (size > bytes.size() - at)
			{
				return false;
			}

			std::memcpy(data, bytes.data() + at, size);
			at += size;

			return true;
		};

		u32 count = 0;

		if (!read(&count, sizeof(count)))
		{
			return false;
		}

		// Every frame takes a row and a title length at least, so a larger count cannot be true.
		if (count > (bytes.size() - at) / (sizeof(ui::FrameRow) + sizeof(u32)))
		{
			return false;
		}

		core::StdVector<ui::FrameRow> decodedFrames(count, frames.get_allocator());
		std::vector<std::string> decodedTitles(count);

		for (ui::FrameRow& frame : decodedFrames)
		{
			if (!read(&frame, sizeof(frame)))
			{
				return false;
			}
		}

		for (std::string& title : decodedTitles)
		{
			u32 length = 0;

			const bool isLengthRead = read(&length, sizeof(length));

			if (!isLengthRead)
			{
				return false;
			}

			const std::size_t remainingBytes = bytes.size() - at;

			if (length > remainingBytes)
			{
				return false;
			}

			title.assign(reinterpret_cast<const char*>(bytes.data() + at), length);
			at += length;
		}

		frames = std::move(decodedFrames);
		titles = std::move(decodedTitles);

		return true;
	}

	// Adds one link of an insertion between the new nodes; false when a node or socket is missing or the graph refuses it.
	bool AddInsertedLink
	(
		editor::DocumentTables& tables,
		const editor::InsertionResult& result,
		const editor::InsertedLink& link
	)
	{
		const std::size_t insertedNodeCount = result.m_Nodes.size();

		if (link.m_FromNode >= insertedNodeCount || link.m_ToNode >= insertedNodeCount)
		{
			return false;
		}

		const ui::NodeRow& from = tables.m_View.m_Nodes[result.m_Nodes[link.m_FromNode]];
		const ui::NodeRow& to = tables.m_View.m_Nodes[result.m_Nodes[link.m_ToNode]];

		if (link.m_FromOutput >= from.m_OutputCount || link.m_ToInput >= to.m_InputCount)
		{
			return false;
		}

		const graph::SocketHandle output = tables.m_View.m_SocketHandles[from.m_FirstSocket + link.m_FromOutput];
		const graph::SocketHandle input = tables.m_View.m_SocketHandles[to.m_FirstSocket + to.m_OutputCount + link.m_ToInput];

		return graph::AddLink(tables.m_Graph, output, input, nullptr) == graph::Error::NONE;
	}

	// Moves the rows of the listed frames by `delta`; a number past the last row is skipped.
	void OffsetFrames(core::StdVector<ui::FrameRow>& rows, std::span<const u32> frames, ui::Vec2 delta)
	{
		const std::size_t frameCount = rows.size();

		for (u32 f : frames)
		{
			if (f >= frameCount)
			{
				continue;
			}

			rows[f].m_Position = rows[f].m_Position + delta;
		}
	}

	// Drops the frames that `frames` selects, with their titles.
	void KeepUnselectedFrames(editor::DocumentSidecar& sidecar, const ui::SelectionBitset& frames)
	{
		core::StdVector<ui::FrameRow> keptFrames(sidecar.m_Frames.get_allocator());
		std::vector<std::string> keptFrameTitles;
		const u32 selectionSize = frames.Size();
		const std::size_t frameCount = sidecar.m_Frames.size();

		for (u32 f = 0; f < frameCount; ++f)
		{
			const bool isSelected = f < selectionSize && frames[f];

			if (isSelected)
			{
				continue;
			}

			keptFrames.push_back(sidecar.m_Frames[f]);
			keptFrameTitles.push_back(sidecar.m_FrameTitles[f]);
		}

		sidecar.m_Frames = std::move(keptFrames);
		sidecar.m_FrameTitles = std::move(keptFrameTitles);
	}

	// A .undo file holds these changes as bytes, so a damaged one could write anywhere in a row. A change writes values
	// only: it must leave the pointers, the type ids and the counts that index other tables as they are.
	bool HasSameDeclaration(const ui::NodeRow& patched, const ui::NodeRow& row)
	{
		return patched.m_Title == row.m_Title &&
			patched.m_Category == row.m_Category &&
			patched.m_FirstSocket == row.m_FirstSocket &&
			patched.m_OutputCount == row.m_OutputCount &&
			patched.m_InputCount == row.m_InputCount &&
			patched.m_Badge == row.m_Badge &&
			patched.m_PreviewPixels == row.m_PreviewPixels &&
			patched.m_PreviewResolution == row.m_PreviewResolution &&
			patched.m_Key == row.m_Key;
	}

	bool HasSameDeclaration(const ui::SocketRow& patched, const ui::SocketRow& row)
	{
		return patched.m_Name == row.m_Name &&
			patched.m_Type == row.m_Type &&
			patched.m_Shape == row.m_Shape &&
			patched.m_HasValue == row.m_HasValue &&
			patched.m_TypeId == row.m_TypeId &&
			patched.m_ComponentCount == row.m_ComponentCount;
	}

	template <typename Rows>
	undo::UndoError ApplyValueBytes
	(
		Rows& rows,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		if (change.m_TargetIndex >= rows.size())
		{
			return undo::UndoError::APPLY_FAILED;
		}

		auto patched = rows[change.m_TargetIndex];
		const undo::UndoError error = undo::ApplyRowChange(patched, history, change, direction);

		const bool isSameDeclaration = HasSameDeclaration(patched, rows[change.m_TargetIndex]);

		if (error != undo::UndoError::NONE || !isSameDeclaration)
		{
			return undo::UndoError::APPLY_FAILED;
		}

		rows[change.m_TargetIndex] = patched;

		return undo::UndoError::NONE;
	}
} // namespace

namespace editor
{
	void BumpRevision(DocumentTables& tables)
	{
		++tables.m_Revision;
		tables.m_View.m_IsPatchable = false;
	}

	void BumpValueRevision(DocumentTables& tables, std::span<const u32> viewSockets)
	{
		++tables.m_Revision;
		DocumentViewCache& view = tables.m_View;

		if (!view.m_IsPatchable)
		{
			return;
		}

		if (view.m_DirtySockets.size() + viewSockets.size() > MAX_PATCHED_SOCKETS)
		{
			view.m_IsPatchable = false; // so many edits that a rebuild is as cheap

			return;
		}

		view.m_DirtySockets.insert(view.m_DirtySockets.end(), viewSockets.begin(), viewSockets.end());
	}

	DocumentBindings MakeBindings(DocumentTables& tables)
	{
		return
		{
			{
				{ .m_Domain = &graph::GRAPH_CHANGES, .m_Context = &tables.m_Graph },
				{ .m_Domain = &GRAPH_DOCUMENT_CHANGES, .m_Context = &tables },
			},
		};
	}

	void EndEditStep(DocumentTables& tables)
	{
		undo::EndStep(tables.m_Graph.m_History);
		undo::PruneHistory(tables.m_Graph.m_History, MakeBindings(tables));
	}

	void CancelEditStep(DocumentTables& tables)
	{
		if (undo::CancelStep(tables.m_Graph.m_History, MakeBindings(tables)) != undo::UndoError::NONE)
		{
			// A step that cannot be reverted stays open: closed here, it is an ordinary step and undo keeps working.
			EndEditStep(tables);
		}
	}

	void GrowSidecar(DocumentTables& tables, u32 nodeSlots, u32 socketSlots)
	{
		if (tables.m_Sidecar.m_Nodes.size() < nodeSlots)
		{
			tables.m_Sidecar.m_Nodes.resize(nodeSlots);
			tables.m_Sidecar.m_NodeTypes.resize(nodeSlots, ui::INVALID_INDEX);
		}

		if (tables.m_Sidecar.m_Sockets.size() < socketSlots)
		{
			tables.m_Sidecar.m_Sockets.resize(socketSlots);
		}
	}

	// The sockets of `node` by slot, in one walk of its socket list: outputs[slot] and inputs[slot] (a null handle where the
	// node has none). graph::FindSocket walks the list for every socket, which is O(sockets^2) for a node.
	void CollectNodeSockets
	(
		const graph::Graph& graph,
		graph::NodeHandle node,
		u32 outputCount,
		u32 inputCount,
		core::StdVector<graph::SocketHandle>& outputs,
		core::StdVector<graph::SocketHandle>& inputs
	)
	{
		outputs.assign(outputCount, graph::SocketHandle{});
		inputs.assign(inputCount, graph::SocketHandle{});

		for (u32 s = graph.m_Nodes.m_FirstSocket[node.m_Index]; s != graph::INVALID_SLOT_INDEX;
			 s = graph.m_Sockets.m_NextSocket[s])
		{
			const bool isOutput = graph.m_Sockets.m_Direction[s] == graph::Direction::OUTPUT;
			core::StdVector<graph::SocketHandle>& bySlot = isOutput ? outputs : inputs;
			const u32 slot = graph.m_Sockets.m_Position[s];

			if (slot < bySlot.size())
			{
				bySlot[slot] = graph::SocketHandle
				{
					.m_Index = s,
					.m_Generation = core::GetSlotGeneration(graph.m_Sockets.m_Pool.m_Slots, s),
				};
			}
		}
	}

	// Creates the graph node and its sidecar rows. Outputs first, then inputs (the canvas order).
	u32 CreateNode
	(
		DocumentTables& tables,
		const ui::NodeRow& row,
		u32 nodeType,
		const std::vector<ui::SocketRow>& outputs,
		const std::vector<ui::SocketRow>& inputs,
		const std::vector<graph::SocketTypeID>* outputTypes,
		const std::vector<graph::SocketTypeID>* inputTypes
	)
	{
		std::vector<graph::SocketTypeID> resolvedOutputTypes;
		std::vector<graph::SocketTypeID> resolvedInputTypes;

		for (const ui::SocketRow& s : outputs)
		{
			resolvedOutputTypes.push_back(TypeOf(s));
		}

		for (const ui::SocketRow& s : inputs)
		{
			resolvedInputTypes.push_back(TypeOf(s));
		}

		if (outputTypes)
		{
			resolvedOutputTypes = *outputTypes;
		}

		if (inputTypes)
		{
			resolvedInputTypes = *inputTypes;
		}

		graph::NodeDesc desc;
		desc.m_Type = nodeType;
		desc.m_InputTypes = resolvedInputTypes;
		desc.m_OutputTypes = resolvedOutputTypes;
		graph::NodeHandle node;

		if (graph::AddNode(tables.m_Graph, desc, &node) != graph::Error::NONE)
		{
			return ui::INVALID_INDEX;
		}

		// One walk of the node's socket list, not a list search per slot. The rows are the view's scratch (on the document's
		// allocator, as CollectNodeSockets takes): it refills them whole on every call, so no old content is read.
		core::StdVector<graph::SocketHandle>& outputSockets = tables.m_View.m_OutputScratch;
		core::StdVector<graph::SocketHandle>& inputSockets = tables.m_View.m_InputScratch;
		CollectNodeSockets
		(
			tables.m_Graph,
			node,
			static_cast<u32>(outputs.size()),
			static_cast<u32>(inputs.size()),
			outputSockets,
			inputSockets
		);

		u32 socketSlotCount = 0;

		for (const graph::SocketHandle socket : outputSockets)
		{
			socketSlotCount = std::max(socketSlotCount, socket.m_Index + 1);
		}

		for (const graph::SocketHandle socket : inputSockets)
		{
			socketSlotCount = std::max(socketSlotCount, socket.m_Index + 1);
		}

		GrowSidecar(tables, node.m_Index + 1, socketSlotCount);
		tables.m_Sidecar.m_Nodes[node.m_Index] = row;
		// A slot comes back once the history forgets its node, so the key counts up instead of naming the slot.
		tables.m_Sidecar.m_Nodes[node.m_Index].m_Key = ++tables.m_LastNodeKey;
		tables.m_Sidecar.m_Nodes[node.m_Index].m_OutputCount = static_cast<u16>(outputs.size());
		tables.m_Sidecar.m_Nodes[node.m_Index].m_InputCount = static_cast<u16>(inputs.size());
		tables.m_Sidecar.m_NodeTypes[node.m_Index] = nodeType;

		for (u32 slot = 0; slot < outputs.size(); ++slot)
		{
			tables.m_Sidecar.m_Sockets[outputSockets[slot].m_Index] = outputs[slot];
		}

		for (u32 slot = 0; slot < inputs.size(); ++slot)
		{
			tables.m_Sidecar.m_Sockets[inputSockets[slot].m_Index] = inputs[slot];
		}

		return node.m_Index;
	}

	void RebindFrameTitles(DocumentTables& tables)
	{
		for (std::size_t i = 0; i < tables.m_Sidecar.m_Frames.size() && i < tables.m_Sidecar.m_FrameTitles.size(); ++i)
		{
			tables.m_Sidecar.m_Frames[i].m_Title = tables.m_Sidecar.m_FrameTitles[i].c_str();
		}
	}

	// The sidecar row of `socket` with the graph's own type id, so the canvas judges links with the table the graph uses.
	ui::SocketRow ViewSocketRow(const DocumentTables& tables, graph::SocketHandle socket)
	{
		ui::SocketRow row = tables.m_Sidecar.m_Sockets[socket.m_Index];
		graph::SocketRecord record;

		if (graph::FindSocketRecord(tables.m_Graph, socket, &record) == graph::Error::NONE)
		{
			row.m_TypeId = record.m_Type;
		}

		return row;
	}

	// The view's matrix of which socket type may feed which (row = from, column = to).
	void FillTypeCompatibility(const DocumentTables& tables)
	{
		const u32 typeCount = tables.m_Graph.m_TypeRules.m_TypeCount;
		tables.m_View.m_TypeCompatibility.assign(static_cast<size_t>(typeCount) * typeCount, 0);

		for (u32 from = 0; from < typeCount; ++from)
		{
			for (u32 to = 0; to < typeCount; ++to)
			{
				const bool isAllowed = graph::CanConnectTypes
				(
					tables.m_Graph.m_TypeRules,
					static_cast<graph::SocketTypeID>(from),
					static_cast<graph::SocketTypeID>(to)
				);

				tables.m_View.m_TypeCompatibility[static_cast<size_t>(from) * typeCount + to] = isAllowed ? 1 : 0;
			}
		}
	}

	// Refreshes the rows of the sockets edited since the view was built, and the card rows that own them: what a full
	// rebuild would write for them, since only stored values changed. The card row is decorated again because a decorator
	// may read the card's own inputs; one that reads other cards must invalidate the whole view (m_BuiltRevision = 0), as
	// MaterialDocument does after a compile.
	void PatchDirtySockets(const DocumentTables& tables)
	{
		DocumentViewCache& view = tables.m_View;

		for (const u32 socket : view.m_DirtySockets)
		{
			view.m_Sockets[socket] = ViewSocketRow(tables, view.m_SocketHandles[socket]);

			// the owning card: the last one that starts at or before the socket (the blocks ascend)
			const auto owner = std::ranges::upper_bound
			(
				view.m_Nodes,
				socket,
				std::less<>{},
				[](const ui::NodeRow& row) { return row.m_FirstSocket; }
			);

			const u32 node = static_cast<u32>(std::distance(view.m_Nodes.begin(), owner) - 1);
			const graph::NodeHandle handle = view.m_NodeHandles[node];
			ui::NodeRow row = tables.m_Sidecar.m_Nodes[handle.m_Index];
			row.m_FirstSocket = view.m_Nodes[node].m_FirstSocket;

			if (tables.m_ViewDecorator.m_Decorate != nullptr)
			{
				tables.m_ViewDecorator.m_Decorate(tables.m_ViewDecorator.m_Context, node, handle, row);
			}

			view.m_Nodes[node] = row;
		}

		view.m_DirtySockets.clear();
	}

	void EnsureView(const DocumentTables& tables)
	{
		if (tables.m_View.m_BuiltRevision == tables.m_Revision)
		{
			return;
		}

		if (tables.m_View.m_IsPatchable && tables.m_View.m_BuiltRevision != 0)
		{
			PatchDirtySockets(tables);
			tables.m_View.m_BuiltRevision = tables.m_Revision;
			++tables.m_View.m_PatchCount;

			return;
		}

		tables.m_View.m_BuiltRevision = tables.m_Revision;
		tables.m_View.m_IsPatchable = true;
		tables.m_View.m_DirtySockets.clear();
		++tables.m_View.m_RebuildCount;
		tables.m_View.m_Nodes.clear();
		tables.m_View.m_Sockets.clear();
		tables.m_View.m_Links.clear();
		tables.m_View.m_NodeHandles.clear();
		tables.m_View.m_SocketHandles.clear();
		tables.m_View.m_LinkHandles.clear();
		tables.m_View.m_NodeTypes.clear();
		FillTypeCompatibility(tables);

		graph::ListNodes(tables.m_Graph, tables.m_View.m_NodeHandles);
		core::StdVector<u32>& socketToView = tables.m_View.m_SocketToView;
		socketToView.assign(tables.m_Graph.m_Sockets.m_Pool.m_Slots.m_Capacity, ui::INVALID_INDEX);

		core::StdVector<graph::SocketHandle>& outputSockets = tables.m_View.m_OutputScratch;
		core::StdVector<graph::SocketHandle>& inputSockets = tables.m_View.m_InputScratch;
		core::StdVector<ui::SocketRow>& viewSockets = tables.m_View.m_Sockets;
		core::StdVector<graph::SocketHandle>& viewSocketHandles = tables.m_View.m_SocketHandles;

		for (graph::NodeHandle handle : tables.m_View.m_NodeHandles)
		{
			ui::NodeRow row = tables.m_Sidecar.m_Nodes[handle.m_Index];
			row.m_FirstSocket = static_cast<u32>(viewSockets.size());
			CollectNodeSockets(tables.m_Graph, handle, row.m_OutputCount, row.m_InputCount, outputSockets, inputSockets);

			for (u32 s = 0; s < row.m_OutputCount; ++s)
			{
				const graph::SocketHandle socket = outputSockets[s];

				socketToView[socket.m_Index] = static_cast<u32>(viewSockets.size());
				viewSockets.push_back(ViewSocketRow(tables, socket));
				viewSocketHandles.push_back(socket);
			}

			for (u32 s = 0; s < row.m_InputCount; ++s)
			{
				const graph::SocketHandle socket = inputSockets[s];

				socketToView[socket.m_Index] = static_cast<u32>(viewSockets.size());
				viewSockets.push_back(ViewSocketRow(tables, socket));
				viewSocketHandles.push_back(socket);
			}

			if (tables.m_ViewDecorator.m_Decorate != nullptr)
			{
				tables.m_ViewDecorator
					.m_Decorate(tables.m_ViewDecorator.m_Context, static_cast<u32>(tables.m_View.m_Nodes.size()), handle, row);
			}

			tables.m_View.m_Nodes.push_back(row);
			tables.m_View.m_NodeTypes.push_back(tables.m_Sidecar.m_NodeTypes[handle.m_Index]);
		}

		std::vector<graph::LinkHandle>& links = tables.m_View.m_LinkScratch;
		graph::ListLinks(tables.m_Graph, links);

		for (graph::LinkHandle handle : links)
		{
			graph::LinkRecord record;

			if (graph::FindLinkRecord(tables.m_Graph, handle, &record) == graph::Error::NONE)
			{
				tables.m_View.m_Links.push_back
				(
					{
						.m_FromSocket = socketToView[record.m_FromSocket.m_Index],
						.m_ToSocket = socketToView[record.m_ToSocket.m_Index],
					}
				);

				tables.m_View.m_LinkHandles.push_back(handle);
			}
		}
	}

	ui::GraphView MakeGraphView(const DocumentTables& tables)
	{
		EnsureView(tables);

		return
		{
			.m_Nodes = std::span<const ui::NodeRow>(tables.m_View.m_Nodes),
			.m_Sockets = std::span<const ui::SocketRow>(tables.m_View.m_Sockets),
			.m_Links = std::span<const ui::LinkRow>(tables.m_View.m_Links),
			.m_Frames = std::span<const ui::FrameRow>(tables.m_Sidecar.m_Frames),
			.m_TypeCompatibility = std::span<const u8>(tables.m_View.m_TypeCompatibility),
			.m_TypeCount = tables.m_Graph.m_TypeRules.m_TypeCount,
			.m_Revision = tables.m_Revision,
		};
	}

	u32 NodeTypeIndex(const DocumentTables& tables, u32 node)
	{
		EnsureView(tables);

		return node < tables.m_View.m_NodeTypes.size()
			? tables.m_View.m_NodeTypes[node]
			: ui::INVALID_INDEX;
	}

	graph::NodeHandle NodeAt(const DocumentTables& tables, u32 viewIndex)
	{
		EnsureView(tables);

		return viewIndex < tables.m_View.m_NodeHandles.size()
			? tables.m_View.m_NodeHandles[viewIndex]
			: graph::NodeHandle{};
	}

	// ---- Undo: the document's own domain ------------------------------------------------------------------------------

	const undo::ChangeDomain GRAPH_DOCUMENT_CHANGES =
	{
		.m_Name = "graph document",
		.m_OpNames = GRAPH_DOCUMENT_OP_NAMES,
		.m_OpCount = static_cast<u32>(GraphDocumentOp::COUNT),
		.m_Apply = &ApplyDocumentChange,
	};

	undo::UndoError ApplyDocumentChange
	(
		void* context,
		const undo::UndoHistory& history,
		const undo::UndoChange& change,
		undo::ApplyDirection direction
	)
	{
		DocumentSidecar& sidecar = static_cast<DocumentTables*>(context)->m_Sidecar;

		switch (static_cast<GraphDocumentOp>(change.m_Op))
		{
			case GraphDocumentOp::NODE_ROW: return ApplyValueBytes(sidecar.m_Nodes, history, change, direction);
			case GraphDocumentOp::SOCKET_ROW: return ApplyValueBytes(sidecar.m_Sockets, history, change, direction);
			case GraphDocumentOp::NODE_SETTINGS:
			{
				// The settings are a reflected view of the node row: read it, patch the field, write it back.
				if (change.m_TargetIndex >= sidecar.m_Nodes.size())
				{
					return undo::UndoError::APPLY_FAILED;
				}

				ui::NodeRow& row = sidecar.m_Nodes[change.m_TargetIndex];
				NodeSettings settings = ReadStoredNodeSettings(row);
				const undo::PatchTarget target =
				{
					.m_Object = &settings,
					.m_Size = sizeof(NodeSettings),
				};

				const undo::UndoError error = undo::ApplyFieldChange(target, history, change, direction);

				if (error == undo::UndoError::NONE)
				{
					WriteNodeSettings(row, settings);
				}

				return error;
			}
			case GraphDocumentOp::FRAMES:
				return DecodeFrames(undo::BytesToWrite(history, change, direction), sidecar.m_Frames, sidecar.m_FrameTitles)
					? undo::UndoError::NONE
					: undo::UndoError::APPLY_FAILED;
			case GraphDocumentOp::COUNT: break;
		}

		return undo::UndoError::APPLY_FAILED;
	}

	void ResetDocumentHistory(DocumentTables& tables)
	{
		graph::ClearHistory(tables.m_Graph);
		undo::MarkSaved(tables.m_Graph.m_History);
		BumpRevision(tables);
	}

	bool FinishNavigation(DocumentTables& tables, undo::UndoError error)
	{
		RebindFrameTitles(tables);
		BumpRevision(tables);

		if (error == undo::UndoError::ROLLBACK_FAILED)
		{
			CORE_LOG_ERROR("undo: a step was refused half way and could not be taken back; save and reopen the document");
		}

		return error == undo::UndoError::NONE;
	}

	void RecordNodeRow(DocumentTables& tables, u32 slot, const ui::NodeRow& before)
	{
		char path[undo::PATH_CAPACITY];
		std::snprintf(path, sizeof(path), "node %u", slot);
		undo::RecordRowDiff
		(
			tables.m_Graph.m_History,
			&GRAPH_DOCUMENT_CHANGES,
			static_cast<u16>(GraphDocumentOp::NODE_ROW),
			slot,
			path,
			before,
			tables.m_Sidecar.m_Nodes[slot]
		);
	}

	void RecordSocketRow(DocumentTables& tables, u32 slot, const ui::SocketRow& before)
	{
		char path[undo::PATH_CAPACITY];
		std::snprintf(path, sizeof(path), "socket %u", slot);
		undo::RecordRowDiff
		(
			tables.m_Graph.m_History,
			&GRAPH_DOCUMENT_CHANGES,
			static_cast<u16>(GraphDocumentOp::SOCKET_ROW),
			slot,
			path,
			before,
			tables.m_Sidecar.m_Sockets[slot]
		);
	}

	void RecordFrames
	(
		DocumentTables& tables,
		std::span<const ui::FrameRow> beforeFrames,
		const std::vector<std::string>& beforeTitles
	)
	{
		const std::vector<u8> before = EncodeFrames(beforeFrames, beforeTitles);
		const std::vector<u8> after = EncodeFrames(tables.m_Sidecar.m_Frames, tables.m_Sidecar.m_FrameTitles);

		if (before == after)
		{
			return;
		}

		undo::ChangeDesc desc;
		desc.m_Domain = &GRAPH_DOCUMENT_CHANGES;
		desc.m_Op = static_cast<u16>(GraphDocumentOp::FRAMES);
		desc.m_Path = "frames";
		undo::RecordChange(tables.m_Graph.m_History, desc, before, after);
	}

	// ---- Edits -----------------------------------------------------------------------------------------------------------
	// Each edit is one undo step: BeginStep, the graph edits (they join the open step), the sidecar records, EndStep.

	u32 AddNode(DocumentTables& tables, u32 nodeTypeIndex, ui::Vec2 pos)
	{
		if (nodeTypeIndex >= tables.m_Types->size())
		{
			// an unknown type name gives an invalid type index: refuse it, do not read past the table
			return ui::INVALID_INDEX;
		}

		const NodeRows rows = BuildNodeRows((*tables.m_Types)[nodeTypeIndex], pos);
		undo::BeginStep(tables.m_Graph.m_History, "Add node");
		const u32 slot = CreateNodeFromRows(tables, rows, nodeTypeIndex);
		EndEditStep(tables);
		BumpRevision(tables);

		return FindViewNode(tables, slot);
	}

	u32 CreateNodeFromRows(DocumentTables& tables, const NodeRows& rows, u32 typeIndex)
	{
		if (typeIndex >= tables.m_Types->size())
		{
			return CreateNode(tables, rows.m_Node, ui::INVALID_INDEX, rows.m_Outputs, rows.m_Inputs);
		}

		auto toTypes = [](const std::vector<SocketDeclaration>& declarations)
		{
			std::vector<graph::SocketTypeID> ids;

			for (const SocketDeclaration& declaration : declarations)
			{
				ids.push_back
				(
					declaration.m_TypeId != 0xff
						? declaration.m_TypeId
						: static_cast<graph::SocketTypeID>(declaration.m_Type)
				);
			}

			return ids;
		};

		const NodeType& nodeType = (*tables.m_Types)[typeIndex];
		const std::vector<graph::SocketTypeID> outputTypes = toTypes(nodeType.m_Outputs);
		const std::vector<graph::SocketTypeID> inputTypes = toTypes(nodeType.m_Inputs);

		return CreateNode(tables, rows.m_Node, typeIndex, rows.m_Outputs, rows.m_Inputs, &outputTypes, &inputTypes);
	}

	u32 FindViewNode(const DocumentTables& tables, u32 slot)
	{
		EnsureView(tables);

		for (u32 i = 0; i < tables.m_View.m_NodeHandles.size(); ++i)
		{
			if (tables.m_View.m_NodeHandles[i].m_Index == slot)
			{
				return i;
			}
		}

		return ui::INVALID_INDEX;
	}

	InsertionResult InsertNodes(DocumentTables& tables, const NodeInsertion& insertion, const char* undoLabel)
	{
		InsertionResult result;

		if (insertion.m_Nodes.empty())
		{
			return result;
		}

		const std::vector<NodeRows> rows = BuildInsertedRows(*tables.m_Types, insertion);
		undo::BeginStep(tables.m_Graph.m_History, undoLabel);
		std::vector<u32> slots;

		for (u32 node = 0; node < insertion.m_Nodes.size(); ++node)
		{
			const InsertedNode& inserted = insertion.m_Nodes[node];
			const u32 slot =
				CreateNodeFromRows(tables, rows[node], inserted.m_IsReroute ? ui::INVALID_INDEX : inserted.m_NodeTypeIndex);

			if (slot == ui::INVALID_INDEX)
			{
				CancelEditStep(tables); // the graph is full: no part of the insertion stays
				BumpRevision(tables);

				return result;
			}

			slots.push_back(slot);
		}

		BumpRevision(tables); // the links below name the sockets of the new nodes through the view

		for (u32 slot : slots)
		{
			result.m_Nodes.push_back(FindViewNode(tables, slot));
		}

		for (const InsertedLink& link : insertion.m_Links)
		{
			const bool isAdded = AddInsertedLink(tables, result, link);

			if (!isAdded)
			{
				++result.m_RefusedLinkCount;
			}
		}

		EndEditStep(tables);
		BumpRevision(tables);

		return result;
	}

	u32 AddLinkedNode(DocumentTables& tables, u32 nodeTypeIndex, ui::Vec2 pos, u32 fromSocket)
	{
		EnsureView(tables);

		const std::size_t nodeTypeCount = tables.m_Types->size();
		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t socketCountBefore = viewCache.m_SocketHandles.size();

		if (nodeTypeIndex >= nodeTypeCount || fromSocket >= socketCountBefore)
		{
			return AddNode(tables, nodeTypeIndex, pos);
		}

		// Adding the node rebuilds the view: the dragged socket is found again by its handle.
		const graph::SocketHandle dragged = tables.m_View.m_SocketHandles[fromSocket];
		// the steps of AddNode and Connect join this one
		undo::BeginStep(tables.m_Graph.m_History, "Add node");

		const u32 node = AddNode(tables, nodeTypeIndex, pos);
		const ui::GraphView view = MakeGraphView(tables);
		u32 draggedSocket = ui::INVALID_INDEX;
		const std::size_t socketCount = viewCache.m_SocketHandles.size();

		for (u32 socket = 0; socket < socketCount; ++socket)
		{
			if (tables.m_View.m_SocketHandles[socket] == dragged)
			{
				draggedSocket = socket;
			}
		}

		ui::LinkRow link;
		const bool isLinkFound = FindLinkToNode(view, node, draggedSocket, link);
		bool isRefused = false;

		if (isLinkFound)
		{
			isRefused = !Connect(tables, link.m_FromSocket, link.m_ToSocket);
		}

		const bool isStepOpen = undo::IsStepOpen(tables.m_Graph.m_History);

		if (isRefused && !isStepOpen)
		{
			// A refused link cancels the whole open step, the node with it: add the node alone.
			return AddNode(tables, nodeTypeIndex, pos);
		}

		// A step that could not be cancelled is still open and holds the node: it is closed like any other.
		EndEditStep(tables);

		return node;
	}

	u32 AddReroute(DocumentTables& tables, ui::Vec2 pos, ui::SocketType type)
	{
		undo::BeginStep(tables.m_Graph.m_History, "Add reroute");
		const u32 slot = CreateNodeFromRows(tables, BuildRerouteRows(pos, type), ui::INVALID_INDEX);
		EndEditStep(tables);
		BumpRevision(tables);

		return FindViewNode(tables, slot);
	}

	void MoveSelection(DocumentTables& tables, std::span<const u32> nodes, std::span<const u32> frames, ui::Vec2 delta)
	{
		const bool hasNodes = !nodes.empty();
		const bool hasFrames = !frames.empty();

		if (!hasNodes && !hasFrames)
		{
			return;
		}

		undo::BeginStep(tables.m_Graph.m_History, "Move");

		for (u32 node : nodes)
		{
			const graph::NodeHandle handle = NodeAt(tables, node);

			if (handle.m_Generation != 0)
			{
				const ui::NodeRow before = tables.m_Sidecar.m_Nodes[handle.m_Index];
				tables.m_Sidecar.m_Nodes[handle.m_Index].m_Position = before.m_Position + delta;
				RecordNodeRow(tables, handle.m_Index, before);
			}
		}

		if (hasFrames)
		{
			const core::StdVector<ui::FrameRow> beforeFrames = tables.m_Sidecar.m_Frames;
			const std::vector<std::string> beforeTitles = tables.m_Sidecar.m_FrameTitles;
			OffsetFrames(tables.m_Sidecar.m_Frames, frames, delta);
			RecordFrames(tables, beforeFrames, beforeTitles);
		}

		EndEditStep(tables);
		BumpRevision(tables);
	}

	bool InsertNodeInLink(DocumentTables& tables, const ui::LinkInsert& insert, ui::Vec2 delta)
	{
		EnsureView(tables);
		const graph::NodeHandle node = NodeAt(tables, insert.m_Node);

		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t linkCount = viewCache.m_Links.size();
		const std::size_t socketCount = viewCache.m_SocketHandles.size();

		if (node.m_Generation == 0 ||
			insert.m_Link >= linkCount ||
			insert.m_InputSocket >= socketCount ||
			insert.m_OutputSocket >= socketCount)
		{
			return false;
		}

		const ui::LinkRow replaced = tables.m_View.m_Links[insert.m_Link];
		const graph::SocketHandle from = tables.m_View.m_SocketHandles[replaced.m_FromSocket];
		const graph::SocketHandle to = tables.m_View.m_SocketHandles[replaced.m_ToSocket];
		const graph::SocketHandle input = tables.m_View.m_SocketHandles[insert.m_InputSocket];
		const graph::SocketHandle output = tables.m_View.m_SocketHandles[insert.m_OutputSocket];

		undo::BeginStep(tables.m_Graph.m_History, "Insert node");
		const ui::NodeRow before = tables.m_Sidecar.m_Nodes[node.m_Index];
		tables.m_Sidecar.m_Nodes[node.m_Index].m_Position = before.m_Position + delta;
		RecordNodeRow(tables, node.m_Index, before);
		graph::RemoveLink(tables.m_Graph, tables.m_View.m_LinkHandles[insert.m_Link]);
		graph::Error error = graph::AddLink(tables.m_Graph, from, input, nullptr);

		if (error == graph::Error::NONE)
		{
			error = graph::AddLink(tables.m_Graph, output, to, nullptr);
		}

		if (error != graph::Error::NONE)
		{
			CancelEditStep(tables); // the node and the link are back where they were
			BumpRevision(tables);

			return false;
		}

		EndEditStep(tables);
		BumpRevision(tables);

		return true;
	}

	bool Connect(DocumentTables& tables, u32 outputSocket, u32 inputSocket)
	{
		return ConnectReplacing(tables, outputSocket, inputSocket, ui::INVALID_INDEX, "Connect");
	}

	bool MoveLink(DocumentTables& tables, u32 link, u32 outputSocket, u32 inputSocket)
	{
		EnsureView(tables);

		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t linkCount = viewCache.m_LinkHandles.size();

		if (link >= linkCount)
		{
			return false;
		}

		return ConnectReplacing(tables, outputSocket, inputSocket, link, "Move link");
	}

	bool ConnectReplacing(DocumentTables& tables, u32 outputSocket, u32 inputSocket, u32 movedLink, const char* label)
	{
		EnsureView(tables);

		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t socketCount = viewCache.m_SocketHandles.size();

		if (outputSocket >= socketCount || inputSocket >= socketCount)
		{
			return false;
		}

		const graph::SocketHandle from = tables.m_View.m_SocketHandles[outputSocket];
		const graph::SocketHandle to = tables.m_View.m_SocketHandles[inputSocket];
		u32 replacedLink = ui::INVALID_INDEX;
		const std::size_t linkCount = viewCache.m_Links.size();

		for (u32 l = 0; l < linkCount; ++l)
		{
			if (tables.m_View.m_Links[l].m_ToSocket == inputSocket && l != movedLink)
			{
				replacedLink = l;
			}
		}

		const bool isNewLink = movedLink == ui::INVALID_INDEX;
		const bool isInputTaken = replacedLink != ui::INVALID_INDEX;

		if (isNewLink && isInputTaken && tables.m_View.m_Links[replacedLink].m_FromSocket == outputSocket)
		{
			return true; // the link is there already: nothing changes, so nothing is recorded
		}

		if (movedLink < linkCount &&
			tables.m_View.m_Links[movedLink].m_FromSocket == outputSocket &&
			tables.m_View.m_Links[movedLink].m_ToSocket == inputSocket)
		{
			return true; // moved to where it is
		}

		undo::BeginStep(tables.m_Graph.m_History, label);

		if (movedLink != ui::INVALID_INDEX)
		{
			graph::RemoveLink(tables.m_Graph, tables.m_View.m_LinkHandles[movedLink]);
		}

		if (replacedLink != ui::INVALID_INDEX)
		{
			graph::RemoveLink(tables.m_Graph, tables.m_View.m_LinkHandles[replacedLink]);
		}

		const graph::Error error = graph::AddLink(tables.m_Graph, from, to, nullptr);

		if (error != graph::Error::NONE)
		{
			CancelEditStep(tables); // the moved and the replaced link are back
			BumpRevision(tables);

			return false;
		}

		EndEditStep(tables);
		BumpRevision(tables);

		return true;
	}

	void DisconnectLinks(DocumentTables& tables, std::span<const u32> links)
	{
		EnsureView(tables);
		std::vector<graph::LinkHandle> removedLinks;
		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t linkCount = viewCache.m_LinkHandles.size();

		for (u32 link : links)
		{
			if (link < linkCount)
			{
				removedLinks.push_back(tables.m_View.m_LinkHandles[link]);
			}
		}

		if (removedLinks.empty())
		{
			return;
		}

		undo::BeginStep(tables.m_Graph.m_History, "Disconnect");

		for (graph::LinkHandle handle : removedLinks)
		{
			// a handle named twice is stale the second time: nothing happens
			graph::RemoveLink(tables.m_Graph, handle);
		}

		EndEditStep(tables);
		BumpRevision(tables);
	}

	void RemoveSelection
	(
		DocumentTables& tables,
		const ui::SelectionBitset& nodes,
		const ui::SelectionBitset& frames,
		const char* undoLabel
	)
	{
		EnsureView(tables);
		std::vector<graph::NodeHandle> removedNodes;
		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t nodeCount = viewCache.m_NodeHandles.size();

		for (u32 i = 0; i < nodeCount && i < nodes.Size(); ++i)
		{
			if (nodes[i])
			{
				removedNodes.push_back(tables.m_View.m_NodeHandles[i]);
			}
		}

		const bool hasSelectedFrame = frames.Any();
		const bool hasRemovedNodes = !removedNodes.empty();

		if (!hasRemovedNodes && !hasSelectedFrame)
		{
			return;
		}

		undo::BeginStep(tables.m_Graph.m_History, undoLabel);

		for (graph::NodeHandle handle : removedNodes)
		{
			graph::RemoveNode(tables.m_Graph, handle);
		}

		if (hasSelectedFrame)
		{
			const core::StdVector<ui::FrameRow> beforeFrames = tables.m_Sidecar.m_Frames;
			const std::vector<std::string> beforeTitles = tables.m_Sidecar.m_FrameTitles;
			KeepUnselectedFrames(tables.m_Sidecar, frames);
			RebindFrameTitles(tables);
			RecordFrames(tables, beforeFrames, beforeTitles);
		}

		EndEditStep(tables);
		BumpRevision(tables);
	}

	void DeleteAndReconnect(DocumentTables& tables, const ui::SelectionBitset& nodes)
	{
		EnsureView(tables);
		const std::vector<ui::LinkRow> reconnections = PlanReconnections(MakeGraphView(tables), nodes);

		std::vector<graph::NodeHandle> removedNodes;

		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t nodeCount = viewCache.m_NodeHandles.size();

		for (u32 node = 0; node < nodeCount && node < nodes.Size(); ++node)
		{
			if (nodes[node])
			{
				removedNodes.push_back(tables.m_View.m_NodeHandles[node]);
			}
		}

		if (removedNodes.empty())
		{
			return;
		}

		undo::BeginStep(tables.m_Graph.m_History, DELETE_AND_RECONNECT_STEP_LABEL);

		// Removing the nodes takes their links along, which frees the inputs that the new links go into.
		for (graph::NodeHandle handle : removedNodes)
		{
			graph::RemoveNode(tables.m_Graph, handle);
		}

		// The view is rebuilt only after BumpRevision, so its socket indices still name the sockets of the plan.
		for (const ui::LinkRow& link : reconnections)
		{
			graph::AddLink
			(
				tables.m_Graph,
				tables.m_View.m_SocketHandles[link.m_FromSocket],
				tables.m_View.m_SocketHandles[link.m_ToSocket],
				nullptr
			);
		}

		EndEditStep(tables);
		BumpRevision(tables);
	}

	void ToggleFlag(DocumentTables& tables, const ui::SelectionBitset& nodes, u32 flag)
	{
		EnsureView(tables);
		undo::BeginStep(tables.m_Graph.m_History, flag == ui::NODE_BYPASSED ? "Bypass" : "Toggle");

		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t nodeCount = viewCache.m_NodeHandles.size();

		for (u32 i = 0; i < nodeCount && i < nodes.Size(); ++i)
		{
			if (!nodes[i])
			{
				continue;
			}

			const u32 slot = tables.m_View.m_NodeHandles[i].m_Index;
			const ui::NodeRow before = tables.m_Sidecar.m_Nodes[slot];
			tables.m_Sidecar.m_Nodes[slot].m_Flags ^= flag;
			RecordNodeRow(tables, slot, before);
		}

		EndEditStep(tables);
		BumpRevision(tables);
	}

	void SetActiveNode(DocumentTables& tables, u32 node)
	{
		EnsureView(tables);
		const graph::NodeHandle target = NodeAt(tables, node);
		undo::BeginStep(tables.m_Graph.m_History, "Set active");

		for (graph::NodeHandle handle : tables.m_View.m_NodeHandles)
		{
			const ui::NodeRow before = tables.m_Sidecar.m_Nodes[handle.m_Index];

			if (handle == target)
			{
				tables.m_Sidecar.m_Nodes[handle.m_Index].m_Flags |= ui::NODE_ACTIVE;
			}
			else
			{
				tables.m_Sidecar.m_Nodes[handle.m_Index].m_Flags &= ~ui::NODE_ACTIVE;
			}

			RecordNodeRow(tables, handle.m_Index, before);
		}

		EndEditStep(tables);
		BumpRevision(tables);
	}

	void SetNodeWidth(DocumentTables& tables, u32 node, f32 width)
	{
		const graph::NodeHandle handle = NodeAt(tables, node);

		if (handle.m_Generation == 0 || tables.m_Sidecar.m_Nodes[handle.m_Index].m_Width == width)
		{
			return;
		}

		// one undo step per drag of the width
		const u64 dragKey = COALESCE_NODE_WIDTH | handle.m_Index;
		undo::BeginStep(tables.m_Graph.m_History, "Resize", dragKey);
		const ui::NodeRow before = tables.m_Sidecar.m_Nodes[handle.m_Index];
		tables.m_Sidecar.m_Nodes[handle.m_Index].m_Width = width;
		RecordNodeRow(tables, handle.m_Index, before);
		EndEditStep(tables);
		BumpRevision(tables);
	}

	void EditNodeFields
	(
		DocumentTables& tables,
		u32 node,
		const ui::SelectionBitset& selection,
		std::span<const ui::FieldEdit> edits
	)
	{
		EnsureView(tables);

		const graph::NodeHandle target = NodeAt(tables, node);
		const bool hasEdits = !edits.empty();

		if (target.m_Generation == 0 || !hasEdits)
		{
			return;
		}

		// The plan works on view indices over the sidecar rows by slot, so translate through the handles.
		std::vector<u32> liveSlots;
		std::vector<u32> selectedSlots;

		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t nodeCount = viewCache.m_NodeHandles.size();
		const u32 selectionSize = selection.Size();

		for (u32 i = 0; i < nodeCount; ++i)
		{
			liveSlots.push_back(tables.m_View.m_NodeHandles[i].m_Index);

			if (i < selectionSize && selection[i])
			{
				selectedSlots.push_back(tables.m_View.m_NodeHandles[i].m_Index);
			}
		}

		const NodeFieldChanges changes =
			PlanNodeFieldChanges(tables.m_Sidecar.m_Nodes, liveSlots, NodeAt(tables, node).m_Index, selectedSlots, edits);

		if (changes.m_Changes.empty())
		{
			return;
		}

		ApplyNodeFieldChanges(tables.m_Sidecar.m_Nodes, changes, true);
		// One change per field of each node it reached; one drag of a field (same coalesce key) stays one undo step.
		undo::BeginStep(tables.m_Graph.m_History, changes.m_Label.c_str(), changes.m_CoalesceKey);

		for (const NodeFieldChange& change : changes.m_Changes)
		{
			char path[undo::PATH_CAPACITY];
			std::snprintf(path, sizeof(path), "node %u settings +%u", change.m_Node, change.m_Offset);

			undo::ChangeDesc desc;
			desc.m_Domain = &GRAPH_DOCUMENT_CHANGES;
			desc.m_Op = static_cast<u16>(GraphDocumentOp::NODE_SETTINGS);
			desc.m_TargetIndex = change.m_Node;
			desc.m_Offset = change.m_Offset;
			desc.m_Path = path;
			const u8* const bytes = changes.m_Bytes.data() + change.m_ByteBegin;
			undo::RecordChange
			(
				tables.m_Graph.m_History,
				desc,
				{ bytes, change.m_Size },
				{ bytes + change.m_Size, change.m_Size }
			);
		}

		EndEditStep(tables);
		BumpRevision(tables);
	}

	void SetSocketComponent(DocumentTables& tables, u32 socket, u32 component, f32 value)
	{
		EnsureView(tables);

		if (socket >= tables.m_View.m_SocketHandles.size())
		{
			return;
		}

		const u32 slot = tables.m_View.m_SocketHandles[socket].m_Index;
		const ui::SocketRow before = tables.m_Sidecar.m_Sockets[slot];

		const u32 componentCount = ui::ComponentCountOf(before);

		if (component >= componentCount)
		{
			return;
		}

		const bool isFinite = std::isfinite(value);

		if (!isFinite)
		{
			return;
		}

		value += 0.0f; // -0 becomes 0, which reads the same but is another text in the file
		const f32 currentValue = ui::SocketComponent(before, component);

		if (currentValue == value)
		{
			return;
		}

		undo::BeginStep
		(
			tables.m_Graph.m_History,
			"Edit value",
			COALESCE_SOCKET_VALUE | (slot * ui::MAX_VECTOR_COMPONENTS + component)
		); // one undo step per drag of a field

		ui::SetRowComponent(tables.m_Sidecar.m_Sockets[slot], component, value);
		RecordSocketRow(tables, slot, before);
		EndEditStep(tables);
		BumpValueRevision(tables, { &socket, 1 });
	}

	void SetSocketColor(DocumentTables& tables, u32 socket, const ui::ColorRGBA& color)
	{
		EnsureView(tables);

		// A NaN channel never compares equal to the stored colour, so every call would record another step.
		const bool isRedFinite = std::isfinite(color.r);
		const bool isGreenFinite = std::isfinite(color.g);
		const bool isBlueFinite = std::isfinite(color.b);
		const bool isAlphaFinite = std::isfinite(color.a);
		const bool isFinite = isRedFinite && isGreenFinite && isBlueFinite && isAlphaFinite;

		if (!isFinite)
		{
			return;
		}

		const DocumentViewCache& viewCache = tables.m_View;
		const std::size_t socketCount = viewCache.m_SocketHandles.size();

		if (socket >= socketCount)
		{
			return;
		}

		const u32 slot = tables.m_View.m_SocketHandles[socket].m_Index;

		if (tables.m_Sidecar.m_Sockets[slot].m_Color == color)
		{
			return;
		}

		// -0 becomes 0, which reads the same but is another text in the file
		const ui::ColorRGBA stored =
		{
			.r = color.r + 0.0f,
			.g = color.g + 0.0f,
			.b = color.b + 0.0f,
			.a = color.a + 0.0f,
		};

		// One undo step per drag in the colour picker.
		undo::BeginStep(tables.m_Graph.m_History, "Edit colour", COALESCE_SOCKET_COLOR | slot);
		const ui::SocketRow before = tables.m_Sidecar.m_Sockets[slot];
		tables.m_Sidecar.m_Sockets[slot].m_Color = stored;
		RecordSocketRow(tables, slot, before);
		EndEditStep(tables);
		BumpValueRevision(tables, { &socket, 1 });
	}

	void WrapInFrame(DocumentTables& tables, const ui::SelectionBitset& nodes, const char* title)
	{
		const ui::GraphView view = MakeGraphView(tables);
		ui::Rect box{};

		if (!ComputeWrapFrameBounds(view, nodes, box))
		{
			return;
		}

		const core::StdVector<ui::FrameRow> beforeFrames = tables.m_Sidecar.m_Frames;
		const std::vector<std::string> beforeTitles = tables.m_Sidecar.m_FrameTitles;
		tables.m_Sidecar.m_FrameTitles.emplace_back(title);
		ui::FrameRow frame;
		frame.m_Position = box.min;
		frame.m_Size = ui::RectSize(box);
		frame.m_NestingDepth = NextFrameNestingDepth(tables.m_Sidecar.m_Frames.size());
		tables.m_Sidecar.m_Frames.push_back(frame);
		RebindFrameTitles(tables);
		undo::BeginStep(tables.m_Graph.m_History, "Frame");
		RecordFrames(tables, beforeFrames, beforeTitles);
		EndEditStep(tables);
		BumpRevision(tables);
	}

	void ResetSocketsToDefault(DocumentTables& tables, std::span<const SocketReset> resets)
	{
		if (resets.empty())
		{
			return;
		}

		EnsureView(tables);
		std::vector<u32> viewSockets;
		viewSockets.reserve(resets.size());

		for (const SocketReset& reset : resets)
		{
			if (IsValidSocketReset(tables, reset))
			{
				viewSockets.push_back(reset.m_Socket);
			}
		}

		if (viewSockets.empty())
		{
			return;
		}

		undo::BeginStep(tables.m_Graph.m_History, "Reset to default");

		for (const SocketReset& reset : resets)
		{
			if (!IsValidSocketReset(tables, reset))
			{
				continue;
			}

			const u32 slot = tables.m_View.m_SocketHandles[reset.m_Socket].m_Index;
			const ui::SocketRow before = tables.m_Sidecar.m_Sockets[slot];
			ApplyDefaultValue(*reset.m_Declaration, tables.m_Sidecar.m_Sockets[slot]);
			RecordSocketRow(tables, slot, before);
		}

		EndEditStep(tables);
		BumpValueRevision(tables, viewSockets);
	}

	void ResetSocketComponent(DocumentTables& tables, const SocketReset& reset, u32 component)
	{
		EnsureView(tables);

		if (!IsValidSocketReset(tables, reset))
		{
			return;
		}

		const u32 slot = tables.m_View.m_SocketHandles[reset.m_Socket].m_Index;
		const ui::SocketRow before = tables.m_Sidecar.m_Sockets[slot];
		undo::BeginStep(tables.m_Graph.m_History, "Reset to default");
		ApplyDefaultComponent(*reset.m_Declaration, component, tables.m_Sidecar.m_Sockets[slot]);
		RecordSocketRow(tables, slot, before);
		EndEditStep(tables);
		BumpValueRevision(tables, { &reset.m_Socket, 1 });
	}

	// ---- Navigation ------------------------------------------------------------------------------------------------------

	bool Undo(DocumentTables& tables)
	{
		if (!undo::CanUndo(tables.m_Graph.m_History))
		{
			return false;
		}

		return FinishNavigation(tables, undo::Undo(tables.m_Graph.m_History, MakeBindings(tables)));
	}

	bool Redo(DocumentTables& tables)
	{
		if (!undo::CanRedo(tables.m_Graph.m_History))
		{
			return false;
		}

		return FinishNavigation(tables, undo::Redo(tables.m_Graph.m_History, MakeBindings(tables)));
	}

	bool JumpToStep(DocumentTables& tables, u32 step)
	{
		return FinishNavigation(tables, undo::JumpToStep(tables.m_Graph.m_History, MakeBindings(tables), step));
	}

	void EndCoalescing(DocumentTables& tables)
	{
		// No revision bump: dropping the step leaves the data as it is.
		undo::DropUnchangedStep(tables.m_Graph.m_History, MakeBindings(tables));
		undo::EndCoalescing(tables.m_Graph.m_History);
	}

	NodeSettings StoredNodeSettings(const DocumentTables& tables, u32 node)
	{
		const graph::NodeHandle handle = NodeAt(tables, node);

		return handle.m_Generation == 0 ? NodeSettings{} : ReadNodeSettings(tables.m_Sidecar.m_Nodes[handle.m_Index]);
	}

	NodeSettings StoredNodeSettingsOfSlot(const DocumentTables& tables, u32 slot)
	{
		return slot < tables.m_Sidecar.m_Nodes.size()
			? ReadStoredNodeSettings(tables.m_Sidecar.m_Nodes[slot])
			: NodeSettings{};
	}

	void AddStoredFrame(DocumentTables& tables, const ui::FrameRow& frame, const std::string& title)
	{
		tables.m_Sidecar.m_FrameTitles.push_back(title);
		tables.m_Sidecar.m_Frames.push_back(frame);
		RebindFrameTitles(tables);
		BumpRevision(tables);
	}

	void SetStoredNodeSettings(DocumentTables& tables, u32 node, const NodeSettings& settings)
	{
		const graph::NodeHandle handle = NodeAt(tables, node);

		if (handle.m_Generation != 0)
		{
			WriteNodeSettings(tables.m_Sidecar.m_Nodes[handle.m_Index], settings);
			BumpRevision(tables);
		}
	}
} // namespace editor
