// Source/Render/Shaders/ForwardInterface.hlsli
// What the fixed forward vertex shaders (Forward.hlsl VSMain with the 64-byte InstanceGpu, ForwardPacked.hlsl VSMainPacked with
// the 32-byte InstancePackedGpu) share with the pixel shader PSMain: the frame constants, the vertex input and the
// interpolants. Both vertex shaders pair with the same PSMain.
#pragma once

struct FrameConstants
{
    row_major float4x4 viewProjection;
    float4 cameraPosition;
    float4 lightDirection;  // direction the light travels
    float4 lightColor;
    float4 ambientColor;
};

struct VertexInput
{
    float3 position : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float2 uv : TEXCOORD2;
    uint instanceRow : TEXCOORD3;
};

struct VertexOutput
{
    float4 clip : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    nointerpolation uint material : TEXCOORD2;
};
