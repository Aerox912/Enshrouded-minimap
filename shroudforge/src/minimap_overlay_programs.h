#pragma once

#include "map_overlay_api.h"

#include <cstdint>

namespace MinimapOverlayPrograms
{
    constexpr std::uint64_t TerrainProgramId = UINT64_C(0x4d4d000000000001);
    constexpr std::uint64_t EffectProgramId = UINT64_C(0x4d4d000000000002);
    constexpr char TerrainShaderPath[] = "shroudforge/minimap_terrain.frag.spv";
    constexpr char EffectShaderPath[] = "shroudforge/minimap_effects.frag.spv";

    struct alignas(16) Float4
    {
        float x, y, z, w;
    };

    // Keep these vec4 groups in lockstep with the mod-owned GLSL push blocks.
    // drawRect is the clipped, in-frame command rectangle in target pixels.
    struct alignas(16) TerrainConstants
    {
        Float4 drawRect;
        Float4 centerRadiusStep;
        Float4 worldHeading;
        Float4 style;
        Float4 fogWorldGrid;
        Float4 targetEncoding;
    };

    struct alignas(16) EffectConstants
    {
        Float4 drawRect;
        Float4 sourceRect;
        Float4 clip;
        Float4 shape;
        Float4 color;
        Float4 targetEncoding;
    };

    static_assert(sizeof(Float4) == 16, "GLSL vec4 must remain tightly packed.");
    static_assert(sizeof(TerrainConstants) == 96, "Terrain constants must match six GLSL vec4 values.");
    static_assert(sizeof(EffectConstants) == 96, "Effect constants must match six GLSL vec4 values.");
    static_assert(sizeof(TerrainConstants) <= SF_OVERLAY_MAX_PROGRAM_CONSTANT_BYTES,
        "Terrain push constants must remain within the overlay V3 limit.");
    static_assert(sizeof(EffectConstants) <= SF_OVERLAY_MAX_PROGRAM_CONSTANT_BYTES,
        "Effect push constants must remain within the overlay V3 limit.");
}
