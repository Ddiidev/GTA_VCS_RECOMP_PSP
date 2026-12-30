ByteAddressBuffer rawModelVertices : register(t2);

struct ModelLight {
    float4 positionOrDirection, attenuation, spot, ambient, diffuse, specular;
};

// Match GeGpuModelState and the Vulkan std140 uniform block.
struct RawModelState {
    uint4 format, offsets, control, textureControl;
    float4 world[3], textureMatrix[3], bones[24];
    float4 base, ambient, diffuse, specular, emissive, globalAmbient, shadeS, shadeT;
    ModelLight lights[4];
};
ConstantBuffer<RawModelState> m : register(b4);

uint wordAt(uint p) { return rawModelVertices.Load(p & ~3u); }

#define vec2 float2
#define vec3 float3
#define vec4 float4
#define uvec4 uint4
#define uintBitsToFloat asfloat
#include "ge_model_decode.inc"
#undef uintBitsToFloat
#undef uvec4
#undef vec4
#undef vec3
#undef vec2
