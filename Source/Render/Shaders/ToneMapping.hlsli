// Source/Render/Shaders/ToneMapping.hlsli
// Linear light to display values, shared by the model viewer's composite (Post.hlsl) and by the forward renderer's image
// based lighting (ForwardEnvironment.hlsl), so both give a surface the same colour.

#pragma once

// Narkowicz's fit of the ACES filmic curve.
float3 ToneMap(float3 color)
{
	return saturate((color * (2.51 * color + 0.03)) / (color * (2.43 * color + 0.59) + 0.14));
}

// The sRGB transfer function (IEC 61966-2-1): linear segment near black, 2.4 power above.
float3 EncodeSrgb(float3 linearColor)
{
	const float3 curve = 1.055 * pow(max(linearColor, 0.0031308), 1.0 / 2.4) - 0.055;

	return lerp(curve, linearColor * 12.92, step(linearColor, 0.0031308));
}
