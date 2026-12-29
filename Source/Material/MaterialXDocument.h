// Source/Material/MaterialXDocument.h
// The boundary with the vendored MaterialXCore and MaterialXFormat libraries (version in Cmake/MaterialXVersion.cmake).
//
// Reading:
//   - The library reads a .mtlx file into its own document.
//   - That document is upgraded to the current MaterialX version.
//   - It is validated against the standard definitions (libraries/stdlib/stdlib_defs.mtlx, compiled in).
//   - Then it is copied into the plain element table below.
//
// Who sees what:
//   - The importer and exporter (MaterialXImport.cpp, MaterialXExport.cpp) work only on that table.
//   - They never see a library type.
//   - Writing goes the other way: table -> library document -> text.
//
// Why a table and not the library's objects:
//   - The library is object-oriented (shared pointers, virtual classes) and reports errors by throwing.
//   - Our material code is data-oriented and exception-free.
//   - So the library stays inside MaterialXDocument.cpp, and every call there is wrapped in try/catch.
//   - What comes out is plain rows that the debugger shows as they are: one Element per XML element, parents before children.
//
// USAGE:
//   material::mtlx::Document document; material::Report report;
//   if (material::mtlx::ReadDocument(text, document, report)) {
//       const material::mtlx::Element& root = document.m_Elements[document.m_Root];   // <materialx>
//       for (u32 child : root.m_Children) { ... document.m_Elements[child].m_Category ... }
//   }
//   material::mtlx::Document out = material::mtlx::MakeDocument();
//   const u32 node = material::mtlx::AddElement(out, out.m_Root, "multiply", "tint");
//   material::mtlx::SetAttribute(out, node, "type", "color3");
//   std::string text; material::mtlx::WriteDocument(out, text, report);

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Material/MaterialX.h"

namespace material::mtlx
{
	inline constexpr u32 NO_ELEMENT = 0xffffffffu;
	// Element categories that are not MaterialX elements but XML constructs the writer turns back into XML.
	inline constexpr const char* COMMENT_CATEGORY = "comment"; // its text is the "doc" attribute
	inline constexpr const char* COMMENT_TEXT_ATTRIBUTE = "doc";

	struct ElementAttribute
	{
		std::string m_Name;
		std::string m_Value;
	};

	struct Element
	{
		// the XML tag: a node category ("multiply"), "nodegraph", "input", "output", "nodedef", ...
		std::string m_Category;
		std::string m_Name; // the "name" attribute (empty for the root and for comments)
		// every other attribute, in the order of the file
		std::vector<ElementAttribute> m_Attributes;
		std::vector<u32> m_Children; // element indices, in document order
		u32 m_Parent = NO_ELEMENT;
	};

	struct Document
	{
		// parents before children; m_Elements[m_Root] is <materialx>
		std::vector<Element> m_Elements;
		u32 m_Root = NO_ELEMENT;
	};

	// Reads .mtlx text through the MaterialX library.
	//
	// Errors (False with an ERROR in `report`):
	//   - The text is longer than 16 MiB, is not XML, its root is not <materialx>, or the library rejects it.
	//
	// On success:
	//   - The document is upgraded to MaterialX 1.39.
	//   - `report` holds a WARNING for each thing the library skips without a word.
	//     Such things are a second element with the same name in one parent, and an xi:include.
	//     An xi:include is never followed: files are not read on behalf of a document.
	//   - `report` holds an INFO line per validation message of the library.
	bool ReadDocument(std::string_view text, Document& document, Report& report);

	// Writes the table as MaterialX XML through the library (escaping, indentation and the XML declaration are the library's).
	// False with an ERROR in `report` when the library refuses the table (two children with one name, an invalid name).
	// Validation messages of the written document are reported as WARNING: the exporter's own output must validate.
	bool WriteDocument(const Document& document, std::string& text, Report& report);

	// A document holding only the <materialx> root with the version attribute of the library ("1.39").
	Document MakeDocument();

	// Appends a child element and returns its index.
	u32 AddElement(Document& document, u32 parent, std::string_view category, std::string_view name);

	// Sets (or replaces) an attribute; "name" is not an attribute here, it is Element::m_Name.
	void SetAttribute(Document& document, u32 element, std::string_view name, std::string_view value);

	// The attribute value, or nullptr when the element has no such attribute.
	const std::string* FindAttribute(const Element& element, std::string_view name);

	// The attribute value or `fallback` (empty string when absent).
	std::string_view AttributeOr(const Element& element, std::string_view name, std::string_view fallback = {});

	// The child of category `category` named `name`, or NO_ELEMENT.
	u32 FindChild(const Document& document, u32 element, std::string_view category, std::string_view name);
} // namespace material::mtlx
