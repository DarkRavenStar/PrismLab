// Source/Render/Shaders/MSDFTextConstants.hlsli
// The text constant buffer shared by every MSDF text shader (MSDFText.hlsl, MSDFTextImGui.hlsl).

// Mirrors ui::TextUniforms (five rows of 16 bytes).
struct TextConstants
{
	// x field range in atlas texels, y atlas width, z atlas height, w em to field units
	float4 field;
	float4 style; // x weight, y outline width, z shadow softness (field units)
	float4 shadow; // xy shadow offset in uv units
	float4 outlineColor;
	float4 shadowColor;
};
