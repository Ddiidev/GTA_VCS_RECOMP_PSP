// PSP records are snapshotted into an SSBO. Word access works without optional
// 8/16-bit storage features, including the unaligned 3-byte s8 normal layouts.
layout(set=2,binding=0,std430) readonly buffer RawVertices { uint words[]; } raw;
struct ModelLight { vec4 positionOrDirection,attenuation,spot,ambient,diffuse,specular; };
layout(set=2,binding=1,std140) uniform Model {
    uvec4 format,offsets,control,textureControl;
    vec4 world[3],textureMatrix[3],bones[24];
    vec4 base,ambient,diffuse,specular,emissive,globalAmbient,shadeS,shadeT;
    ModelLight lights[4];
} m;
uint wordAt(uint p) { return raw.words[p>>2u]; }
#include "ge_model_decode.inc"
