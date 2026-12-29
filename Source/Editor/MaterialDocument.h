// Source/Editor/MaterialDocument.h
// MaterialDocument: the editor's document as a material graph.
//
// How it works:
//   - Node types and socket types come from Source/Material (its .meta catalogue).
//   - Edits go through engine::graph commands (GraphDocument).
//   - Every change is compiled again: Lower -> Optimize -> HLSL.
//   - Diagnostics are shown on the offending node.
//
// Thumbnails:
//   - Per node, computed by the CPU interpreter.
//   - Cached by a content hash of the node's upstream IR, so only dirty nodes are evaluated again.
//
// USAGE (renderer side): `const editor::MaterialResult* m = workspace.m_Document->Material();` after DrawWorkspace
//   - When m->m_Version changed, rebuild the preview pipeline from m->m_Hlsl.
//   - Upload m->m_Parameters, packed by m->m_ParameterPlaces, as its constant buffer (Docs/Modules/Material.md "Shader API").
//   - While m->m_IsOk is false the fields are the last good compile, if any.

#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "Editor/GraphDocument.h"
#include "Material/CompileSystem.h"
#include "Material/Compiler.h"
#include "Material/MaterialX.h"
#include "UI/Canvas.h"

namespace editor
{
	// Hash of one constant or parameter value, part of the key of the node thumbnail cache: it covers every bit of the
	// four components, so different values do not share a thumbnail.
	u64 HashPreviewValue(const material::Vec4& value);

	// False when the node catalogue did not build from the generated records (an error in Source/Material/Nodes/*.meta): the material scenes do not exist.
	bool IsMaterialSceneAvailable();

	// "pbr": a small OpenPBR material (checker, tint, Fresnel, roughness). "pbr_error": the same with the output unlinked,
	// to show a diagnostic on a node. nullptr for other names or when IsMaterialSceneAvailable() is false.
	std::unique_ptr<IDocument> MakeMaterialScene(const char* name);

	// The node catalogue of the material documents (empty when IsMaterialSceneAvailable() is false).
	const material::NodeCatalog& MaterialCatalogue();

	class MaterialDocument final : public GraphDocument
	{
	public:
		static constexpr u32 THUMBNAIL_SIZE = 12; // samples per side
		// distinct thumbnails kept before the cache starts again
		static constexpr u32 THUMBNAIL_CACHE_LIMIT = 4096;

		MaterialDocument(const char* name, const std::vector<NodeType>* nodeTypes, const graph::TypeRules* rules);

		const char* TypeName() const override;

		void Update() override;

		void SetJobSystem(jobs::JobSystem* jobSystem) override
		{
			m_Context.m_Jobs = jobSystem;
		}

		void SetMemory(const core::MemoryContext* memory) override
		{
			m_Context.m_Memory = memory;
		}

		const MaterialResult* Material() const override
		{
			return &m_Result;
		}

		const char* NodeDiagnostic(u32 node) const override;

		u32 AddReroute(ui::Vec2, ui::SocketType) override
		{
			return ui::INVALID_INDEX; // material graphs have no reroute type yet
		}

		bool CanAddReroute() const override
		{
			return false;
		}

		// Scene building helpers (no undo entries when followed by ResetHistory).
		u32 AddSceneNode(const char* nodeTypeName, ui::Vec2 pos);

		// Node indices must be valid; false if a named socket is missing or the graph rejects the link (counted in LoadIssueCount).
		bool ConnectByName(u32 fromNode, const char* output, u32 toNode, const char* input);

		// `node` must be valid; a missing input name leaves the document unchanged.
		void SetInputValue(u32 node, const char* input, f32 value);

		// `node` must be valid; a missing input name leaves the document unchanged.
		void SetInputColor(u32 node, const char* input, const ui::ColorRGBA& color);

		void ResetHistory();

		// MaterialX interchange (Source/Material/MaterialX.h): the document as nodes, links and values; positions are canvas units.
		material::MaterialDescription Describe() const;

		// Describe() as the preview shows it: bypassed nodes are passed through (material::ApplyBypass). For files that
		// have no bypass flag of their own; warnings go to `report`.
		material::MaterialDescription DescribeWithBypass(material::Report& report) const;

		// Number of thumbnails evaluated by the last Update (tests: unchanged nodes are not evaluated again).
		u32 LastThumbnailEvaluations() const
		{
			return m_LastEvaluationCount;
		}

		using Thumbnail = std::array<u32, THUMBNAIL_SIZE * THUMBNAIL_SIZE>;

		// What names a thumbnail: two hashes of the node's upstream expression made by different mixing steps. Both must
		// match for two nodes to share a thumbnail, so a collision of one 64-bit hash alone (about 2^-64 per pair) cannot give
		// a node the pixels of another expression. The hashes follow the expression's values bit for bit; the cache does not
		// keep the expressions themselves, so equality is of the 128 bits, not of the expressions.
		struct ThumbnailKey
		{
			u64 m_Primary = 0;
			u64 m_Check = 0;

			bool operator==(const ThumbnailKey&) const = default;
		};

		// key -> thumbnail: parallel flat arrays and an open-addressing table over them
		struct ThumbnailCache
		{
			std::vector<ThumbnailKey> m_Keys;
			std::vector<Thumbnail> m_Pixels;
			// power of two size, entry = index into m_Keys or ui::INVALID_INDEX
			std::vector<u32> m_Table;

			void Clear();

			// ui::INVALID_INDEX when no entry has both hashes of `key`
			u32 Find(const ThumbnailKey& key) const;

			// the index of `key`, added with a blank thumbnail when it was missing
			u32 Insert(const ThumbnailKey& key);
		};

	protected:
		void DecorateViewNode(u32 viewIndex, graph::NodeHandle node, ui::NodeRow& row) const override;

	private:
		material::SocketDefaults BuildDefaults() const; // values typed into unlinked inputs

		// BuildDefaults into the caller's tables (their memory reused); `nodes` is scratch.
		void FillDefaults(material::SocketDefaults& defaults, std::vector<graph::NodeHandle>& nodes) const;

		u32 FindInput(u32 node, const char* input) const;

		bool BakeValuesThatDoNotFit(core::Allocator allocator);

		void EmitShaderText(const material::IR& ir);

		void BuildThumbnails(const material::IR& ir);

		void FindMissingThumbnailNodes(const material::IR& ir, u32 slotCount);

		void RenderMissingThumbnails(const material::IR& ir);

		void AssignNodeThumbnails(const material::IR& ir, u32 slotCount);

		u32 m_CompiledRevision = 0;
		MaterialResult m_Result;
		std::vector<std::string> m_NodeDiagnostics; // by node slot

		// content hash of a node's result -> its thumbnail
		ThumbnailCache m_Thumbnails;
		// scratch of BuildThumbnails, kept so a recompile allocates nothing once the capacities have settled
		std::vector<ThumbnailKey> m_InstructionHashes;
		std::vector<u32> m_ResultInstruction;
		std::vector<u32> m_FirstOutputValues; // LowerOptions::m_FirstOutputValues of the last lowering
		std::vector<u8> m_IsResultPreferred;
		std::vector<u32> m_MissingNodes;
		std::vector<u32> m_MissingValues;
		std::vector<material::Vec4> m_ThumbnailColors;
		std::vector<material::PacketScratch> m_ImageScratch; // the interpreter's per-item buffers, kept between recompiles
		std::vector<material::Vec4> m_CenterValues;
		std::vector<u8> m_IsBypassed; // scratch of Update, by node slot
		// More scratch of Update, kept so a recompile (every frame of a value drag) takes nothing from the heap once the
		// capacities have settled.
		material::SocketDefaults m_Defaults;
		std::vector<graph::NodeHandle> m_DefaultsNodes;
		material::IR m_IR;
		material::IR m_OptimizeSpare; // Optimize compacts into it, then swaps it with m_IR
		std::vector<material::Diagnostic> m_Diagnostics;
		std::string m_HlslScratch; // the new text; swapped into m_Result.m_Hlsl when it changed
		std::vector<material::ParameterPlace> m_PlacesScratch; // of the new text; swapped into m_Result with its parameters
		std::vector<u32> m_DiagnosticSlots; // the m_NodeDiagnostics slots the last Update wrote
		// by node slot: index into m_Thumbnails.m_Pixels, ui::INVALID_INDEX = none
		std::vector<u32> m_NodeThumbnails;
		// by node slot: packed surface colour + 1, 0 = not a surface node
		std::vector<u32> m_NodeSurfaceColors;
		u32 m_LastEvaluationCount = 0;
		// the application's job system, set by the workspace; null = inline
		material::MaterialContext m_Context;
	};

	// The thumbnail key of every instruction of `ir` (one entry per instruction): the op, type, immediate (constants and
	// parameters by value) and the keys of its operands, each folded into both halves. `keys` is resized to ir.Count().
	void ComputeInstructionKeys(const material::IR& ir, std::vector<MaterialDocument::ThumbnailKey>& keys);

	// The graph of File > New document: a surface linked to the material output, so that it compiles, with an empty undo
	// history. Null when IsMaterialSceneAvailable() is false.
	std::unique_ptr<MaterialDocument> MakeNewMaterialDocument();

	// An empty material graph for tours and other workflows that add their own nodes.
	std::unique_ptr<MaterialDocument> MakeEmptyMaterialDocument();

	// A new material document with the nodes, links and values of `description` (a MaterialX import); null when the build
	// has no material catalogue or the description names a type it does not have. `name` must outlive the document.
	// A link the graph refuses (type rule, cycle, second link into one input) is left out; `skippedLinkCount` (optional) receives how many.
	std::unique_ptr<MaterialDocument> MakeMaterialDocument
	(
		const material::MaterialDescription& description,
		const char* name,
		u32* skippedLinkCount = nullptr
	);
} // namespace editor
