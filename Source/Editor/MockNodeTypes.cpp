// Source/Editor/MockNodeTypes.cpp
// The mock node catalogue (about thirty kinds across all categories and all socket types).

#include "Editor/MockNodeTypes.h"

#include <cctype>
#include <cstring>

#include "UI/Canvas.h"
#include "UI/Theme.h"

namespace
{

	constexpr ui::ColorRGBA DEFAULT_SOCKET_COLOR =
	{
		.r = 0.502f,
		.g = 0.502f,
		.b = 0.502f,
		.a = 1.0f,
	};

	editor::SocketDeclaration FloatSocket(const char* name, f32 value = 0.0f, bool varying = false)
	{
		return
		{
			.m_Name = name,
			.m_Type = ui::SocketType::FLOAT,
			.m_Value = value,
			.m_Color = DEFAULT_SOCKET_COLOR,
			.m_Shape = varying ? ui::SocketShape::DIAMOND : ui::SocketShape::CIRCLE,
			.m_HasValue = true,
		};
	}

	editor::SocketDeclaration IntSocket(const char* name, f32 value = 0.0f)
	{
		return
		{ .m_Name = name,
				 .m_Type = ui::SocketType::INT,
				 .m_Value = value,
				 .m_Color = DEFAULT_SOCKET_COLOR,
				 .m_Shape = ui::SocketShape::CIRCLE,
				 .m_HasValue = true };
	}

	editor::SocketDeclaration BoolSocket(const char* name, bool value = false)
	{
		return
		{
			.m_Name = name,
			.m_Type = ui::SocketType::BOOL,
			.m_Value = value ? 1.0f : 0.0f,
			.m_Color = DEFAULT_SOCKET_COLOR,
			.m_Shape = ui::SocketShape::CIRCLE,
			.m_HasValue = true,
		};
	}

	editor::SocketDeclaration VectorSocket(const char* name, f32 value = 0.0f, bool varying = true, bool hasValue = true)
	{
		return
		{
			.m_Name = name,
			.m_Type = ui::SocketType::VECTOR,
			.m_Shape = varying ? ui::SocketShape::DIAMOND : ui::SocketShape::CIRCLE,
			.m_HasValue = hasValue,
			.m_Vector = { value, value, value },
		};
	}

	editor::SocketDeclaration ColorSocket(const char* name, ui::ColorRGBA color = DEFAULT_SOCKET_COLOR, bool varying = false)
	{
		return
		{ .m_Name = name,
				 .m_Type = ui::SocketType::COLOR,
				 .m_Value = 0.0f,
				 .m_Color = color,
				 .m_Shape = varying ? ui::SocketShape::DIAMOND : ui::SocketShape::CIRCLE,
				 .m_HasValue = true };
	}

	editor::SocketDeclaration ShaderSocket(const char* name)
	{
		return
		{ .m_Name = name,
				 .m_Type = ui::SocketType::SHADER,
				 .m_Value = 0.0f,
				 .m_Color = DEFAULT_SOCKET_COLOR,
				 .m_Shape = ui::SocketShape::CIRCLE,
				 .m_HasValue = false };
	}
	editor::SocketDeclaration MaskSocket(const char* name, bool varying = true)
	{
		return
		{
			.m_Name = name,
			.m_Type = ui::SocketType::MASK,
			.m_Value = 0.0f,
			.m_Color = DEFAULT_SOCKET_COLOR,
			.m_Shape = varying ? ui::SocketShape::DIAMOND : ui::SocketShape::CIRCLE,
			.m_HasValue = false,
		};
	}
	editor::SocketDeclaration TextureSocket(const char* name)
	{
		return
		{
			.m_Name = name,
			.m_Type = ui::SocketType::TEXTURE,
			.m_Value = 0.0f,
			.m_Color = DEFAULT_SOCKET_COLOR,
			.m_Shape = ui::SocketShape::SQUARE,
			.m_HasValue = false,
		};
	}
	editor::SocketDeclaration StringSocket(const char* name)
	{
		return
		{ .m_Name = name,
				 .m_Type = ui::SocketType::STRING,
				 .m_Value = 0.0f,
				 .m_Color = DEFAULT_SOCKET_COLOR,
				 .m_Shape = ui::SocketShape::CIRCLE,
				 .m_HasValue = false };
	}

	static void AddInputNodeTypes(std::vector<editor::NodeType>& kinds)
	{
		const u32 previewFlag = ui::NODE_SHOW_PREVIEW;
		kinds.push_back({ .m_Name = "Texture Coordinate",
						  .m_Category = ui::NodeCategory::INPUT,
						  .m_Description = "UV, object and camera coordinates",
						  .m_Outputs =
						  { VectorSocket("UV", 0, true, false),
										 VectorSocket("Object", 0, true, false),
										 VectorSocket("Normal", 0, true, false) },
						  .m_Inputs = {},
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.184f,
							  .g = 0.373f,
							  .b = 0.561f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Time",
						  .m_Category = ui::NodeCategory::INPUT,
						  .m_Description = "Seconds since start",
						  .m_Outputs = { FloatSocket("Seconds") },
						  .m_Inputs = {},
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.184f,
							  .g = 0.373f,
							  .b = 0.561f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Value",
						  .m_Category = ui::NodeCategory::INPUT,
						  .m_Description = "A constant number",
						  .m_Outputs = { FloatSocket("Value") },
						  .m_Inputs = { FloatSocket("Value", 0.5f) },
						  .m_Flags = 0,
						  .m_PreviewColor = DEFAULT_SOCKET_COLOR });

		kinds.push_back({ .m_Name = "RGB",
						  .m_Category = ui::NodeCategory::INPUT,
						  .m_Description = "A constant colour",
						  .m_Outputs = { ColorSocket("Color") },
						  .m_Inputs =
						  { ColorSocket
						  (
							  "Color",
							  {
								  .r = 0.851f,
								  .g = 0.416f,
								  .b = 0.227f,
								  .a = 1.0f,
							  }
						  ) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
							  .r = 0.851f,
							  .g = 0.416f,
							  .b = 0.227f,
							  .a = 1.0f,
						  } });
	}

	static void AddTextureNodeTypesA(std::vector<editor::NodeType>& kinds)
	{
		const u32 previewFlag = ui::NODE_SHOW_PREVIEW;
		kinds.push_back({ .m_Name = "Noise Texture",
						  .m_Category = ui::NodeCategory::TEXTURE,
						  .m_Description = "Fractal noise",
						  .m_Outputs =
						  { FloatSocket("Fac", 0, true),
										 ColorSocket("Color", DEFAULT_SOCKET_COLOR, true) },
						  .m_Inputs =
						  { VectorSocket("Vector", 0, true, false),
										FloatSocket("Scale", 5.0f),
										FloatSocket("Detail", 2.0f),
										FloatSocket("Roughness", 0.5f) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
						      .r = 0.561f,
						      .g = 0.478f,
						      .b = 0.353f,
						      .a = 1.0f,
						  },
						  .m_Badge = "GPU" });

		kinds.push_back({ .m_Name = "Image Texture",
						  .m_Category = ui::NodeCategory::TEXTURE,
						  .m_Description = "Sample an image",
						  .m_Outputs =
						  { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true),
										 FloatSocket("Alpha", 0, true) },
						  .m_Inputs =
						  { VectorSocket("Vector", 0, true, false),
										TextureSocket("Image") },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
						      .r = 0.31f,
						      .g = 0.498f,
						      .b = 0.624f,
						      .a = 1.0f,
						  },
						  .m_Badge = "GPU" });
	}

	static void AddTextureNodeTypesB(std::vector<editor::NodeType>& kinds)
	{
		const u32 previewFlag = ui::NODE_SHOW_PREVIEW;
		kinds.push_back({ .m_Name = "Checker Texture",
						  .m_Category = ui::NodeCategory::TEXTURE,
						  .m_Description = "Two-colour checker",
						  .m_Outputs = { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true),
						  	FloatSocket("Fac", 0, true) },
						  .m_Inputs =
						  { VectorSocket("Vector", 0, true, false),
										ColorSocket
										(
											"Color1",
											{
												.r = 0.902f,
												.g = 0.902f,
												.b = 0.902f,
												.a = 1.0f,
											}
										),
										ColorSocket
										(
											"Color2",
											{
												.r = 0.125f,
												.g = 0.125f,
												.b = 0.125f,
												.a = 1.0f,
											}
										),
										FloatSocket("Scale", 5.0f) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
							  .r = 0.69f,
							  .g = 0.69f,
							  .b = 0.69f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Gradient Texture",
						  .m_Category = ui::NodeCategory::TEXTURE,
						  .m_Description = "Linear gradient",
						  .m_Outputs = { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true),
						  	FloatSocket("Fac", 0, true) },
						  .m_Inputs = { VectorSocket("Vector", 0, true, false) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
							  .r = 0.416f,
							  .g = 0.416f,
							  .b = 0.627f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Voronoi Texture",
						  .m_Category = ui::NodeCategory::TEXTURE,
						  .m_Description = "Cellular noise",
						  .m_Outputs =
						  { FloatSocket("Distance", 0, true),
										 ColorSocket("Color", DEFAULT_SOCKET_COLOR, true) },
						  .m_Inputs =
						  { VectorSocket("Vector", 0, true, false),
										FloatSocket("Scale", 5.0f),
										FloatSocket("Randomness", 1.0f) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
						      .r = 0.353f,
						      .g = 0.604f,
						      .b = 0.541f,
						      .a = 1.0f,
						  },
						  .m_Badge = "GPU" });
	}

	static void AddColorNodeTypes(std::vector<editor::NodeType>& kinds)
	{
		const u32 previewFlag = ui::NODE_SHOW_PREVIEW;
		kinds.push_back({ .m_Name = "Mix Color",
						  .m_Category = ui::NodeCategory::COLOR,
						  .m_Description = "Blend two colours",
						  .m_Outputs = { ColorSocket("Result", DEFAULT_SOCKET_COLOR, true) },
						  .m_Inputs =
						  { FloatSocket("Factor", 0.5f),
										ColorSocket
										(
											"A",
											{
												.r = 0.188f,
												.g = 0.188f,
												.b = 0.188f,
												.a = 1.0f,
											}
										),
										ColorSocket
										(
											"B",
											{
												.r = 0.784f,
												.g = 0.784f,
												.b = 0.784f,
												.a = 1.0f,
											}
										) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
							  .r = 0.541f,
							  .g = 0.416f,
							  .b = 0.604f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Color Ramp",
						  .m_Category = ui::NodeCategory::COLOR,
						  .m_Description = "Map a value to a gradient",
						  .m_Outputs = { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true),
						  	FloatSocket("Alpha", 0, true) },
						  .m_Inputs = { FloatSocket("Fac", 0.5f, true) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
							  .r = 0.604f,
							  .g = 0.478f,
							  .b = 0.353f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Hue Saturation",
						  .m_Category = ui::NodeCategory::COLOR,
						  .m_Description = "Adjust hue, saturation, value",
						  .m_Outputs = { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true) },
						  .m_Inputs =
						  { FloatSocket("Hue", 0.5f),
										FloatSocket("Saturation", 1.0f),
										FloatSocket("Value", 1.0f),
										ColorSocket("Color") },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.478f,
							  .g = 0.416f,
							  .b = 0.651f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Invert",
						  .m_Category = ui::NodeCategory::COLOR,
						  .m_Description = "Invert a colour",
						  .m_Outputs = { ColorSocket("Color", DEFAULT_SOCKET_COLOR, true) },
						  .m_Inputs = { FloatSocket("Fac", 1.0f), ColorSocket("Color") },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.478f,
							  .g = 0.416f,
							  .b = 0.651f,
							  .a = 1.0f,
						  } });
	}

	static void AddVectorNodeTypes(std::vector<editor::NodeType>& kinds)
	{
		kinds.push_back({ .m_Name = "Mapping",
						  .m_Category = ui::NodeCategory::VECTOR,
						  .m_Description = "Translate, rotate and scale coordinates",
						  .m_Outputs = { VectorSocket("Vector") },
						  .m_Inputs =
						  { VectorSocket("Vector", 0, true, false),
										VectorSocket("Location", 0.0f, false),
										VectorSocket("Rotation", 0.0f, false),
										VectorSocket("Scale", 1.0f, false) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.247f,
							  .g = 0.247f,
							  .b = 0.659f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Normal Map",
						  .m_Category = ui::NodeCategory::VECTOR,
						  .m_Description = "Convert a normal map to a normal",
						  .m_Outputs = { VectorSocket("Normal") },
						  .m_Inputs =
						  { FloatSocket("Strength", 1.0f),
										ColorSocket
										(
											"Color",
											{
												.r = 0.502f,
												.g = 0.502f,
												.b = 1.0f,
												.a = 1.0f,
											},
											true
										) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.247f,
							  .g = 0.247f,
							  .b = 0.659f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Vector Math",
						  .m_Category = ui::NodeCategory::VECTOR,
						  .m_Description = "Operate on vectors",
						  .m_Outputs = { VectorSocket("Result"), FloatSocket("Value", 0, true) },
						  .m_Inputs = { VectorSocket("A", 0.0f, true),
						  	VectorSocket("B", 1.0f, true) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.247f,
							  .g = 0.247f,
							  .b = 0.659f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Bump",
						  .m_Category = ui::NodeCategory::VECTOR,
						  .m_Description = "Perturb the normal from a height",
						  .m_Outputs = { VectorSocket("Normal") },
						  .m_Inputs =
						  { FloatSocket("Strength", 1.0f),
										FloatSocket("Height", 0, true),
										VectorSocket("Normal", 0, true, false) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.247f,
							  .g = 0.247f,
							  .b = 0.659f,
							  .a = 1.0f,
						  } });
	}

	static void AddShaderNodeTypesA(std::vector<editor::NodeType>& kinds)
	{
		const u32 previewFlag = ui::NODE_SHOW_PREVIEW;
		kinds.push_back({ .m_Name = "Principled BSDF",
						  .m_Category = ui::NodeCategory::SHADER,
						  .m_Description = "Physically based surface",
						  .m_Outputs = { ShaderSocket("BSDF") },
						  .m_Inputs =
						  { ColorSocket
										(
											"Base Color",
											{
											    .r = 0.8f,
											    .g = 0.478f,
											    .b = 0.227f,
											    .a = 1.0f,
											}
										),
										FloatSocket("Metallic", 0.0f),
										FloatSocket("Roughness", 0.5f),
										FloatSocket("IOR", 1.45f),
										VectorSocket("Normal", 0, true, false),
										ColorSocket
										(
											"Emission",
											{
											    .r = 0.0f,
											    .g = 0.0f,
											    .b = 0.0f,
											    .a = 1.0f,
											}
										) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
						      .r = 0.8f,
						      .g = 0.478f,
						      .b = 0.227f,
						      .a = 1.0f,
						  },
						  .m_Badge = "GPU" });

		kinds.push_back({ .m_Name = "Diffuse BSDF",
						  .m_Category = ui::NodeCategory::SHADER,
						  .m_Description = "Lambert diffuse",
						  .m_Outputs = { ShaderSocket("BSDF") },
						  .m_Inputs =
						  { ColorSocket
										(
											"Color",
											{
												.r = 0.8f,
												.g = 0.8f,
												.b = 0.8f,
												.a = 1.0f,
											}
										),
										FloatSocket("Roughness", 0.0f),
										VectorSocket("Normal", 0, true, false) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
							  .r = 0.69f,
							  .g = 0.69f,
							  .b = 0.69f,
							  .a = 1.0f,
						  } });
	}

	static void AddShaderNodeTypesB(std::vector<editor::NodeType>& kinds)
	{
		const u32 previewFlag = ui::NODE_SHOW_PREVIEW;
		kinds.push_back({ .m_Name = "Emission",
						  .m_Category = ui::NodeCategory::SHADER,
						  .m_Description = "Light-emitting surface",
						  .m_Outputs = { ShaderSocket("Emission") },
						  .m_Inputs =
						  { ColorSocket
										(
											"Color",
											{
												.r = 1.0f,
												.g = 0.851f,
												.b = 0.541f,
												.a = 1.0f,
											}
										),
										FloatSocket("Strength", 1.0f) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
							  .r = 1.0f,
							  .g = 0.851f,
							  .b = 0.541f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Mix Shader",
						  .m_Category = ui::NodeCategory::SHADER,
						  .m_Description = "Blend two shaders",
						  .m_Outputs = { ShaderSocket("Shader") },
						  .m_Inputs = { FloatSocket("Fac", 0.5f),
						  	ShaderSocket("Shader"),
						  	ShaderSocket("Shader") },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.18f,
							  .g = 0.541f,
							  .b = 0.243f,
							  .a = 1.0f,
						  } });
	}

	static void AddUtilityNodeTypes(std::vector<editor::NodeType>& kinds)
	{
		kinds.push_back({ .m_Name = "Math",
						  .m_Category = ui::NodeCategory::UTILITY,
						  .m_Description = "Operate on numbers",
						  .m_Outputs = { FloatSocket("Value") },
						  .m_Inputs = { FloatSocket("A", 0.5f), FloatSocket("B", 0.5f) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.373f,
							  .g = 0.478f,
							  .b = 0.165f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Map Range",
						  .m_Category = ui::NodeCategory::UTILITY,
						  .m_Description = "Remap a value between ranges",
						  .m_Outputs = { FloatSocket("Result") },
						  .m_Inputs =
						  { FloatSocket("Value", 1.0f),
										FloatSocket("From Min", 0.0f),
										FloatSocket("From Max", 1.0f),
										FloatSocket("To Min", 0.0f) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.373f,
							  .g = 0.478f,
							  .b = 0.165f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Integer",
						  .m_Category = ui::NodeCategory::UTILITY,
						  .m_Description = "A constant integer",
						  .m_Outputs = { IntSocket("Integer") },
						  .m_Inputs = { IntSocket("Integer", 3) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.349f,
							  .g = 0.549f,
							  .b = 0.361f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Boolean Math",
						  .m_Category = ui::NodeCategory::UTILITY,
						  .m_Description = "Operate on booleans",
						  .m_Outputs = { BoolSocket("Boolean") },
						  .m_Inputs = { BoolSocket("A", true), BoolSocket("B", false) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.373f,
							  .g = 0.478f,
							  .b = 0.165f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Threshold",
						  .m_Category = ui::NodeCategory::UTILITY,
						  .m_Description = "Turn a value into a mask",
						  .m_Outputs = { MaskSocket("Mask") },
						  .m_Inputs = { FloatSocket("Value", 0.5f, true),
						  	FloatSocket("Threshold", 0.5f) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.373f,
							  .g = 0.478f,
							  .b = 0.165f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Sampler",
						  .m_Category = ui::NodeCategory::UTILITY,
						  .m_Description = "A texture sampler resource",
						  .m_Outputs = { TextureSocket("Sampler") },
						  .m_Inputs = { StringSocket("Name") },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.373f,
							  .g = 0.478f,
							  .b = 0.165f,
							  .a = 1.0f,
						  } });
	}

	static void AddOutputNodeTypes(std::vector<editor::NodeType>& kinds)
	{
		const u32 previewFlag = ui::NODE_SHOW_PREVIEW;
		kinds.push_back({ .m_Name = "Material Output",
						  .m_Category = ui::NodeCategory::OUTPUT,
						  .m_Description = "The material result",
						  .m_Outputs = {},
						  .m_Inputs =
						  { ShaderSocket("Surface"),
										ShaderSocket("Volume"),
										VectorSocket("Displacement", 0, true, false) },
						  .m_Flags = 0,
						  .m_PreviewColor =
						  {
							  .r = 0.541f,
							  .g = 0.184f,
							  .b = 0.271f,
							  .a = 1.0f,
						  } });

		kinds.push_back({ .m_Name = "Preview",
						  .m_Category = ui::NodeCategory::OUTPUT,
						  .m_Description = "Show a value in the preview",
						  .m_Outputs = {},
						  .m_Inputs =
						  { ColorSocket
						  (
							  "Color",
							  {
								  .r = 0.502f,
								  .g = 0.502f,
								  .b = 0.502f,
								  .a = 1.0f,
							  },
							  true
						  ) },
						  .m_Flags = previewFlag,
						  .m_PreviewColor =
						  {
							  .r = 0.541f,
							  .g = 0.184f,
							  .b = 0.271f,
							  .a = 1.0f,
						  } });
	}

	std::vector<editor::NodeType> BuildMockNodeTypes()
	{
		std::vector<editor::NodeType> kinds;
		AddInputNodeTypes(kinds);
		AddTextureNodeTypesA(kinds);
		AddTextureNodeTypesB(kinds);
		AddColorNodeTypes(kinds);
		AddVectorNodeTypes(kinds);
		AddShaderNodeTypesA(kinds);
		AddShaderNodeTypesB(kinds);
		AddUtilityNodeTypes(kinds);
		AddOutputNodeTypes(kinds);

		return kinds;
	}

	char ToLower(char c)
	{
		return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	}
}  // namespace

namespace editor
{
	bool ContainsIgnoreCase(const char* haystack, const char* needle)
	{
		const std::size_t needleLength = std::strlen(needle);

		if (needleLength == 0)
		{
			return true;
		}

		for (const char* start = haystack; *start; ++start)
		{
			std::size_t i = 0;

			while (i < needleLength && start[i] && ToLower(start[i]) == ToLower(needle[i]))
			{
				++i;
			}

			if (i == needleLength)
			{
				return true;
			}
		}

		return false;
	}

	const std::vector<NodeType>& MockNodeTypes()
	{
		static const std::vector<NodeType> kinds = BuildMockNodeTypes();

		return kinds;
	}

	ui::SocketRow MakeSocketRow(const SocketDeclaration& declaration)
	{
		return
		{
			.m_Name = declaration.m_Name,
			.m_Type = declaration.m_Type,
			.m_Shape = declaration.m_Shape,
			.m_HasValue = declaration.m_HasValue,
			.m_Value = declaration.m_Value,
			.m_Color = declaration.m_Color,
			.m_Vector = declaration.m_Vector,
			.m_ComponentCount = declaration.m_ComponentCount,
		};
	}

	u32 FindNodeType(const char* name)
	{
		const std::vector<NodeType>& kinds = MockNodeTypes();

		for (u32 i = 0; i < kinds.size(); ++i)
		{
			if (std::strcmp(kinds[i].m_Name, name) == 0)
			{
				return i;
			}
		}

		return ui::INVALID_INDEX;
	}

	bool TypeAcceptsLink(const NodeType& kind, u32 typeId, bool fromOutput, const ui::GraphView& view)
	{
		const std::vector<SocketDeclaration>& candidateSockets = fromOutput ? kind.m_Inputs : kind.m_Outputs;

		for (const SocketDeclaration& declaration : candidateSockets)
		{
			const u32 declarationTypeId =
				declaration.m_TypeId != 0xff
				? declaration.m_TypeId
				: static_cast<u32>(declaration.m_Type);

			if (fromOutput ? ui::AreTypeIdsCompatible(view, typeId, declarationTypeId)
						   : ui::AreTypeIdsCompatible(view, declarationTypeId, typeId))
			{
				return true;
			}
		}

		return false;
	}

	bool AreMockSocketTypesCompatible(ui::SocketType from, ui::SocketType to)
	{
		const auto isNumeric = [](ui::SocketType type)
		{
			return type == ui::SocketType::FLOAT || type == ui::SocketType::INT || type == ui::SocketType::BOOL ||
				type == ui::SocketType::MASK;
		};

		const auto isVectorLike = [](ui::SocketType type)
		{
			return type == ui::SocketType::VECTOR || type == ui::SocketType::COLOR;
		};

		if (from == ui::SocketType::UNKNOWN || to == ui::SocketType::UNKNOWN)
		{
			return false;
		}

		if (from == to || (isNumeric(from) && isNumeric(to)) || (isVectorLike(from) && isVectorLike(to)))
		{
			return true;
		}

    // A scalar broadcasts to a vector or colour; a texture sampler yields a colour.
		return (isNumeric(from) && isVectorLike(to)) || (from == ui::SocketType::TEXTURE && isVectorLike(to));
	}

	std::span<const u8> MockSocketCompatibilityTable()
	{
		static const std::vector<u8> table = []
		{
			std::vector<u8> built(static_cast<size_t>(MOCK_SOCKET_TYPE_COUNT) * MOCK_SOCKET_TYPE_COUNT, 0);

			for (u32 from = 0; from < MOCK_SOCKET_TYPE_COUNT; ++from)
			{
				for (u32 to = 0; to < MOCK_SOCKET_TYPE_COUNT; ++to)
				{
					const bool isCompatible =
						AreMockSocketTypesCompatible(static_cast<ui::SocketType>(from), static_cast<ui::SocketType>(to));

					built[static_cast<size_t>(from) * MOCK_SOCKET_TYPE_COUNT + to] = isCompatible ? 1 : 0;
				}
			}

			return built;
		}();

		return table;
	}

	bool TypeMatches(const NodeType& kind, const char* query)
	{
		const bool matchesName = ContainsIgnoreCase(kind.m_Name, query);

		if (matchesName)
		{
			return true;
		}

		const bool matchesCategory = ContainsIgnoreCase(ui::NodeCategoryName(kind.m_Category), query);

		if (matchesCategory)
		{
			return true;
		}

		const bool matchesDescription = ContainsIgnoreCase(kind.m_Description, query);

		return matchesDescription;
	}
}  // namespace editor
