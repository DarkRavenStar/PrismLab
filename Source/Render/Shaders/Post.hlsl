// Source/Render/Shaders/Post.hlsl
// Post-processing of the model viewer (ModelViewer.cpp): the forward passes write linear HDR light into an RGBA16F target, this file turns
// it into the picture. Bloom is a bright-pass, a chain of 13-tap downsamples and a chain of tent-filtered upsamples that add each
// finer level back; the composite adds the result to the scene, applies exposure and the filmic curve, and encodes sRGB into the
// RGBA8 target the editor shows and the screenshots read.
// Resource slots follow the SDL GPU convention (see Pbr.hlsl): fragment samplers t/s space2, fragment uniforms b space3.
//
// shader: VSPost vs
// shader: PSBloomBright ps
// shader: PSBloomDown ps
// shader: PSBloomUp ps
// shader: PSComposite ps
// shader: PSSceneDown ps
// shader: PSSceneAtlas ps

// Mirror of ViewerPostConstants in ModelViewer.cpp; every pass reads the fields it needs.
struct PostConstants
{
    float4 exposureBloom;  // x exposure, y bloom intensity, z scatter (share of the coarser level added back), w unused
    float4 threshold;  // x bright-pass threshold (exposed linear light), y knee width
    float4 texel;  // xy 1 / size of the texture the pass reads first
};

[[vk::binding(0, 3)]] ConstantBuffer<PostConstants> g_Post : register(b0, space3);

[[vk::combinedImageSampler]] Texture2D g_First : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState g_FirstSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D g_Second : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState g_SecondSampler : register(s1, space2);

// Light above this is cut before it enters the bloom chain: one texel of the sun disc (radiance in the tens of thousands after
// exposure) would otherwise flash a whole mip level white.
static const float BLOOM_INPUT_LIMIT = 64.0;

// Light above this is not cut in the copies of the scene; it only keeps half floats finite.
static const float SCENE_INPUT_LIMIT = 60000.0;

struct PostOutput
{
    float4 clip : SV_Position;
    float2 uv : TEXCOORD0;
};

// One triangle over the whole target from the vertex index alone; uv (0, 0) is the top left.
PostOutput VSPost(uint vertexIndex : SV_VertexID)
{
    const float2 corner = float2((vertexIndex << 1) & 2, vertexIndex & 2);
    PostOutput output;
    output.clip = float4(corner * 2.0 - 1.0, 0.0, 1.0);
    output.uv = float2(corner.x, 1.0 - corner.y);
    return output;
}

// The 13-tap downsample of the "next generation post processing" talk (Jimenez, 2014): four overlapping 2x2 box groups and the
// centre, weighted 0.125 each for the corners groups and 0.5 in all for the middle, so no texel of the finer level is skipped.
float3 Downsample13(Texture2D source, SamplerState sourceSampler, float2 uv, float2 texel, float limit)
{
    const float3 a = min(source.Sample(sourceSampler, uv + texel * float2(-2.0, -2.0)).rgb, limit);
    const float3 b = min(source.Sample(sourceSampler, uv + texel * float2(0.0, -2.0)).rgb, limit);
    const float3 c = min(source.Sample(sourceSampler, uv + texel * float2(2.0, -2.0)).rgb, limit);
    const float3 d = min(source.Sample(sourceSampler, uv + texel * float2(-2.0, 0.0)).rgb, limit);
    const float3 e = min(source.Sample(sourceSampler, uv).rgb, limit);
    const float3 f = min(source.Sample(sourceSampler, uv + texel * float2(2.0, 0.0)).rgb, limit);
    const float3 g = min(source.Sample(sourceSampler, uv + texel * float2(-2.0, 2.0)).rgb, limit);
    const float3 h = min(source.Sample(sourceSampler, uv + texel * float2(0.0, 2.0)).rgb, limit);
    const float3 i = min(source.Sample(sourceSampler, uv + texel * float2(2.0, 2.0)).rgb, limit);
    const float3 j = min(source.Sample(sourceSampler, uv + texel * float2(-1.0, -1.0)).rgb, limit);
    const float3 k = min(source.Sample(sourceSampler, uv + texel * float2(1.0, -1.0)).rgb, limit);
    const float3 l = min(source.Sample(sourceSampler, uv + texel * float2(-1.0, 1.0)).rgb, limit);
    const float3 m = min(source.Sample(sourceSampler, uv + texel * float2(1.0, 1.0)).rgb, limit);
    return e * 0.125 + (a + c + g + i) * 0.03125 + (b + d + f + h) * 0.0625 + (j + k + l + m) * 0.125;
}

// Soft-knee threshold on the brightest channel: nothing below threshold - knee, a quadratic ramp across the knee, linear above.
float3 BrightPass(float3 color, float threshold, float knee)
{
    const float brightness = max(color.r, max(color.g, color.b));
    float soft = clamp(brightness - threshold + knee, 0.0, 2.0 * knee);
    soft = soft * soft / (4.0 * knee + 1e-4);
    const float contribution = max(soft, brightness - threshold) / max(brightness, 1e-4);
    return color * contribution;
}

// Scene (full size) to the first bloom level (half size): exposure, then the threshold.
float4 PSBloomBright(PostOutput input) : SV_Target0
{
    const float3 exposed = Downsample13(g_First, g_FirstSampler, input.uv, g_Post.texel.xy, BLOOM_INPUT_LIMIT) * g_Post.exposureBloom.x;
    return float4(BrightPass(exposed, g_Post.threshold.x, g_Post.threshold.y), 1.0);
}

float4 PSBloomDown(PostOutput input) : SV_Target0
{
    return float4(Downsample13(g_First, g_FirstSampler, input.uv, g_Post.texel.xy, BLOOM_INPUT_LIMIT), 1.0);
}

// One level of the blurred copies of the opaque scene that glass refracts: the same 13-tap downsample, without the bloom limit
// (a refracted sun is as bright as the sun).
float4 PSSceneDown(PostOutput input) : SV_Target0
{
    return float4(Downsample13(g_First, g_FirstSampler, input.uv, g_Post.texel.xy, SCENE_INPUT_LIMIT), 1.0);
}

// The coarser level (first texture, half the size of the target) through a 3x3 tent, scaled by the scatter, plus this level's own
// downsampled light (second texture, the target's size).
float4 PSBloomUp(PostOutput input) : SV_Target0
{
    const float2 texel = g_Post.texel.xy;
    float3 coarse = g_First.Sample(g_FirstSampler, input.uv + texel * float2(-1.0, -1.0)).rgb;
    coarse += g_First.Sample(g_FirstSampler, input.uv + texel * float2(0.0, -1.0)).rgb * 2.0;
    coarse += g_First.Sample(g_FirstSampler, input.uv + texel * float2(1.0, -1.0)).rgb;
    coarse += g_First.Sample(g_FirstSampler, input.uv + texel * float2(-1.0, 0.0)).rgb * 2.0;
    coarse += g_First.Sample(g_FirstSampler, input.uv).rgb * 4.0;
    coarse += g_First.Sample(g_FirstSampler, input.uv + texel * float2(1.0, 0.0)).rgb * 2.0;
    coarse += g_First.Sample(g_FirstSampler, input.uv + texel * float2(-1.0, 1.0)).rgb;
    coarse += g_First.Sample(g_FirstSampler, input.uv + texel * float2(0.0, 1.0)).rgb * 2.0;
    coarse += g_First.Sample(g_FirstSampler, input.uv + texel * float2(1.0, 1.0)).rgb;
    coarse *= 1.0 / 16.0;
    return float4(g_Second.Sample(g_SecondSampler, input.uv).rgb + coarse * g_Post.exposureBloom.z, 1.0);
}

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

// Scene (first texture) plus bloom (second texture, half size), exposure, tone curve and sRGB: the picture.
float4 PSComposite(PostOutput input) : SV_Target0
{
    float3 color = g_First.Sample(g_FirstSampler, input.uv).rgb * g_Post.exposureBloom.x;
    if (g_Post.exposureBloom.y > 0.0)
    {
        color += g_Second.Sample(g_SecondSampler, input.uv).rgb * g_Post.exposureBloom.y;
    }
    return float4(EncodeSrgb(ToneMap(color)), 1.0);
}

// The atlas of the opaque scene (SceneColorAtlas.h): level 0 at the left, levels 1 and up stacked in a column to its right, each
// half the size of the level before. Every level but the first has a texture of its own (t1..t6, the blur chain); this pass
// copies each into its rectangle, so the transmission pass reads all of them through one texture. The first texture is the scene.
// threshold.x = scene width, threshold.y = scene height, threshold.z = level count.
[[vk::combinedImageSampler]] Texture2D g_Level1 : register(t2, space2);
[[vk::combinedImageSampler]] SamplerState g_Level1Sampler : register(s2, space2);
[[vk::combinedImageSampler]] Texture2D g_Level2 : register(t3, space2);
[[vk::combinedImageSampler]] SamplerState g_Level2Sampler : register(s3, space2);
[[vk::combinedImageSampler]] Texture2D g_Level3 : register(t4, space2);
[[vk::combinedImageSampler]] SamplerState g_Level3Sampler : register(s4, space2);
[[vk::combinedImageSampler]] Texture2D g_Level4 : register(t5, space2);
[[vk::combinedImageSampler]] SamplerState g_Level4Sampler : register(s5, space2);
[[vk::combinedImageSampler]] Texture2D g_Level5 : register(t6, space2);
[[vk::combinedImageSampler]] SamplerState g_Level5Sampler : register(s6, space2);
[[vk::combinedImageSampler]] Texture2D g_Level6 : register(t7, space2);
[[vk::combinedImageSampler]] SamplerState g_Level6Sampler : register(s7, space2);

float4 PSSceneAtlas(PostOutput input) : SV_Target0
{
    const float2 picture = g_Post.threshold.xy;
    const float levelCount = g_Post.threshold.z;
    const float2 pixel = input.clip.xy; // texel centres: x.5
    if (pixel.x < picture.x)
    {
        return float4(g_First.SampleLevel(g_FirstSampler, pixel / picture, 0).rgb, 1.0);
    }
    float2 origin = float2(picture.x, 0.0);
    for (uint level = 1; level < (uint)levelCount; ++level)
    {
        const float2 size = max(float2(1.0, 1.0), floor(picture / (float)(1u << level)));
        const float2 local = pixel - origin;
        if (all(local >= 0.0) && all(local < size))
        {
            const float2 uv = local / size;
            float3 color;
            switch (level)
            {
            case 1:
                color = g_Level1.SampleLevel(g_Level1Sampler, uv, 0).rgb;
                break;
            case 2:
                color = g_Level2.SampleLevel(g_Level2Sampler, uv, 0).rgb;
                break;
            case 3:
                color = g_Level3.SampleLevel(g_Level3Sampler, uv, 0).rgb;
                break;
            case 4:
                color = g_Level4.SampleLevel(g_Level4Sampler, uv, 0).rgb;
                break;
            case 5:
                color = g_Level5.SampleLevel(g_Level5Sampler, uv, 0).rgb;
                break;
            default:
                color = g_Level6.SampleLevel(g_Level6Sampler, uv, 0).rgb;
                break;
            }
            return float4(color, 1.0);
        }
        origin.y += size.y;
    }
    return float4(0.0, 0.0, 0.0, 1.0);
}
