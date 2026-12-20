// Source/Render/Shaders/ForwardShading.hlsli
// The forward shader's lighting, shared by Forward.hlsl (SDL GPU slots, both backends) and ForwardBindless.hlsl (native Vulkan,
// bindless): one directional light, a small metallic/roughness BRDF (GGX, Smith-Schlick, Schlick Fresnel), a hemisphere
// ambient term, output in display gamma (the target is plain UNORM).

#ifndef PRISMLAB_FORWARD_SHADING_HLSLI
#define PRISMLAB_FORWARD_SHADING_HLSLI

static const float PI = 3.14159265;

float4 ShadeForwardMaterial(
	float3 baseColor,
	float metallic,
	float roughnessIn,
	float3 worldNormal,
	float3 worldPosition,
	float3 cameraPosition,
	float3 lightDirection,
	float3 lightColor,
	float3 ambientColor,
	float occlusion,
	float3 emissive
)
{
	const float roughness = clamp(roughnessIn, 0.04, 1.0);
	const float3 n = normalize(worldNormal);
	const float3 v = normalize(cameraPosition - worldPosition);
	const float3 l = normalize(-lightDirection);
	// a view exactly opposite the light sums to zero: the length is floored so h stays finite (no NaN pixel)
	const float3 viewPlusLight = v + l;
	const float3 h = viewPlusLight * rsqrt(max(dot(viewPlusLight, viewPlusLight), 1e-8));
	const float nl = saturate(dot(n, l));
	const float nv = max(dot(n, v), 1e-4);
	const float nh = saturate(dot(n, h));
	const float vh = saturate(dot(v, h));
	const float a = roughness * roughness;
	const float a2 = a * a;
	const float d = nh * nh * (a2 - 1.0) + 1.0;
	const float distribution = a2 / (PI * d * d);
	const float k = (roughness + 1.0) * (roughness + 1.0) / 8.0;
	const float visibility = (nv / (nv * (1.0 - k) + k)) * (nl / (nl * (1.0 - k) + k));
	const float3 f0 = lerp(float3(0.04, 0.04, 0.04), baseColor, metallic);
	const float3 fresnel = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
	const float3 specular = distribution * visibility * fresnel / max(4.0 * nv * nl, 1e-4);
	const float3 diffuse = (1.0 - fresnel) * (1.0 - metallic) * baseColor / PI;
	const float hemisphere = 0.5 + 0.5 * n.y;
	float3 color = (diffuse + specular) * lightColor * nl;
	color += ambientColor * baseColor * hemisphere * (1.0 - 0.5 * metallic) * occlusion;
	color += emissive;

	return float4(pow(saturate(color), 1.0 / 2.2), 1.0);
}

// The fixed forward path keeps its original factor-only lighting.
float4 ShadeForward(
	float3 baseColor,
	float metallic,
	float roughness,
	float3 worldNormal,
	float3 worldPosition,
	float3 cameraPosition,
	float3 lightDirection,
	float3 lightColor,
	float3 ambientColor
)
{
	return ShadeForwardMaterial
	(
		baseColor,
		metallic,
		roughness,
		worldNormal,
		worldPosition,
		cameraPosition,
		lightDirection,
		lightColor,
		ambientColor,
		1.0,
		float3(0.0, 0.0, 0.0)
	);
}

#endif
