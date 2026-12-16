// Source/Render/Shaders/MSDFTextShading.hlsli
// The MSDF fragment code shared by every MSDF text shader. Include it AFTER the file declares g_Text (TextConstants), g_Atlas and
// g_AtlasSampler: the includer chooses the resource slots of its API (SDL GPU, renderer pipeline, Dear ImGui Vulkan backend).

float Median(float3 v)
{
	return max(min(v.r, v.g), min(max(v.r, v.g), v.b));
}

// 0 outside, 1 inside, a ramp of total width 2 * halfWidth (field units) centred on the edge.
float EdgeCoverage(float signedDistance, float halfWidth)
{
	return saturate(signedDistance / (2.0 * halfWidth) + 0.5);
}

float4 ShadeText(float2 uv, float4 color)
{
	// Screen pixels the field range spans: never below 1, or the edge would be wider than a pixel (msdfgen README).
	const float2 unitRange = g_Text.field.x / g_Text.field.yz;
	const float2 screenTexSize = 1.0 / fwidth(uv);
	const float screenPxRange = max(0.5 * dot(unitRange, screenTexSize), 1.0);
	const float antiAliasHalfWidth = 0.5 / screenPxRange;

	const float distance = Median(g_Atlas.Sample(g_AtlasSampler, uv).rgb) - 0.5 + g_Text.style.x;
	// Fill over outline over shadow, premultiplied, back to straight alpha at the end.
	const float fillAlpha = EdgeCoverage(distance, antiAliasHalfWidth) * color.a;
	float3 premultiplied = color.rgb * fillAlpha;
	float alpha = fillAlpha;
	const float outlineAlpha = EdgeCoverage(distance + g_Text.style.y, antiAliasHalfWidth) * g_Text.outlineColor.a;
	premultiplied += g_Text.outlineColor.rgb * outlineAlpha * (1.0 - alpha);
	alpha += outlineAlpha * (1.0 - alpha);

	if (g_Text.shadowColor.a > 0.0)
	{
		const float shadowDistance = Median(g_Atlas.Sample(g_AtlasSampler, uv - g_Text.shadow.xy).rgb) - 0.5 +
			g_Text.style.x;
		const float shadowHalfWidth = max(g_Text.style.z, max(antiAliasHalfWidth, 1.0e-6));
		const float shadowAlpha = EdgeCoverage(shadowDistance + g_Text.style.y, shadowHalfWidth) * g_Text.shadowColor.a;
		premultiplied += g_Text.shadowColor.rgb * shadowAlpha * (1.0 - alpha);
		alpha += shadowAlpha * (1.0 - alpha);
	}

	const float inverseAlpha = alpha > 1.0e-6 ? 1.0 / alpha : 0.0;

	return float4(premultiplied * inverseAlpha, alpha);
}
