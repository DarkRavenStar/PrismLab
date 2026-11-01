// source/render/shaders/particles.hlsl
// GPU particles: the simulation, the list of live particles and the indirect draw arguments are all written by compute kernels;
// the CPU only says how much time passed. Three kernels run in order, then one indirect indexed draw of camera-facing quads:
//   CSReset     zero the live counter
//   CSSimulate  one thread per particle: move a live particle (or respawn a dead one with some probability), and append every
//               live particle to the list of live ones (atomic counter)
//   CSArgs      one thread: turn the counter into the instance count of the indirect draw command
//   VSParticle / PSParticle   draw the live list as quads (opaque cut-out discs: the device wrapper has no blending yet)
// Resource slots follow SDL GPU: compute read-write storage u0.. space1, compute uniforms b0 space2; vertex read-only storage
// t0.. space0, vertex uniforms b0 space1.
//
// shader: CSReset cs
// shader: CSSimulate cs
// shader: CSArgs cs
// shader: VSParticle vs
// shader: PSParticle ps

struct Particle
{
    float3 position;
    float age;
    float3 velocity;
    float life;  // 0 = dead; otherwise the lifetime in seconds
};

struct DrawArgs  // SDL_GPUIndexedIndirectDrawCommand
{
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

struct SimulationParams
{
    float4 emitter;  // xyz centre, w spawn radius
    float4 gravityDelta;  // xyz gravity, w seconds since the last step
    float4 spawn;  // x mean lifetime, y speed, z respawn probability per step, w floor height (particles die below it)
    uint count;
    uint tick;
    uint2 pad;
};

[[vk::binding(0, 1)]] RWStructuredBuffer<Particle> g_Particles : register(u0, space1);
[[vk::binding(1, 1)]] RWStructuredBuffer<uint> g_Alive : register(u1, space1);
[[vk::binding(2, 1)]] RWStructuredBuffer<uint> g_Counter : register(u2, space1);
[[vk::binding(3, 1)]] RWStructuredBuffer<DrawArgs> g_Args : register(u3, space1);
[[vk::binding(0, 2)]] ConstantBuffer<SimulationParams> g_Params : register(b0, space2);

// A cheap integer hash to uniform floats in [0, 1): deterministic from (particle, step, salt), so a run is reproducible.
uint Hash(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

float Random(uint particle, uint tick, uint salt)
{
    return float(Hash(particle * 747796405u + tick * 2891336453u + salt * 277803737u) & 0xffffffu) / 16777216.0;
}

[numthreads(1, 1, 1)]
void CSReset(uint3 id : SV_DispatchThreadID)
{
    g_Counter[0] = 0;
}

[numthreads(64, 1, 1)]
void CSSimulate(uint3 id : SV_DispatchThreadID)
{
    const uint index = id.x;
    if (index >= g_Params.count)
    {
        return;
    }
    Particle p = g_Particles[index];
    if (g_Params.tick == 0)
    {
        p.life = 0.0;  // the first step: the buffer holds undefined bytes, every particle starts dead
        p.age = 0.0;
    }
    const float dt = g_Params.gravityDelta.w;
    if (p.life > 0.0)
    {
        p.age += dt;
        p.velocity += g_Params.gravityDelta.xyz * dt;
        p.position += p.velocity * dt;
        if (p.age >= p.life || p.position.y < g_Params.spawn.w)
        {
            p.life = 0.0;
        }
    }
    else if (Random(index, g_Params.tick, 0) < g_Params.spawn.z)
    {
        // Respawn on a disc around the emitter, thrown upwards in a cone.
        const float angle = 6.2831853 * Random(index, g_Params.tick, 1);
        const float radius = g_Params.emitter.w * sqrt(Random(index, g_Params.tick, 2));
        const float spread = 6.2831853 * Random(index, g_Params.tick, 3);
        const float tilt = 0.45 * Random(index, g_Params.tick, 4);
        p.position = g_Params.emitter.xyz + float3(cos(angle) * radius, 0.0, sin(angle) * radius);
        p.velocity = g_Params.spawn.y * (0.6 + 0.8 * Random(index, g_Params.tick, 5)) * float3(sin(tilt) * cos(spread), cos(tilt), sin(tilt) * sin(spread));
        p.age = 0.0;
        p.life = g_Params.spawn.x * (0.5 + Random(index, g_Params.tick, 6));
    }
    g_Particles[index] = p;
    if (p.life > 0.0)
    {
        uint slot;
        InterlockedAdd(g_Counter[0], 1, slot);
        g_Alive[slot] = index;
    }
}

[numthreads(1, 1, 1)]
void CSArgs(uint3 id : SV_DispatchThreadID)
{
    DrawArgs args;
    args.indexCount = 6;
    args.instanceCount = g_Counter[0];
    args.firstIndex = 0;
    args.vertexOffset = 0;
    args.firstInstance = 0;
    g_Args[0] = args;
}

struct DrawConstants
{
    row_major float4x4 viewProj;
    float4 cameraRight;  // xyz, w = quad half size in world units
    float4 cameraUp;
};

[[vk::binding(0, 0)]] StructuredBuffer<Particle> g_DrawParticles : register(t0, space0);
[[vk::binding(1, 0)]] StructuredBuffer<uint> g_DrawAlive : register(t1, space0);
[[vk::binding(0, 1)]] ConstantBuffer<DrawConstants> g_Draw : register(b0, space1);

struct ParticleVaryings
{
    float4 clip : SV_Position;
    float2 corner : TEXCOORD0;
    float3 color : TEXCOORD1;
};

// The quad index buffer holds 0 1 2 2 1 3: the vertex index is the corner number.
ParticleVaryings VSParticle(uint corner : SV_VertexID, uint instance : SV_InstanceID)
{
    const Particle p = g_DrawParticles[g_DrawAlive[instance]];
    const float2 offset = float2((corner & 1) ? 1.0 : -1.0, (corner & 2) ? 1.0 : -1.0);
    const float3 world = p.position + (g_Draw.cameraRight.xyz * offset.x + g_Draw.cameraUp.xyz * offset.y) * g_Draw.cameraRight.w;
    const float t = saturate(p.age / max(p.life, 1e-4));
    // White-hot to orange to dark red over the lifetime.
    const float3 color = lerp(lerp(float3(1.0, 0.95, 0.7), float3(1.0, 0.45, 0.1), saturate(t * 2.0)), float3(0.35, 0.05, 0.02), saturate(t * 2.0 - 1.0));
    ParticleVaryings output;
    output.clip = mul(g_Draw.viewProj, float4(world, 1.0));
    output.corner = offset;
    output.color = color;
    return output;
}

float4 PSParticle(ParticleVaryings input) : SV_Target0
{
    if (dot(input.corner, input.corner) > 1.0)
    {
        discard;
    }
    return float4(pow(input.color, 1.0 / 2.2), 1.0);
}
