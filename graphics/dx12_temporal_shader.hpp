#pragma once

namespace vcs {

inline constexpr char kDx12TemporalShader[] = R"HLSL(
Texture2D<float> SceneDepth : register(t0);
cbuffer Reprojection : register(b1) {
    column_major float4x4 PreviousFromCurrent;
    float2 Jitter;
    uint ResetHistory;
};

struct SceneInput { float4 position : SV_POSITION; float2 uv : TEXCOORD0; };
struct TemporalOutput { float2 motion : SV_TARGET0; float depth : SV_TARGET1; };

TemporalOutput MotionPS(SceneInput input) {
    TemporalOutput output;
    uint width, height;
    SceneDepth.GetDimensions(width, height);
    output.depth = SceneDepth.Load(int3(int2(input.position.xy), 0));
    output.motion = 0.0;
    if (ResetHistory != 0 || output.depth <= 0.0) return output;

    // The GE's clip Y grows downward, like texture V. Using pixel coordinates
    // relative to SceneDepth lets the active 512x320 world region be evaluated
    // without allocating motion/depth buffers for the unused 512x512 padding.
    float2 uv = (input.position.xy - Jitter) / float2(width, height);
    float4 previous = mul(PreviousFromCurrent, float4(uv * 2.0 - 1.0, output.depth, 1.0));
    if (previous.w <= 0.000001) return output;
    float3 ndc = previous.xyz / previous.w;
    float2 previousUv = ndc.xy * 0.5 + 0.5;
    if (any(previousUv < 0.0) || any(previousUv > 1.0) || ndc.z <= 0.0 || ndc.z > 1.0)
        return output;
    // Vendors consume current-to-previous displacements in pixels.
    float2 motion = (previousUv - uv) * float2(width, height);
    // Matrix inversion, depth quantization and interpolation can produce
    // subpixel noise even when the camera hasn't moved.
    output.motion = max(abs(motion.x), abs(motion.y)) >= (1.0 / 32.0) ? motion : 0.0;
    return output;
}
)HLSL";

inline constexpr char kDx12ResolveSceneShader[] = R"HLSL(
Texture2D<float4> Reconstructed : register(t0);
Texture2D<float4> SceneColor : register(t1);
Texture2D<float> SceneDepth : register(t2);
SamplerState SceneSampler : register(s0);
cbuffer SceneJitter : register(b0) { float2 Jitter; };

struct SceneInput { float4 position : SV_POSITION; float2 uv : TEXCOORD0; };
struct SceneOutput { float4 color : SV_TARGET0; float depth : SV_Depth; };

SceneOutput ResolveScenePS(SceneInput input) {
    SceneOutput output;
    uint width, height;
    SceneDepth.GetDimensions(width, height);
    int2 size = int2(width, height);
    int2 samplePixel = clamp(int2(floor(input.uv * float2(size) + Jitter)), int2(0, 0), size - 1);
    // GE uses the alpha bits for framebuffer effects. Keep the guest alpha
    // and signed depth conventions after reconstructing the RGB scene.
    output.color = float4(Reconstructed.SampleLevel(SceneSampler, input.uv, 0).rgb,
                          SceneColor.Load(int3(samplePixel, 0)).a);
    output.depth = SceneDepth.Load(int3(samplePixel, 0));
    return output;
}
)HLSL";

inline constexpr char kDx12XeFgSceneShader[] = R"HLSL(
Texture2D<float4> SceneColor : register(t0);
Texture2D<float> SceneDepth : register(t1);
Texture2D<float2> SceneMotion : register(t2);
SamplerState SceneSampler : register(s0);
cbuffer SceneCrop : register(b0) {
    float4 SceneViewport;
    float2 MotionScale;
};
struct SceneInput { float4 position : SV_POSITION; float2 uv : TEXCOORD0; };
struct XeFgInput { float2 motion : SV_TARGET0; float depth : SV_TARGET1; };

float2 WorldUv(float2 uv) { return SceneViewport.xy + uv * SceneViewport.zw; }

XeFgInput XeFgInputsPS(SceneInput input) {
    XeFgInput result;
    uint width, height;
    SceneDepth.GetDimensions(width, height);
    const int2 size = int2(width, height);
    const int2 pixel = clamp(int2(floor(WorldUv(input.uv) * float2(size))), int2(0, 0), size - 1);
    result.motion = SceneMotion.Load(int3(pixel, 0)) * MotionScale;
    result.depth = SceneDepth.Load(int3(pixel, 0));
    return result;
}

float4 XeFgColorPS(SceneInput input) : SV_TARGET {
    return SceneColor.SampleLevel(SceneSampler, WorldUv(input.uv), 0.0);
}
)HLSL";

} // namespace vcs
