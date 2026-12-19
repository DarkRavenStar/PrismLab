// Source/Material/MaterialXMapping.h
// Internal to the MaterialX reader and writer: the view of the node catalogue's `mtlx*` metadata (Nodes/*.meta) and small
// helpers for value text. The mapping is documented for users in Docs/Modules/Material.md ("MaterialX").

#pragma once

#include <array>
#include <string>
#include <string_view>

#include "Material/MaterialX.h"

namespace material::mtlx
{
	// The code path of a kind (MaterialXForm, from the kind's `mtlx_form` in Nodes/*.meta).
	using Form = MaterialXForm;

	// What the catalogue says about one kind's MaterialX mapping: the node category and type, and the MaterialX names of its
	// sockets, all read from the reflected `@node` record (`mtlx`, `mtlx_type`, `mtlx_inputs`, `mtlx_outputs`).
	struct NodeTypeMapping
	{
		Form m_Form = Form::NONE; // NONE: the node type has no `mtlx` entry
		const char* m_Category = "";
		const char* m_Type = "";
		const NodeCatalog* m_Catalogue = nullptr;
		u32 m_NodeType = 0; // index of the node type in the catalogue

		// MaterialX name of input / output `index` ("" when the record names none).
		const char* InputName(u32 index) const;

		const char* OutputName(u32 index) const;
	};

	// Borrows catalogue storage; keep it alive and unchanged while using the mapping and its socket names.
	// An invalid or unmapped kind has form NONE; socket name access requires a valid kind and index.
	NodeTypeMapping MappingFor(const NodeCatalog& catalogue, u32 nodeType);

	// First kind with this code path, INVALID_TYPE when the catalogue has none.
	u32 FindNodeTypeByForm(const NodeCatalog& catalogue, Form form);

	// Names that tie a PrismLab convention to a MaterialX construct (documented in Docs/Modules/Material.md).
	// helper nodes written beside a node carry this in their name
	inline constexpr const char* HELPER_MARK = "__";
	inline constexpr const char* FRESNEL_NODEDEF = "ND_prism_fresnel_float";
	inline constexpr const char* FRESNEL_NODEGRAPH = "NG_prism_fresnel_float";
	// image file "prismlab-slot-<n>.png" = texture slot n
	inline constexpr const char* TEXTURE_FILE_PREFIX = "prismlab-slot-";
	inline constexpr const char* TEXTURE_FILE_SUFFIX = ".png";
	// MaterialX category of the view direction. It points from the eye to the surface (libraries/nprlib: the shading
	// languages' view vector), so PrismLab's ViewDirection (surface to camera) is that node multiplied by -1.
	inline constexpr const char* VIEW_DIRECTION_CATEGORY = "viewdirection";
	inline constexpr f32 VIEW_FLIP = -1.0f;
	inline constexpr f32 POSITION_UNIT = 200.0f; // canvas pixels per MaterialX xpos / ypos unit
	// The fixed colours of CheckerTexture (Compiler.cpp). The tile at the origin is dark; in MaterialX's checkerboard
	// (stdlib_ng.mtlx) that tile takes `color2`, so the file has color1 = light and color2 = dark.
	inline constexpr f32 CHECKER_DARK = 0.2f;
	inline constexpr f32 CHECKER_LIGHT = 0.8f;

	// MaterialX type name of a socket type ("float", "vector2", "vector3", "color3", "surfaceshader").
	const char* TypeName(SocketType type);

	// Number of numeric components of a socket type's value (0 for SURFACE).
	u32 ComponentCount(SocketType type);

	// "x" / "x, y" / "x, y, z" with enough digits to read back the same float.
	std::string FormatValue(const Vec4& value, u32 componentCount);

	// Uses up to nine significant digits; both signs of zero become "0".
	std::string FormatFloat(f32 value);

	// Parses a MaterialX value of `componentCount` numbers (comma or space separated). False when the count is wrong.
	// Numbers use the C locale (commas always separate) and must be finite: "nan", "inf", hex floats and a number that overflows are refused.
	bool ParseValue(std::string_view text, u32 componentCount, Vec4& value);

	// Accepts a finite decimal token of at most 63 bytes; leaves number unchanged on failure.
	bool ParseFiniteFloat(std::string_view token, f32& number);

	// MaterialX booleans are exactly "true" and "false"; the number is 1 or 0.
	bool ParseBoolean(std::string_view text, f32& number);

	// True when an output of type `from` may feed an input of type `to` without a MaterialX convert node
	// (identical types); the PrismLab rules (float broadcast, colour <-> vec3) need a convert in the file.
	bool IsSameType(SocketType from, SocketType to);
} // namespace material::mtlx
