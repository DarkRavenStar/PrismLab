// source/material/Xml.h
// A small XML reader and writer helpers for the MaterialX interchange (MaterialX.h). Elements, attributes, comments,
// the XML declaration, DOCTYPE and CDATA are read; text content is dropped (MaterialX carries everything in attributes);
// the five predefined entities and numeric character references are decoded in attribute values.
// Not a general XML library: no namespaces, no external entities, no validation. Malformed text gives an error string
// with the line number, never an exception. Nesting is limited to MAX_XML_DEPTH so hostile files cannot exhaust the stack.
// USAGE:
//   material::xml::Document document; std::string error;
//   if (material::xml::Parse(text, document, &error)) { const xml::Element& root = document.m_Elements[document.m_Root]; }
#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <core/BasicTypes.h>

namespace material::xml
{
constexpr u32 MAX_XML_DEPTH = 128;
constexpr u32 INVALID_ELEMENT = 0xffffffffu;

struct Attribute
{
    std::string m_Name;
    std::string m_Value;
};

struct Element
{
    std::string m_Name;
    std::vector<Attribute> m_Attributes;
    std::vector<u32> m_Children;  // element indices, in document order
    u32 m_Parent = INVALID_ELEMENT;
};

struct Document
{
    std::vector<Element> m_Elements;  // parents before children
    u32 m_Root = INVALID_ELEMENT;
};

bool Parse(std::string_view text, Document& document, std::string* error);

// The attribute value, or nullptr when the element has no such attribute.
const std::string* FindAttribute(const Element& element, std::string_view name);
// The attribute value or `fallback` (empty string when absent).
std::string_view AttributeOr(const Element& element, std::string_view name, std::string_view fallback = {});

// Escapes & < > " ' for use inside a double-quoted attribute value.
std::string EscapeAttribute(std::string_view text);
}  // namespace material::xml
