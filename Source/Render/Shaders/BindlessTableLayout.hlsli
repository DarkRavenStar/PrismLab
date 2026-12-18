// Source/Render/Shaders/BindlessTableLayout.hlsli
// The byte offsets at which ForwardBindless.hlsl and ForwardEnvironmentBindless.hlsl read the tables, which they see as raw bytes.
// Renderer.cpp includes this file too and checks every offset against the C++ struct it belongs to, so a field that moves fails the build instead of
// drawing wrong data. Preprocessor definitions only: both languages read it.

#pragma once

// InstanceGPU (RenderTables.h)
#define BINDLESS_INSTANCE_BYTES 64
#define BINDLESS_INSTANCE_ROW0_OFFSET 0
#define BINDLESS_INSTANCE_ROW1_OFFSET 16
#define BINDLESS_INSTANCE_ROW2_OFFSET 32
#define BINDLESS_INSTANCE_MATERIAL_OFFSET 48

// MaterialGPU (RenderTables.h)
#define BINDLESS_MATERIAL_BYTES 80
#define BINDLESS_MATERIAL_BASE_COLOR_METALLIC_OFFSET 0
#define BINDLESS_MATERIAL_ROUGHNESS_OFFSET 16
#define BINDLESS_MATERIAL_EMISSIVE_NORMAL_SCALE_OFFSET 32
#define BINDLESS_MATERIAL_TEXTURE_INDICES_OFFSET 48
#define BINDLESS_MATERIAL_EMISSIVE_TEXTURE_OFFSET 64

// FrameConstants (Renderer.cpp): a row-major view-projection, then four float4 values
#define BINDLESS_FRAME_BYTES 128
#define BINDLESS_FRAME_VIEW_PROJECTION_OFFSET 0
#define BINDLESS_MATRIX_ROW_BYTES 16
#define BINDLESS_FRAME_CAMERA_POSITION_OFFSET 64
#define BINDLESS_FRAME_LIGHT_DIRECTION_OFFSET 80
#define BINDLESS_FRAME_LIGHT_COLOR_OFFSET 96
#define BINDLESS_FRAME_AMBIENT_COLOR_OFFSET 112

// BindlessEnvironmentConstants (Renderer.h), stored in the frame buffer right after the FrameConstants: nine spherical-harmonic
// irradiance coefficients (rgb in xyz), then x exposure, y highest specular mip, z environment yaw (offsets from the start of the frame buffer)
#define BINDLESS_ENVIRONMENT_OFFSET 128
#define BINDLESS_ENVIRONMENT_SH_COUNT 9
#define BINDLESS_ENVIRONMENT_PARAMETERS_OFFSET 272
#define BINDLESS_ENVIRONMENT_BYTES 160
