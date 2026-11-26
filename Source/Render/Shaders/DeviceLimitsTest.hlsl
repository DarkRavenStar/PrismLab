// Source/Render/Shaders/DeviceLimitsTest.hlsl
// A kernel of the device limits GPU test (Tests/DeviceLimitsGpuTest.cpp), no part of the renderer: it copies its constants
// into a buffer, so the test can read back what a dispatch recorded before a growth of the frame-data ring really read.
// Resource slots follow SDL GPU's compute convention: read-write storage u0 space1, uniforms b0 space2.
//
// shader: CSCopyConstants cs

struct CopiedConstants
{
    uint4 values;
};

[[vk::binding(0, 1)]] RWStructuredBuffer<uint4> g_Destination : register(u0, space1);
[[vk::binding(0, 2)]] ConstantBuffer<CopiedConstants> g_Constants : register(b0, space2);

[numthreads(1, 1, 1)]
void CSCopyConstants(uint3 id : SV_DispatchThreadID)
{
    g_Destination[0] = g_Constants.values;
}
