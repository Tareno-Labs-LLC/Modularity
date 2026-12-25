#version 430 core
// Voxel GI: one extra light bounce inside the volume (VCTRenderer's
// inject_propagation). Every occupied voxel traces four wide cones through the
// anisotropic mips of the current radiance and adds what it gathers, times its
// albedo, to its own direct light. Repeating it gives a further bounce each
// time. This replaced re-rasterizing the whole scene once per bounce.
// Runs over the occupied-voxel list from gi_compact_comp.glsl; empty voxels
// were zeroed there and stay zero.
layout (local_size_x = 64) in;

layout (r32ui, binding = 0) uniform readonly uimage3D voxelAlbedo;
layout (r32ui, binding = 1) uniform readonly uimage3D voxelNormal;
layout (rgba16f, binding = 4) uniform writeonly image3D outRadiance;

layout (std430, binding = 0) readonly buffer VoxelList {
    uint dispatchX;
    uint dispatchY;
    uint dispatchZ;
    uint voxelCount;
    uint voxels[];
};

uniform sampler3D directRadiance;   // what the injection pass wrote
uniform sampler3D anisoAtlas;       // mips of the previous bounce
uniform int volumeResolution;
uniform float maxTraceDistance = 1.0;   // fraction of the volume
uniform int coneSteps = 24;
uniform float anisoMaxLevel = 0.0;      // last level of the atlas

const float PI = 3.14159265;
const vec3 coneDirections[4] = vec3[4](
    vec3(0.0, 1.0, 0.0),
    vec3(0.0, 0.5, 0.866025),
    vec3(0.754996, 0.5, -0.4330128),
    vec3(-0.754996, 0.5, -0.4330128)
);
// VCTRenderer's weights (pi/3, 2pi/9 x3), normalised to sum to one so the
// gather is an average radiance and albedo * gather is the bounced radiance.
const float coneWeights[4] = float[4](1.0 / 3.0, 2.0 / 9.0, 2.0 / 9.0, 2.0 / 9.0);

vec4 unpackRGBA8(uint v)
{
    return vec4(float(v & 0xFFu), float((v >> 8u) & 0xFFu),
                float((v >> 16u) & 0xFFu), float((v >> 24u) & 0xFFu));
}

#ifdef MODU_BAKE_DETAIL
uniform sampler3D outerAniso;           // unit 19, the coarse volume's directional mips
uniform vec3 outerMin;
uniform float outerExtent;
uniform int outerResolution;
uniform vec3 volumeMin;
uniform float volumeExtent;
uniform float outerAnisoMaxLevel;
uniform float coneReach;                // metres a cone covers, the same as in the coarse volume

vec4 sampleOuter(vec3 uvw, vec3 dir, vec3 weight, float level)
{
    level = clamp(level, 0.0, outerAnisoMaxLevel);
    float dim = max(float(outerResolution) * 0.5 / exp2(ceil(level)), 1.0);
    vec3 c = clamp(uvw, vec3(0.5 / dim), vec3(1.0 - 0.5 / dim));
    int faces[3] = int[3](dir.x < 0.0 ? 0 : 1, dir.y < 0.0 ? 2 : 3, dir.z < 0.0 ? 4 : 5);
    vec4 s = vec4(0.0);
    for (int i = 0; i < 3; ++i) {
        s += weight[i] * textureLod(outerAniso, vec3((c.x + float(faces[i])) / 6.0, c.yz), level);
    }
    return s;
}
#endif

vec4 sampleFace(int face, vec3 uvw, float level, float baseDim)
{
    level = min(level, anisoMaxLevel);
    float dim = max(baseDim / exp2(ceil(level)), 1.0);
    vec3 c = clamp(uvw, vec3(0.5 / dim), vec3(1.0 - 0.5 / dim));
    c.x = (c.x + float(face)) / 6.0;
    return textureLod(anisoAtlas, c, level);
}

// Mips only (never the full-resolution level): cheaper, and the full level
// aliases badly at the voxel scale these cones start at.
vec4 traceCone(vec3 origin, vec3 dir, float aperture)
{
    float anisoDim = float(volumeResolution) * 0.5;
    float voxelSize = 1.0 / anisoDim;            // in 0..1 volume units
    vec3 weight = dir * dir;
    int fx = dir.x < 0.0 ? 0 : 1;
    int fy = dir.y < 0.0 ? 2 : 3;
    int fz = dir.z < 0.0 ? 4 : 5;

    float dist = voxelSize;
    vec4 accum = vec4(0.0);
    for (int i = 0; i < 64; ++i) {
#ifdef MODU_BAKE_DETAIL
        if (accum.a >= 1.0 || dist * volumeExtent >= coneReach) break;
#else
        if (i >= coneSteps || accum.a >= 1.0 || dist > maxTraceDistance) break;
#endif
        vec3 pos = origin + dir * dist;
        float diameter = max(aperture * dist, voxelSize);
#ifdef MODU_BAKE_DETAIL
        if (any(lessThan(pos, vec3(0.0))) || any(greaterThan(pos, vec3(1.0)))) {
            float outerVoxel = 2.0 * outerExtent / float(outerResolution);
            vec3 uvw = (volumeMin + pos * volumeExtent - outerMin) / outerExtent;
            if (any(lessThan(uvw, vec3(0.0))) || any(greaterThan(uvw, vec3(1.0)))) break;
            diameter = max(diameter, outerVoxel / volumeExtent);
            // The last step counts only as far as the reach.
            float inReach = clamp((coneReach / volumeExtent - dist) / diameter, 0.0, 1.0);
            accum += (1.0 - accum.a) * inReach *
                     sampleOuter(uvw, dir, weight, log2(diameter * volumeExtent / outerVoxel) - 1.0);
            dist += diameter;
            continue;
        }
#else
        if (any(lessThan(pos, vec3(0.0))) || any(greaterThan(pos, vec3(1.0)))) break;
#endif
        float level = max(log2(diameter * anisoDim) - 1.0, 0.0);
        vec4 s = weight.x * sampleFace(fx, pos, level, anisoDim)
               + weight.y * sampleFace(fy, pos, level, anisoDim)
               + weight.z * sampleFace(fz, pos, level, anisoDim);
#ifdef MODU_BAKE_DETAIL
        s *= clamp((coneReach / volumeExtent - dist) / diameter, 0.0, 1.0);
#endif
        accum += (1.0 - accum.a) * s;
        dist += diameter;
    }
    return accum;
}

void main()
{
    uint gid = (gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x) * 64u + gl_LocalInvocationIndex;
    if (gid >= voxelCount) return;
    uint packedCoord = voxels[gid];
    ivec3 p = ivec3(int(packedCoord & 1023u), int((packedCoord >> 10u) & 1023u), int((packedCoord >> 20u) & 1023u));

    vec4 direct = texelFetch(directRadiance, p, 0);
    uint albedoBits = imageLoad(voxelAlbedo, p).r;
    if (albedoBits == 0u) {
        imageStore(outRadiance, p, vec4(0.0));
        return;
    }

    vec3 albedo = pow(unpackRGBA8(albedoBits).rgb / 255.0, vec3(2.2));
    vec3 n = unpackRGBA8(imageLoad(voxelNormal, p).r).rgb / 255.0 * 2.0 - 1.0;
    float nLen = length(n);
    vec3 indirect = vec3(0.0);
    // A two-sided voxel (normal averaged away) has no hemisphere to gather
    // over; it keeps its direct light only.
    if (nLen > 0.25 && any(greaterThan(albedo, vec3(0.0)))) {
        n /= nLen;
        vec3 guide = abs(n.y) < 0.95 ? vec3(0.0, 1.0, 0.0) : vec3(0.0, 0.0, 1.0);
        vec3 right = normalize(guide - dot(n, guide) * n);
        vec3 up = cross(right, n);

        float invRes = 1.0 / float(volumeResolution);
        vec3 origin = (vec3(p) + 0.5) * invRes + n * (2.0 * invRes);
        for (int i = 0; i < 4; ++i) {
            vec3 d = normalize(n + coneDirections[i].x * right + coneDirections[i].z * up);
            indirect += traceCone(origin, d, 1.0).rgb * coneWeights[i];
        }
    }

    imageStore(outRadiance, p, vec4(direct.rgb + albedo * indirect, direct.a));
}
