// Source/Fuzz/UndoFileFuzz.cpp
// The .undo file beside a document: any bytes behind a valid header and checksum (the custom mutator writes both, so the
// fuzzer reaches the tables). A history that loads must walk to every step and back without a crash.

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "Fuzz/UndoFileSeed.h"

#include "Core/Hash.h"
#include "Editor/DocumentFile.h"
#include "Editor/DocumentTables.h"
#include "Graph/Graph.h"
#include "Undo/UndoFile.h"
#include "Undo/UndoHistory.h"

extern "C" std::size_t LLVMFuzzerMutate(u8* data, std::size_t size, std::size_t maxSize);

namespace
{
	// magic, version and document hash: rewritten after every mutation
	constexpr std::size_t HEADER_BYTES = 2 * sizeof(u32) + sizeof(u64);
	constexpr std::size_t CHECKSUM_BYTES = undo::UNDO_FILE_CHECKSUM_BYTES;
	// steps walked per input: enough to apply every change of a seed, small enough to keep runs fast
	constexpr u32 WALK_LIMIT = 64;

	// sockets the seed history tries as outputs
	constexpr u32 SEED_OUTPUT_LIMIT = 8;
	// one mutation in this many starts over from the seed history
	constexpr u32 RESTART_PERIOD = 64;

	void ConnectFirstInput(editor::MaterialDocument& document, u32 output, u32 socketCount)
	{
		for (u32 input = 0; input < socketCount; ++input)
		{
			if (document.Connect(output, input))
			{
				return;
			}
		}
	}

	// Connects each of the first few sockets that can be an output to the first input that takes it.
	void ConnectFirstOutputs(editor::MaterialDocument& document, const ui::GraphView& view)
	{
		const u32 socketCount = static_cast<u32>(view.m_Sockets.size());

		for (u32 output = 0; output < std::min(socketCount, SEED_OUTPUT_LIMIT); ++output)
		{
			ConnectFirstInput(document, output, socketCount);
		}
	}

	// A history of real edits on the base document, as the editor would save it.
	const std::vector<u8>& SeedBytes()
	{
		static const std::vector<u8> bytes = []
		{
			const std::unique_ptr<editor::MaterialDocument> document = fuzz::BuildBase();
			const ui::Vec2 addedPosition = { 100.0f, 100.0f };
			const u32 added = document->AddNode(0, addedPosition);
			const ui::GraphView view = document->View();

			ConnectFirstOutputs(*document, view);

			document->SetNodeWidth(added, 320.0f);
			document->SetActiveNode(added);
			ui::SelectionBitset nodes;
			nodes.Assign(static_cast<u32>(document->View().m_Nodes.size()), false);
			nodes.Set(added);
			document->WrapInFrame(nodes, "frame");
			ui::SelectionBitset frames;
			frames.Assign(static_cast<u32>(document->View().m_Frames.size()), false);
			document->DeleteSelection(nodes, frames);
			document->Undo();
			const ui::Vec2 origin = { 0.0f, 0.0f };
			document->AddNode(1, origin);
			std::vector<u8> written;
			const undo::UndoFileStatus status = undo::WriteHistory(document->RestorableHistory(), fuzz::Context(), written);
			FUZZ_REQUIRE(status == undo::UndoFileStatus::OK, undo::GetUndoFileStatusName(status));

			return written;
		}();

		return bytes;
	}

	// Reads what a restored row holds: the canvas view and the saved text of the document.
	void ReadRows(const editor::MaterialDocument& document)
	{
		const std::string text = editor::WriteDocumentText(fuzz::EditorRegistry(), editor::DescribeDocumentFile(document));
		FUZZ_REQUIRE(!text.empty(), "a restored document cannot be written");
	}

	void Seal(u8* data, std::size_t size)
	{
		std::memcpy(data, &undo::UNDO_FILE_MAGIC, sizeof(u32));
		std::memcpy(data + sizeof(u32), &undo::UNDO_FILE_VERSION, sizeof(u32));
		std::memcpy(data + 2 * sizeof(u32), &fuzz::UNDO_DOCUMENT_HASH, sizeof(u64));
		const u64 checksum = core::HashBytes64(data, size - CHECKSUM_BYTES);
		std::memcpy(data + size - CHECKSUM_BYTES, &checksum, CHECKSUM_BYTES);
	}
} // namespace

extern "C" std::size_t LLVMFuzzerCustomMutator(u8* data, std::size_t size, std::size_t maxSize, u32 seed)
{
	const std::vector<u8>& start = SeedBytes();

	const std::size_t startSize = start.size();
	const bool isRestart = size < HEADER_BYTES + CHECKSUM_BYTES || seed % RESTART_PERIOD == 0;

	if (isRestart && startSize <= maxSize)
	{
		std::memcpy(data, start.data(), start.size());
		size = start.size();
	}

	std::size_t mutated = LLVMFuzzerMutate(data, size, maxSize);
	mutated = std::max(mutated, HEADER_BYTES + CHECKSUM_BYTES);

	if (mutated <= maxSize)
	{
		Seal(data, mutated);
	}

	return std::min(mutated, maxSize);
}

extern "C" int LLVMFuzzerTestOneInput(const u8* data, std::size_t size)
{
	const std::unique_ptr<editor::MaterialDocument> document = fuzz::BuildBase();
	undo::UndoHistory& history = document->RestorableHistory();

	const std::span<const u8> bytes = { data, size };

	if (undo::ReadHistory(bytes, fuzz::Context(), history) != undo::UndoFileStatus::OK)
	{
		return 0;
	}

	const u32 stepCount = static_cast<u32>(history.m_Steps.size());

	for (u32 walk = 0; walk < WALK_LIMIT; ++walk)
	{
		if (!document->Undo())
		{
			break;
		}

		document->Update();
	}

	ReadRows(*document);

	for (u32 walk = 0; walk < WALK_LIMIT; ++walk)
	{
		if (!document->Redo())
		{
			break;
		}

		document->Update();
	}

	ReadRows(*document);

	for (u32 step = 0; step < stepCount && step < WALK_LIMIT; ++step)
	{
		document->JumpToStep(stepCount - 1 - step);
		document->Update();
		document->JumpToStep(step);
		document->Update();
	}

	return 0;
}
