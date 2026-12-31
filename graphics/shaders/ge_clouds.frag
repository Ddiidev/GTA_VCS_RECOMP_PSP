#version 450

layout(set = 0, binding = 0) uniform sampler2D CloudTexture0;
layout(set = 0, binding = 1) uniform sampler2D CloudTexture1;

layout(set = 0, binding = 2, std140) uniform CloudUniforms {
    vec4 ray_right_time;
    vec4 ray_up_seed;
    vec4 ray_forward_opacity;
    vec4 camera_settings;
    vec4 coverage_speed;
    vec4 sun_direction_day;
    vec4 sun_color_atmosphere;
    vec4 cloud_color_mist;
    vec4 fog_color_start;
    vec4 brightness_padding;
    vec4 prev_right_history;
    vec4 prev_up_blend;
    vec4 prev_forward_spatial;
    vec4 texel_subpixel;
    vec4 control;
} u_c;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

#define CloudRayRight u_c.ray_right_time.xyz
#define g_Time u_c.ray_right_time.w
#define CloudRayUp u_c.ray_up_seed.xyz
#define randomSeed u_c.ray_up_seed.w
#define CloudRayForward u_c.ray_forward_opacity.xyz
#define g_Opacity u_c.ray_forward_opacity.w
#define CloudCameraPosition u_c.camera_settings.xyz
#define g_Settings floatBitsToUint(u_c.camera_settings.w)
#define g_CloudCoverage u_c.coverage_speed.xyz
#define g_CloudSpeed u_c.coverage_speed.w
#define vSunLightDir u_c.sun_direction_day.xyz
#define fDayProgression u_c.sun_direction_day.w
#define g_vSunColor u_c.sun_color_atmosphere.xyz
#define g_AtmDense u_c.sun_color_atmosphere.w
#define g_vCloudBaseColor u_c.cloud_color_mist.xyz
#define g_Mist u_c.cloud_color_mist.w
#define g_FogColor u_c.fog_color_start.xyz
#define g_FogDens u_c.fog_color_start.w
#define g_Brightness u_c.brightness_padding.x
#define CloudPadding u_c.brightness_padding.yzw

#define PrevCloudRayRight u_c.prev_right_history.xyz
#define CloudHistoryValid u_c.prev_right_history.w
#define PrevCloudRayUp u_c.prev_up_blend.xyz
#define CloudTemporalBlend u_c.prev_up_blend.w
#define PrevCloudRayForward u_c.prev_forward_spatial.xyz
#define CloudSpatialMix u_c.prev_forward_spatial.w
#define CloudTexelSize u_c.texel_subpixel.xy
#define CloudSubPixel u_c.texel_subpixel.zw
#define CloudFullResolutionMarch u_c.control.x
#define CloudClampExpand u_c.control.y

float saturate(float x) { return clamp(x, 0.0, 1.0); }
vec3 saturate(vec3 x) { return clamp(x, 0.0, 1.0); }
vec4 saturate(vec4 x) { return clamp(x, 0.0, 1.0); }

const float VC_HASH_MUL = 1332.03398875;
const float VC_TEMPORAL_DIV = 2.0;
const float VC_INV_TEMPORAL_DIV = 0.5;
const float VC_RAIL_FLOOR = 4.0;

float hash_val(float n) { return fract(sin(n / 1873.1873 + randomSeed) * VC_HASH_MUL); }
float noise2d(vec3 p) {
    vec3 fr = floor(p), ft = fract(p);
    float n = 1153.0 * fr.x + 2381.0 * fr.y + p.z;
    float nr = n + 1153.0, nd = n + 2381.0, no = nr + 2381.0;
    return mix(mix(hash_val(n), hash_val(nr), ft.x),
               mix(hash_val(nd), hash_val(no), ft.x), ft.y);
}
float noise3d(vec3 p) {
    vec3 fr = floor(p), ft = fract(p);
    float n = 1153.0 * fr.x + 2381.0 * fr.y + fr.z;
    float nr = n + 1153.0, nd = n + 2381.0, no = nr + 2381.0;
    float v = mix(hash_val(n), hash_val(n + 1.0), ft.z);
    float vr = mix(hash_val(nr), hash_val(nr + 1.0), ft.z);
    float vd = mix(hash_val(nd), hash_val(nd + 1.0), ft.z);
    float vo = mix(hash_val(no), hash_val(no + 1.0), ft.z);
    return mix(mix(v, vr, ft.x), mix(vd, vo, ft.x), ft.y);
}
float map_range(float x, float a, float b, float c, float d) { return (x - b) / (a - b) * (c - d) + d; }
float clampMap(float x, float a, float b, float c, float d) { return saturate((x - b) / (a - b)) * (c - d) + d; }

const float atmosphereStep = 15.0, lightStep = 3.0, fix_eps = 0.00001;
const vec3 sunLightStrength = 685.0 * vec3(1.0, 0.96, 0.949);
const float LightingDecay = 300.0, rayleighStrength = 1.85, rayleighDecay = 900.0;
const vec3 waveLengthFactor = vec3(6.5 * 6.5 * 6.5 * 6.5, 5.4 * 5.4 * 5.4 * 5.4, 4.5 * 4.5 * 4.5 * 4.5);
const vec3 scatteringFactor = waveLengthFactor / rayleighDecay;
const float earthRadius = 6.421, groundHeight = 6.371, game2atm = 1000000.0;
const vec3 AtmOrigin = vec3(0.0, 0.0, groundHeight);
const vec4 earth = vec4(0.0, 0.0, 0.0, earthRadius);

vec3 Game2Atm(vec3 p) { return p / game2atm + AtmOrigin; }
vec3 Game2Atm_Alt(vec3 p) { return vec3(0.0, 0.0, p.z / game2atm) + AtmOrigin; }
vec4 sphereCast(vec3 origin, vec3 ray, vec4 sphere, float steps, out vec3 begin) {
    begin = origin;
    vec3 p = origin - sphere.xyz;
    float r = length(p), d = length(cross(p, ray));
    if (d > sphere.w + fix_eps) { begin = vec3(0.0); return vec4(0.0); }
    float sr = sqrt(sphere.w * sphere.w - d * d), dr = -dot(p, ray);
    vec3 pc = origin + ray * dr, pf = pc + ray * sr, pb = pc - ray * sr;
    float sl = (r > sphere.w) ? (sr * 2.0 / steps) : (length(pf - origin) / steps);
    begin = (r > sphere.w) ? pb : origin;
    return vec4(ray * sl, sl);
}
vec2 Density(vec3 pos, vec4 sphere, float strength, float condense) {
    float fogDensity = 0.25 + g_Mist;
    float r = groundHeight, h = length(pos - sphere.xyz) - r, ep = exp(-(sphere.w - r) * condense);
    float fog = fogDensity * (1.0 / (1200.0 * h + 0.5) - 0.04) / 1.96;
    if (h < 0.0) return vec2(strength, fogDensity);
    return vec2((exp(-h * condense) - ep) / (1.0 - ep) * strength, fog);
}
vec3 rayleighScattering(float c) { return (1.0 + c * c) * rayleighStrength / waveLengthFactor; }
float MiePhase(float c) { return 1.0 + 1.6 * exp(20.0 * (c - 1.0)); }
float MieScattering(float c) { return (0.125 + g_Mist * 0.1) * MiePhase(c); }
vec3 LightDecay(float r, float m) { return exp(-r / scatteringFactor - m * 100.0); }
vec3 SunLight(vec3 light, vec3 position, vec3 lightDirection, vec4 sphere) {
    vec3 smp = position;
    vec4 sms = sphereCast(position, lightDirection, sphere, lightStep, smp);
    vec2 dl = vec2(0.0);
    for (int j = 0; j < 3; j++) {
        smp += sms.xyz * 0.5;
        dl += Density(smp, sphere, 3.0 + g_AtmDense, 1.0) * sms.w;
        smp += sms.xyz * 0.5;
    }
    return light * LightDecay(dl.x, dl.y) / LightingDecay;
}
vec3 LightSource(vec3 activeDir, float day, vec3 color, out vec3 source) {
    source = activeDir;
    if (day < -0.2) return sunLightStrength * smoothstep(0.1, 0.3, -day) * color;
    return sunLightStrength * smoothstep(-0.2, -0.1, day) * color;
}
vec3 AtmosphereScattering(vec3 background, vec3 marchPos, vec4 marchStep, vec3 ray,
                          vec3 lightStrength, vec3 lightDirection, float strength, vec4 sphere) {
    vec3 intensity = vec3(0.0);
    float ang = dot(ray, lightDirection), mie = MieScattering(ang);
    vec3 raylei = rayleighScattering(ang);
    if (marchStep.w > 0.015) marchStep /= marchStep.w / 0.015;
    vec2 dv = vec2(0.0);
    for (int i = 0; i < 15; i++) {
        vec3 smp = marchPos;
        vec4 sms = sphereCast(marchPos, lightDirection, sphere, lightStep, smp);
        vec2 sampling = Density(marchPos, sphere, 3.0 + g_AtmDense, 1.0) * marchStep.w;
        dv += sampling * 0.5;
        vec2 dl = dv;
        for (int j = 0; j < 3; j++) {
            smp += sms.xyz;
            dl += Density(smp, sphere, 3.0 + g_AtmDense, 1.0) * sms.w;
        }
        intensity += LightDecay(dl.x, dl.y) * (raylei * sampling.x + mie * sampling.y);
        dv += sampling * 0.5;
        marchPos += marchStep.xyz;
    }
    return lightStrength * intensity * strength + background * LightDecay(dv.x, dv.y);
}
vec3 atmosphere_scattering(float strength, vec3 color, vec3 camera, vec3 ray,
                           float distance, vec3 sunDirection, vec4 sphere) {
    if (distance < 200.0) return color;
    float fade = smoothstep(200.0, 300.0, distance);
    vec4 stepVal = vec4(0.0);
    stepVal.w = 15.0 * distance / atmosphereStep / game2atm;
    stepVal.xyz = ray * stepVal.w;
    vec3 lightDir = sunDirection;
    vec3 light = LightSource(sunDirection, fDayProgression, vec3(1.0), lightDir);
    vec3 scattered = AtmosphereScattering(color, Game2Atm_Alt(camera), stepVal, ray, light, lightDir, 1.0, sphere);
    return mix(color, scattered, fade);
}

struct CloudBaseColor { vec3 BaseColor; vec3 BaseColor_Day; vec3 BaseColor_Sunset; };
struct CloudProfile {
    vec4 march; vec2 cutoff; vec2 volumeBox; vec4 shape; float brightness; vec3 range;
    vec2 solidness; vec2 densityChunk; vec4 shadow; vec4 distortion; float fade;
    vec3 densityDetail; vec3 scaleChunk; vec3 scaleDetail; vec3 cloudShift;
    vec3 offsetA; vec3 offsetB; vec3 offsetC; vec3 offsetD;
};
float gameTime() { return 1000.0 + g_Time * g_CloudSpeed / 100.0; }
vec3 PosOnPlane(vec3 o, vec3 d, float h, inout float dist) { dist = (h - o.z) / d.z; return o + d * dist; }
vec4 CloudShape(float z, vec4 shape, vec3 range) {
    float soft = map_range(z, shape.y, shape.x, range.z, range.y);
    return vec4(smoothstep(shape.z, mix(shape.y, shape.z, shape.w), z) *
                smoothstep(shape.x, mix(shape.y, shape.x, shape.w), z),
                range.x + soft, range.x - soft, soft);
}
vec3 DistortionVec(float lump, vec4 d) { return vec3(cos(lump * d.x) * d.y, 0.0, -lump * d.z); }
float Chunk(vec3 pos, vec2 density, vec3 scale, vec3 shift, vec3 oA, vec3 oB, float cs) {
    pos.z /= scale.z;
    pos += shift * pos.z;
    vec3 pA = (pos + oA) * scale.x, pB = (pos + oB) * scale.y;
    return noise3d(pA) * (noise3d(pB) * density.y + density.x) * cs;
}
float DetailA(vec3 pos, vec3 density, vec3 scale, vec3 oC, vec3 dist) {
    return density.x * noise3d((pos + oC + dist) * scale.x);
}
float DetailB(float lump, vec3 pos, vec3 density, vec3 scale, vec4 dp, vec3 oC, vec3 oD, float cs) {
    vec3 d = DistortionVec(lump, dp), pD = pos + oD;
    float dens = DetailA(pos, density, scale, oC, d);
    d.z -= dens * dp.w;
    dens += density.y * noise3d((pD + d / 3.0) * scale.y);
    dens += dens * density.z * noise3d((pD + d * 8.0) * scale.z);
    return dens;
}
float GetDensity(float df, float height, float low, float high, vec2 vb, vec2 sol) {
    return clampMap(df, low, high, 0.0, clampMap(height, vb.y, vb.x, sol.y, sol.x));
}
float ShadowMarching(float dens, vec3 p, CloudProfile a, vec3 threshold, vec3 sunDir) {
    uint shadowSteps = (g_Settings >> 8) & 15u;
    if (dens <= 0.025) return dens * a.shadow.x;
    float stepLen = a.shadow.x * (8.0 / max(float(shadowSteps), 1.0));
    float limit = 2.0 / a.shadow.w / stepLen, d = 0.0;
    vec4 st = vec4(sunDir * stepLen, stepLen);
    for (uint i = 0u; i < 8u; i++) {
        if (i >= shadowSteps || d >= limit || p.z >= a.volumeBox.x || p.z <= a.volumeBox.y) break;
        p += st.xyz;
        vec4 cs = CloudShape(p.z, a.shape, threshold);
        float d1 = Chunk(p, a.densityChunk, a.scaleChunk, a.cloudShift, a.offsetA, a.offsetB, cs.x);
        float d2 = DetailA(p, a.densityDetail, a.scaleDetail, a.offsetC, DistortionVec(d1, a.distortion)) * a.shadow.y;
        d += GetDensity(d1 * d2 + d1, p.z, cs.z - a.shadow.z, cs.y, a.volumeBox, a.solidness);
    }
    return d * a.shadow.w * st.w;
}
vec4 CloudAtRay(CloudProfile a, CloudBaseColor b, vec3 dir, vec3 cam, vec3 light, vec3 lightDir, float time, inout float distance) {
    vec4 d = vec4(0.0, 0.0, 0.0, a.march.y);
    if (abs(dir.z) < 1e-6) return vec4(0.0, 0.0, 0.0, 1.0);
    vec3 p = PosOnPlane(cam, dir, clamp(cam.z, a.volumeBox.y + 0.001, a.volumeBox.x - 0.001), d.x);
    d.y = d.x;
    if (d.x >= 0.0 && distance > d.x) {
        a.range.x = 1.0 / a.range.x;
        vec3 fx = vec3(0.0, 0.0, 1.0);
        float last = 0.0, pdf = 0.0;
        for (int i = 0; i < 64; i++) {
            if (fx.z <= 0.0 || p.z > a.volumeBox.x || p.z < a.volumeBox.y ||
                i >= int(a.march.w) || d.x - d.w >= distance || d.x >= a.fade) break;
            vec3 cs = CloudShape(p.z, a.shape, a.range).xyz;
            float d1 = Chunk(p, a.densityChunk, a.scaleChunk, a.cloudShift, a.offsetA, a.offsetB, cs.x);
            float d2 = DetailB(d1, p, a.densityDetail, a.scaleDetail, a.distortion, a.offsetC, a.offsetD, cs.x);
            float df = d1 * d2 + d1;
            if (df > cs.z) {
                float dens = GetDensity(df, p.z, cs.z, cs.y, a.volumeBox, a.solidness);
                float cd = (dens + last) * a.march.x * 0.5;
                last = dens;
                if (d.x >= distance) cd *= d.z / d.w;
                if (cd > 0.0) d.y = d.y * (1.0 - fx.z) + fx.z * d.x;
                fx.y += cd;
                fx.z = (exp(-fx.y) - a.cutoff.y) / (1.0 - a.cutoff.y);
                d.z = distance - d.x;
                if (fx.y < 2.3) fx.x += cd * exp(-ShadowMarching(cd, p, a, a.range, lightDir) - fx.y);
            }
            d.w = clampMap(2.0 * df - pdf, cs.z * 0.85, a.cutoff.x, a.march.x, a.march.y);
            d.w *= clampMap(d.x, 0.0, a.fade, 1.0, a.march.z);
            d.w += noise2d(p + g_Time) * a.march.x;
            pdf = df;
            p += dir * d.w;
            d.x += d.w;
        }
        if (fx.z < 1.0) {
            fx = saturate(fx);
            vec3 z = vec3(0.0, 0.0, cam.z);
            vec3 cbright = SunLight(light, Game2Atm(z + dir * d.y), lightDir, earth) * a.brightness;
            vec3 C = cbright * fx.x * MiePhase(dot(lightDir, dir)) + (b.BaseColor * g_vCloudBaseColor) * (1.0 - fx.z);
            C = atmosphere_scattering(1.0 - fx.z, C, Game2Atm(z), dir, d.y / game2atm, lightDir, earth);
            distance = distance * fx.z + d.y * (1.0 - fx.z);
            return vec4(C, fx.z);
        }
    }
    return vec4(0.0, 0.0, 0.0, 1.0);
}
vec4 CloudAtRayHighLite(CloudBaseColor b, vec3 dir, vec3 cam, vec3 light, vec3 lightDir, float time, inout float distance) {
    const float top = 3600.0, bottom = 3500.0;
    vec4 d = vec4(0.0, 0.0, 0.0, 75.0);
    vec3 p = PosOnPlane(cam, dir, clamp(cam.z, bottom + 0.001, top - 0.001), d.x);
    d.y = d.x;
    if (d.x >= 0.0 && distance > d.x) {
        float coverage = g_CloudCoverage.z;
        vec3 range = vec3(1.0 + coverage * 0.3, 0.2, 0.35);
        float grow = noise3d(vec3(3800.0, bottom, time / 2000.0)) * 0.45 + 0.65;
        range.x *= grow * (1.0 - coverage) + coverage;
        range.x = 1.0 / range.x;
        const vec2 volumeBox = vec2(top, bottom), solidness = vec2(0.25, 0.0), densityChunk = vec2(0.4, 0.3);
        const vec3 scaleChunk = vec3(0.00016, 0.0008, 1.5), densityDetail = vec3(0.2, 0.1, 0.6), scaleDetail = vec3(0.004, 0.006667, 0.02);
        const vec4 distortion = vec4(2.5, 15000.0, 0.0, 0.0);
        vec3 oA = vec3(1.3, -1.8, 0.0) * -time, oB = vec3(1.6, 0.8, 0.0) * -time;
        vec3 oC = vec3(2.5, 0.2, 0.5) * -time, oD = vec3(3.0, 0.1, -0.1) * -time;
        vec3 fx = vec3(0.0, 0.0, 1.0);
        float last = 0.0, pdf = 0.0;
        for (int i = 0; i < 32; i++) {
            if (fx.z <= 0.0 || p.z > top || p.z < bottom || d.x - d.w >= distance || d.x >= 60000.0) break;
            vec3 cs = CloudShape(p.z, vec4(3800.0, 3520.0, 3450.0, 0.0), range).xyz;
            float d1 = Chunk(p, densityChunk, scaleChunk, vec3(0.0), oA, oB, cs.x);
            float d2 = DetailB(d1, p, densityDetail, scaleDetail, distortion, oC, oD, cs.x);
            float df = d1 * d2 + d1;
            if (df > cs.z) {
                float dens = GetDensity(df, p.z, cs.z, cs.y, volumeBox, solidness);
                float cd = (dens + last) * 2.5;
                last = dens;
                if (d.x >= distance) cd *= d.z / d.w;
                if (cd > 0.0) d.y = d.y * (1.0 - fx.z) + fx.z * d.x;
                fx.y += cd;
                fx.z = (exp(-fx.y) - 0.2) / 0.8;
                d.z = distance - d.x;
                if (fx.y < 2.3) fx.x += cd * exp(-fx.y);
            }
            d.w = clampMap(2.0 * df - pdf, cs.z * 0.85, 0.0, 5.0, 75.0);
            d.w *= clampMap(d.x, 0.0, 2000000.0, 1.0, 500.0);
            d.w += noise2d(p + g_Time) * 5.0;
            pdf = df;
            p += dir * d.w;
            d.x += d.w;
        }
        if (fx.z < 1.0) {
            fx = saturate(fx);
            vec3 cbright = light * (0.5 / LightingDecay);
            vec3 C = cbright * fx.x * MiePhase(dot(lightDir, dir)) + (b.BaseColor * g_vCloudBaseColor) * (1.0 - fx.z);
            distance = distance * fx.z + d.y * (1.0 - fx.z);
            return vec4(C, fx.z);
        }
    }
    return vec4(0.0, 0.0, 0.0, 1.0);
}
CloudProfile BuildProfile0(float time, float coverage) {
    CloudProfile p;
    p.march = vec4(5.0, 80.0, 8.0, 64.0); p.cutoff = vec2(0.0, 0.2); p.volumeBox = vec2(900.0, 500.0);
    p.shape = vec4(900.0, 650.0, 0.0, 0.0); p.brightness = 0.5;
    p.range = vec3(0.9 + coverage * 0.16, 0.1, 0.2 + coverage * 0.4);
    p.solidness = vec2(5.0, 0.0) * coverage; p.densityChunk = vec2(0.3, 0.5);
    p.shadow = vec4(60.0, 1.75, 0.1, 0.03); p.distortion = vec4(1.6, 60.0, 8.0, 16.0);
    p.fade = 6000.0; p.densityDetail = vec3(0.3, 0.2, 0.6);
    p.scaleChunk = vec3(0.0008, 0.005, 1.0); p.scaleDetail = vec3(0.02, 0.04, 0.1);
    p.cloudShift = vec3(-0.5, 0.0, 0.0);
    p.offsetA = vec3(1.8, -1.0, 0.0) * -time; p.offsetB = vec3(2.0, 0.2, 0.0) * -time;
    p.offsetC = vec3(3.0, 0.0, 0.5) * -time; p.offsetD = vec3(3.5, 0.0, -0.1) * -time;
    float grow = noise3d(vec3(p.shape.x, p.volumeBox.y, time / 2000.0)) * 0.45 + 0.65;
    p.range.x *= grow * (1.0 - coverage) + coverage;
    return p;
}
CloudProfile BuildProfile1(float time, float coverage) {
    CloudProfile p;
    p.march = vec4(12.0, 70.0, 8.0, 64.0); p.cutoff = vec2(0.0, 0.2); p.volumeBox = vec2(1900.0, 1500.0);
    p.shape = vec4(2100.0, 1650.0, 0.0, 0.0); p.brightness = 0.5;
    p.range = vec3(0.85 + coverage * 0.78, 0.0, 0.3 + coverage * 0.16);
    p.solidness = vec2(0.35, 0.1) * coverage; p.densityChunk = vec2(0.25, 0.6);
    p.shadow = vec4(30.0, 1.0, 0.15, 0.1); p.distortion = vec4(6.0, 50.0, 100.0, 50.0);
    p.fade = 20000.0; p.densityDetail = vec3(0.5, 0.25, 0.5);
    p.scaleChunk = vec3(0.0008, 0.004, 1.5); p.scaleDetail = vec3(0.0142857, 0.0285714, 0.08);
    p.cloudShift = vec3(0.0);
    p.offsetA = vec3(1.5, -1.2, 0.0) * -time; p.offsetB = vec3(1.9, 0.5, 0.0) * -time;
    p.offsetC = vec3(2.5, 0.0, 0.5) * -time; p.offsetD = vec3(3.0, 0.1, -0.1) * -time;
    float grow = noise3d(vec3(p.shape.x, p.volumeBox.y, time / 2000.0)) * 0.45 + 0.65;
    p.range.x *= grow * (1.0 - coverage) + coverage;
    return p;
}
CloudBaseColor GetCloudsColor() {
    CloudBaseColor b;
    b.BaseColor = vec3(0.2); b.BaseColor_Day = vec3(0.2); b.BaseColor_Sunset = vec3(0.2);
    float night = smoothstep(0.3, 0.1, fDayProgression), day = smoothstep(-0.03, 0.05, fDayProgression), sunset = night * day;
    b.BaseColor += mix(b.BaseColor_Day, b.BaseColor_Sunset, sunset) * day;
    return b;
}
vec4 RenderClouds(vec3 dir, vec3 cam) {
    float time = gameTime();
    CloudBaseColor base = GetCloudsColor();
    vec3 lightDir = normalize(vSunLightDir);
    vec3 unusedSource;
    vec3 light = LightSource(lightDir, fDayProgression, g_vSunColor, unusedSource);
    float distance = 100000.0;
    vec4 result = CloudAtRay(BuildProfile0(time, g_CloudCoverage.x), base, dir, cam, light, lightDir, time, distance);
    uint layers = g_Settings & 3u;
    if (layers >= 3u && result.w > 0.01) {
        vec4 mid = CloudAtRay(BuildProfile1(time, g_CloudCoverage.y), base, dir, cam, light, lightDir, time, distance);
        result.rgb += mid.rgb * result.w;
        result.w *= mid.w;
    }
    if (layers >= 2u && result.w > 0.01) {
        vec4 high = CloudAtRayHighLite(base, dir, cam, light, lightDir, time, distance);
        result.rgb += high.rgb * result.w;
        result.w *= high.w;
    }
    return result;
}

vec3 WorldRay(vec2 uv) {
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    return normalize(CloudRayForward + CloudRayRight * ndc.x + CloudRayUp * ndc.y);
}
vec2 CloudMarchUV(vec2 position) {
    vec2 pixel = floor(position);
    vec2 sparseUV = (pixel * VC_TEMPORAL_DIV + CloudSubPixel + 0.5) * CloudTexelSize;
    vec2 fullUV = (pixel + 0.5) * CloudTexelSize;
    return mix(sparseUV, fullUV, saturate(CloudFullResolutionMarch));
}
vec3 PreviousCloudNdc(vec3 dir) {
    float det = dot(PrevCloudRayRight, cross(PrevCloudRayUp, PrevCloudRayForward));
    float safeDet = (abs(det) > 1e-8) ? det : ((det < 0.0) ? -1e-8 : 1e-8);
    vec3 q = vec3(
        dot(dir, cross(PrevCloudRayUp, PrevCloudRayForward)),
        dot(PrevCloudRayRight, cross(dir, PrevCloudRayForward)),
        dot(PrevCloudRayRight, cross(PrevCloudRayUp, dir))) / safeDet;
    return vec3(q.xy / max(q.z, 1e-8), q.z);
}
float CloudSlabEntry(float cameraZ, float rayZ, float bottom, float top) {
    if (abs(rayZ) < 1e-6) return 50000.0;
    if (cameraZ >= bottom && cameraZ <= top) return 0.0;
    float a = (bottom - cameraZ) / rayZ, b = (top - cameraZ) / rayZ;
    float entry = min(a, b), leave = max(a, b);
    return leave < 0.0 ? 50000.0 : max(entry, 0.0);
}
vec3 PreviousCloudDirection(vec2 uv) {
    vec3 dir = WorldRay(uv);
    float distance = CloudSlabEntry(CloudCameraPosition.z, dir.z, 500.0, 900.0);
    if ((g_Settings & 3u) >= 2u)
        distance = min(distance, CloudSlabEntry(CloudCameraPosition.z, dir.z, 3500.0, 3600.0));
    if ((g_Settings & 3u) >= 3u)
        distance = min(distance, CloudSlabEntry(CloudCameraPosition.z, dir.z, 1500.0, 1900.0));
    distance = min(max(distance, 1.0), 50000.0);
    vec3 worldPoint = CloudCameraPosition + dir * distance;
    return normalize(worldPoint - CloudPadding);
}

void main() {
#if defined(CLOUD_MARCH)
    if ((g_Settings & 0x10000u) == 0u) {
        o_color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec3 dir = WorldRay(CloudMarchUV(gl_FragCoord.xy));
    o_color = RenderClouds(dir, CloudCameraPosition);
#elif defined(CLOUD_RESOLVE)
    vec2 pixel = floor(gl_FragCoord.xy);
    vec2 uv = (pixel + 0.5) * CloudTexelSize;
    vec2 marchTexel = CloudTexelSize * VC_TEMPORAL_DIV;
    vec2 block = floor(pixel * VC_INV_TEMPORAL_DIV);
    vec2 slot = pixel - block * VC_TEMPORAL_DIV;
    vec2 blockUV = (block + 0.5) * marchTexel;
    vec4 c = textureLod(CloudTexture0, blockUV, 0.0);
    vec2 freshDelta = abs(slot - CloudSubPixel);
    float fresh = step(freshDelta.x + freshDelta.y, 0.5);
    vec2 spatialUV = uv - (CloudSubPixel - (VC_TEMPORAL_DIV - 1.0) * 0.5) * CloudTexelSize;
    vec2 sp = spatialUV / marchTexel - 0.5;
    vec2 sf = fract(sp);
    vec2 sb = (floor(sp) + 0.5) * marchTexel;
    vec4 t00 = textureLod(CloudTexture0, sb, 0.0);
    vec4 t10 = textureLod(CloudTexture0, sb + vec2(marchTexel.x, 0.0), 0.0);
    vec4 t01 = textureLod(CloudTexture0, sb + vec2(0.0, marchTexel.y), 0.0);
    vec4 t11 = textureLod(CloudTexture0, sb + marchTexel, 0.0);
    vec4 spatial = mix(mix(t00, t10, sf.x), mix(t01, t11, sf.x), sf.y);
    vec3 previous = PreviousCloudNdc(PreviousCloudDirection(uv));
    vec2 prevUV = vec2(previous.x * 0.5 + 0.5, 0.5 - previous.y * 0.5);
    vec2 inside = step(vec2(0.0), prevUV) * step(prevUV, vec2(1.0));
    float valid = CloudHistoryValid * inside.x * inside.y * step(1e-8, previous.z);
    vec4 hist = textureLod(CloudTexture1, prevUV, 0.0);
    vec4 mn = min(min(min(t00, t10), min(t01, t11)), c);
    vec4 mx = max(max(max(t00, t10), max(t01, t11)), c);
    vec4 mid = (mn + mx) * 0.5;
    vec3 spanRGB = mx.rgb - mn.rgb;
    float span = max(max(spanRGB.r, spanRGB.g), max(spanRGB.b, mx.a - mn.a));
    float ext = max(span * CloudClampExpand, VC_RAIL_FLOOR);
    vec4 dev = abs(hist - mid) - ext;
    float over = max(max(dev.r, dev.g), max(dev.b, dev.a));
    hist = mix(hist, mid, saturate(over));
    vec4 src = mix(spatial, c, fresh);
    float w = mix(1.0 - CloudSpatialMix, CloudTemporalBlend, fresh) * valid;
    o_color = mix(src, hist, w);
#elif defined(CLOUD_COMPOSITE)
    vec2 texelPos = v_uv / CloudTexelSize - 0.5;
    vec2 f = fract(texelPos);
    vec2 base = (floor(texelPos) + 0.5) * CloudTexelSize;
    vec4 c00 = textureLod(CloudTexture0, base, 0.0);
    vec4 c10 = textureLod(CloudTexture0, base + vec2(CloudTexelSize.x, 0.0), 0.0);
    vec4 c01 = textureLod(CloudTexture0, base + vec2(0.0, CloudTexelSize.y), 0.0);
    vec4 c11 = textureLod(CloudTexture0, base + CloudTexelSize, 0.0);
    vec4 clouds = mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);
    float alpha = saturate((1.0 - clouds.a) * g_Opacity);
    o_color = vec4(clouds.rgb * g_Opacity * g_Brightness, alpha);
#else
    o_color = vec4(0.0);
#endif
}
