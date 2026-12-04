#version 430 core
// Voxelization, stage 3 of 3: surface properties into the voxel grid.
//
// Stores what a surface IS (albedo, normal, emission), not how it is lit; the
// lighting is injected afterwards by gi_inject_comp.glsl. That split is what
// lets a light change re-light the volume with one compute dispatch instead of
// rasterizing the scene again (jose-villegas/VCTRenderer's design).
//
// Every fragment that lands in a voxel is averaged in with an atomic
// compare-and-swap loop on a packed RGBA8 value whose alpha counts the samples.
// The previous version stored with plain imageStore, so the last triangle to
// land won - which flickered on dense meshes and between rebuilds.
layout (r32ui, binding = 0) uniform volatile coherent uimage3D voxelAlbedo;
layout (r32ui, binding = 1) uniform volatile coherent uimage3D voxelNormal;
layout (r32ui, binding = 2) uniform volatile coherent uimage3D voxelEmission;
layout (r8ui, binding = 3) uniform volatile coherent uimage3D voxelFlags;

in vec3 gVoxelPos;
in vec3 gNormal;
in vec2 gUv;
flat in vec4 gTriangleAABB;

uniform int volumeResolution;
// Static pass: writes and flags its voxels. Dynamic pass: leaves flagged voxels
// alone, so a moving object never smears into the static scene.
uniform bool staticPass = true;

uniform sampler2D albedoTex;
uniform bool hasAlbedoTex = false;
uniform sampler2D emissiveMap;
uniform bool hasEmissiveMap = false;
uniform vec3 materialColor = vec3(1.0);
uniform float materialAlphaCutoff = 0.0;
uniform vec3 emissionColor = vec3(1.0);
uniform float emissionStrength = 0.0;
// Unlit surfaces (screens, signs) receive no light, so they go in as pure
// emitters of their own colour.
uniform bool unlitSurface = false;

// Emission above 1 is the norm (that is how bloom is driven), but the volume is
// 8 bits per channel. Stored as sqrt(e / range) so low values keep precision.
const float EMISSION_RANGE = 16.0;
const uint MAX_CAS_ITERATIONS = 96u;

vec4 unpackRGBA8(uint v)
{
    return vec4(float(v & 0xFFu), float((v >> 8u) & 0xFFu),
                float((v >> 16u) & 0xFFu), float((v >> 24u) & 0xFFu));
}

uint packRGBA8(vec4 v)
{
    uvec4 u = uvec4(clamp(v + 0.5, vec4(0.0), vec4(255.0)));
    return (u.w << 24u) | (u.z << 16u) | (u.y << 8u) | u.x;
}

// Running average: rgb is 0..255, alpha the number of samples so far (capped
// so it cannot wrap to zero and read as an empty voxel). GLSL cannot pass an
// image as a parameter portably (layout qualifiers on parameters are rejected
// by several compilers), so one copy is generated per grid.
#define DEFINE_ATOMIC_RGBA8_AVG(NAME, GRID)                                              \
void NAME(ivec3 coords, vec3 value)                                                      \
{                                                                                        \
    vec4 incoming = vec4(value * 255.0, 1.0);                                            \
    uint newVal = packRGBA8(incoming);                                                   \
    uint prevStoredVal = 0u;                                                             \
    uint curStoredVal;                                                                   \
    uint iterations = 0u;                                                                \
    while ((curStoredVal = imageAtomicCompSwap(GRID, coords, prevStoredVal, newVal)) !=  \
               prevStoredVal && iterations < MAX_CAS_ITERATIONS) {                       \
        prevStoredVal = curStoredVal;                                                    \
        vec4 stored = unpackRGBA8(curStoredVal);                                         \
        float count = stored.a;                                                          \
        vec3 sum = stored.rgb * count + incoming.rgb;                                    \
        float newCount = min(count + 1.0, 255.0);                                        \
        newVal = packRGBA8(vec4(sum / (count + 1.0), newCount));                         \
        ++iterations;                                                                    \
    }                                                                                    \
}

DEFINE_ATOMIC_RGBA8_AVG(averageIntoAlbedo, voxelAlbedo)
DEFINE_ATOMIC_RGBA8_AVG(averageIntoNormal, voxelNormal)
DEFINE_ATOMIC_RGBA8_AVG(averageIntoEmission, voxelEmission)

void main()
{
    vec2 ndc = (gl_FragCoord.xy / float(volumeResolution)) * 2.0 - 1.0;
    if (ndc.x < gTriangleAABB.x || ndc.y < gTriangleAABB.y ||
        ndc.x > gTriangleAABB.z || ndc.y > gTriangleAABB.w) {
        discard;
    }

    ivec3 coord = ivec3(floor(gVoxelPos));
    if (any(lessThan(coord, ivec3(0))) || any(greaterThanEqual(coord, ivec3(volumeResolution)))) {
        discard;
    }

    vec4 texel = hasAlbedoTex ? texture(albedoTex, gUv) : vec4(1.0);
    float cutoff = materialAlphaCutoff > 0.0 ? materialAlphaCutoff : 0.05;
    if (texel.a < cutoff) {
        discard;
    }

    if (!staticPass && imageLoad(voxelFlags, coord).r != 0u) {
        discard;
    }

    // Gamma-space albedo: an 8-bit linear store crushes dark colours. The
    // injection pass decodes it.
    vec3 albedo = clamp(materialColor * texel.rgb, 0.0, 1.0);

    vec3 emission = vec3(0.0);
    if (emissionStrength > 0.0) {
        emission = emissionColor * emissionStrength;
        if (hasEmissiveMap) {
            emission *= pow(max(texture(emissiveMap, gUv).rgb, vec3(0.0)), vec3(2.2));
        }
    }
    if (unlitSurface) {
        emission += pow(albedo, vec3(2.2));
        albedo = vec3(0.0);
    }

    vec3 n = gNormal;
    float nLen = length(n);
    n = nLen > 1e-6 ? n / nLen : vec3(0.0, 1.0, 0.0);

    averageIntoAlbedo(coord, albedo);
    averageIntoNormal(coord, n * 0.5 + 0.5);
    averageIntoEmission(coord, sqrt(clamp(emission / EMISSION_RANGE, 0.0, 1.0)));
    if (staticPass) {
        imageStore(voxelFlags, coord, uvec4(1u));
    }
}
