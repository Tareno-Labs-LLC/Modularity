#version 430 core
// Voxel GI: direct light injection (VCTRenderer's inject_radiance).
//
// One thread per OCCUPIED voxel, driven by the list gi_compact_comp.glsl built
// (empty voxels were already zeroed there). Occupied voxels get albedo * direct
// light + emission.
//
// Lights are grouped per 16^3 brick: the CPU marks, for every brick, which of
// the lights can reach it (brickLights, one bit per light), so a voxel only
// evaluates the lights near it. A mall with thirty point lights pays for the
// two or three in range of each shop, not all thirty everywhere.
//
// Occlusion: lights with a shadow map use it, exactly like the surface shader.
// Lights without one (and the sun outside its shadow cascade) march the voxel
// grid toward the light, leaping across empty 4^3 cells of the coarse
// occupancy grid. Without that, a point light in one room lit the voxels of
// the next room through the wall, and the bounce carried the leak around.
layout (local_size_x = 64) in;

layout (r32ui, binding = 0) uniform readonly uimage3D voxelAlbedo;
layout (r32ui, binding = 1) uniform readonly uimage3D voxelNormal;
layout (r32ui, binding = 2) uniform readonly uimage3D voxelEmission;
layout (rgba16f, binding = 4) uniform writeonly image3D outRadiance;
layout (r8ui, binding = 5) uniform readonly uimage3D coarseOccupancy;
layout (r32ui, binding = 6) uniform readonly uimage3D brickLights;

layout (std430, binding = 0) readonly buffer VoxelList {
    uint dispatchX;
    uint dispatchY;
    uint dispatchZ;
    uint voxelCount;
    uint voxels[];
};

struct GiLight {
    vec4 posRange;        // xyz position, w range (0 = unbounded)
    vec4 dirType;         // xyz direction, w type (0 dir, 1 point, 2 spot, 3 area)
    vec4 colorIntensity;  // rgb colour, a intensity
    vec4 params;          // x inner cos, y outer cos, z shadow bias, w shadow far
    ivec4 shadow;         // x shadow map index, y shadow kind
    mat4 shadowMatrix;
};
layout (std430, binding = 1) readonly buffer GiLights {
    GiLight lights[];
};

uniform vec3 volumeMin;
uniform float volumeExtent;
uniform int volumeResolution;
uniform int brickSize = 16;
uniform uint directionalMask = 0u;   // directional lights reach every brick
uniform vec3 ambientColor = vec3(0.0);
uniform bool voxelShadows = true;
uniform int voxelShadowSteps = 256;

const float EMISSION_RANGE = 16.0;
const int MAX_SHADOW_MAPS = 4;

uniform samplerCube shadowCube0;
uniform samplerCube shadowCube1;
uniform samplerCube shadowCube2;
uniform samplerCube shadowCube3;
uniform sampler2D dirShadow0;
uniform sampler2D dirShadow1;
uniform sampler2D dirShadow2;
uniform sampler2D dirShadow3;

vec4 unpackRGBA8(uint v)
{
    return vec4(float(v & 0xFFu), float((v >> 8u) & 0xFFu),
                float((v >> 16u) & 0xFFu), float((v >> 24u) & 0xFFu));
}

float sampleShadowCube(int mapIndex, vec3 dir)
{
    if (mapIndex == 0) return texture(shadowCube0, dir).r;
    if (mapIndex == 1) return texture(shadowCube1, dir).r;
    if (mapIndex == 2) return texture(shadowCube2, dir).r;
    if (mapIndex == 3) return texture(shadowCube3, dir).r;
    return 1.0;
}

float sampleDirectionalShadow(int mapIndex, vec2 uv)
{
    if (mapIndex == 0) return texture(dirShadow0, uv).r;
    if (mapIndex == 1) return texture(dirShadow1, uv).r;
    if (mapIndex == 2) return texture(dirShadow2, uv).r;
    if (mapIndex == 3) return texture(dirShadow3, uv).r;
    return 1.0;
}

// 1 lit, 0 shadowed, -1 when the shadow map has nothing to say about this point.
float shadowMapVisibility(GiLight l, vec3 worldPos, float voxelSize)
{
    int kind = l.shadow.y;
    int mapIndex = l.shadow.x;
    if (kind <= 0 || mapIndex < 0 || mapIndex >= MAX_SHADOW_MAPS) return -1.0;

    // A voxel is far coarser than a shadow texel; a voxel-sized bias keeps the
    // surface's own voxel from shadowing itself.
    float bias = max(l.params.z, 0.0001);
    if (kind == 2) {
        vec4 lightSpace = l.shadowMatrix * vec4(worldPos, 1.0);
        vec3 proj = lightSpace.xyz / max(lightSpace.w, 0.0001);
        proj = proj * 0.5 + 0.5;
        if (proj.z <= 0.0 || proj.z >= 1.0) return -1.0;
        if (proj.x <= 0.0 || proj.x >= 1.0 || proj.y <= 0.0 || proj.y >= 1.0) return -1.0;
        return (proj.z - bias * 4.0 > sampleDirectionalShadow(mapIndex, proj.xy)) ? 0.0 : 1.0;
    }

    vec3 toPos = worldPos - l.posRange.xyz;
    float dist = length(toPos);
    if (dist <= 0.0001) return 1.0;
    float far = max(l.params.w, 0.001);
    return (dist - max(bias, voxelSize * 0.5) > sampleShadowCube(mapIndex, toPos) * far) ? 0.0 : 1.0;
}

#ifdef MODU_BAKE_DETAIL
// Detail bake (RenderGIBake.cpp): this volume is a small high-resolution tile inside a finished
// coarser one. A ray that leaves the tile carries on through the coarse volume.
uniform usampler3D outerAlbedo;         // unit 17
uniform usampler3D outerCoarse;         // unit 18
uniform vec3 outerMin;
uniform float outerExtent;
uniform int outerResolution;

float outerVisibility(vec3 tilePos, vec3 dir, float tileDist)
{
    float tileVoxel = volumeExtent / float(volumeResolution);
    float outerVoxel = outerExtent / float(outerResolution);
    vec3 start = (volumeMin + tilePos * tileVoxel - outerMin) / outerVoxel;
    float maxDist = tileDist * tileVoxel / outerVoxel;
    vec3 safeDir = vec3(abs(dir.x) < 1e-6 ? 1e-6 : dir.x,
                        abs(dir.y) < 1e-6 ? 1e-6 : dir.y,
                        abs(dir.z) < 1e-6 ? 1e-6 : dir.z);
    vec3 invDir = 1.0 / safeDir;
    vec3 stepSide = step(vec3(0.0), safeDir);
    float t = 1.0;
    for (int s = 0; s < 768; ++s) {
        if (t >= maxDist) break;
        vec3 pos = start + dir * t;
        ivec3 c = ivec3(floor(pos));
        if (any(lessThan(c, ivec3(0))) || any(greaterThanEqual(c, ivec3(outerResolution)))) break;
        ivec3 cell = c >> 2;
        if (texelFetch(outerCoarse, cell, 0).r == 0u) {
            vec3 exitPlane = vec3(cell * 4) + stepSide * 4.0;
            vec3 tAxis = (exitPlane - pos) * invDir;
            t += max(min(tAxis.x, min(tAxis.y, tAxis.z)), 0.0) + 0.01;
            continue;
        }
        if (texelFetch(outerAlbedo, c, 0).r != 0u) return 0.0;
        t += 0.5;
    }
    return 1.0;
}
#endif

// Marches the occupancy grid from a voxel toward the light, in voxel units.
// Empty coarse cells are crossed in one step (to their exit along the ray);
// inside occupied cells it takes half-voxel steps, because the conservative
// voxelizer closes walls but only one voxel thick, and whole-voxel steps hop
// diagonally through them.
float voxelVisibility(vec3 start, vec3 dir, float maxDist)
{
    vec3 safeDir = vec3(abs(dir.x) < 1e-6 ? 1e-6 : dir.x,
                        abs(dir.y) < 1e-6 ? 1e-6 : dir.y,
                        abs(dir.z) < 1e-6 ? 1e-6 : dir.z);
    vec3 invDir = 1.0 / safeDir;
    vec3 stepSide = step(vec3(0.0), safeDir);
    float t = 1.5;
    int steps = min(voxelShadowSteps, 1024);
    for (int s = 0; s < 1024; ++s) {
        if (s >= steps || t >= maxDist) break;
        vec3 pos = start + dir * t;
        ivec3 c = ivec3(floor(pos));
        if (any(lessThan(c, ivec3(0))) || any(greaterThanEqual(c, ivec3(volumeResolution)))) {
#ifdef MODU_BAKE_DETAIL
            return outerVisibility(pos, dir, maxDist - t);
#else
            break;
#endif
        }
        ivec3 cell = c >> 2;
        if (imageLoad(coarseOccupancy, cell).r == 0u) {
            vec3 exitPlane = vec3(cell * 4) + stepSide * 4.0;
            vec3 tAxis = (exitPlane - pos) * invDir;
            t += max(min(tAxis.x, min(tAxis.y, tAxis.z)), 0.0) + 0.01;
            continue;
        }
        if (imageLoad(voxelAlbedo, c).r != 0u) return 0.0;
        t += 0.5;
    }
    return 1.0;
}

void main()
{
    uint gid = (gl_WorkGroupID.y * gl_NumWorkGroups.x + gl_WorkGroupID.x) * 64u + gl_LocalInvocationIndex;
    if (gid >= voxelCount) return;
    uint packedCoord = voxels[gid];
    ivec3 p = ivec3(int(packedCoord & 1023u), int((packedCoord >> 10u) & 1023u), int((packedCoord >> 20u) & 1023u));

    uint albedoBits = imageLoad(voxelAlbedo, p).r;
    // A static-list entry whose voxel a dynamic update has since cleared.
    if (albedoBits == 0u) {
        imageStore(outRadiance, p, vec4(0.0));
        return;
    }
    vec3 albedo = pow(unpackRGBA8(albedoBits).rgb / 255.0, vec3(2.2));
    vec3 emission = unpackRGBA8(imageLoad(voxelEmission, p).r).rgb / 255.0;
    emission = emission * emission * EMISSION_RANGE;

    // Averaged normal. Opposite faces sharing a voxel (both sides of a thin
    // wall) cancel toward zero length; such a voxel is lit from either side.
    vec3 n = unpackRGBA8(imageLoad(voxelNormal, p).r).rgb / 255.0 * 2.0 - 1.0;
    float nLen = length(n);
    n = nLen > 1e-4 ? n / nLen : vec3(0.0, 1.0, 0.0);
    float oneSided = smoothstep(0.25, 0.6, nLen);

    float voxelSize = volumeExtent / float(volumeResolution);
    vec3 voxelPos = vec3(p) + 0.5;
    vec3 worldPos = volumeMin + voxelPos * voxelSize;
    vec3 shadowPos = worldPos + n * voxelSize * 0.5 * oneSided;

    vec3 direct = ambientColor;
    if (any(greaterThan(albedo, vec3(0.0)))) {
        uint mask = imageLoad(brickLights, p / brickSize).r | directionalMask;
        while (mask != 0u) {
            int i = findLSB(mask);
            mask &= mask - 1u;
            GiLight l = lights[i];
            float intensity = l.colorIntensity.a;
            if (intensity <= 0.0) continue;

            int ltype = int(l.dirType.w + 0.5);
            vec3 toLight;
            float attenuation = 1.0;
            float lightDist = 1e9;
            if (ltype == 0) {
                toLight = -normalize(l.dirType.xyz);
            } else {
                vec3 delta = l.posRange.xyz - worldPos;
                lightDist = length(delta);
                if (lightDist <= 0.0001) continue;
                toLight = delta / lightDist;
                float range = l.posRange.w;
                if (range > 0.0) {
                    if (lightDist > range) continue;
                    float falloff = clamp(1.0 - (lightDist / range), 0.0, 1.0);
                    attenuation = falloff * falloff;
                }
                if (ltype == 2) {
                    float cosTheta = dot(-toLight, normalize(l.dirType.xyz));
                    attenuation *= smoothstep(l.params.y, l.params.x, cosTheta);
                }
            }
            if (attenuation <= 0.0001) continue;

            float nl = mix(abs(dot(n, toLight)), max(dot(n, toLight), 0.0), oneSided);
            if (nl <= 0.0) continue;

            float vis = shadowMapVisibility(l, shadowPos, voxelSize);
            if (vis < 0.0) {
                vis = voxelShadows
                    ? voxelVisibility(voxelPos + n * 0.5 * oneSided, toLight, lightDist / voxelSize)
                    : 1.0;
            }
            if (vis <= 0.0) continue;

            direct += l.colorIntensity.rgb * intensity * attenuation * nl * vis;
        }
    }

    vec3 radiance = albedo * direct + emission;
    // Alpha is coverage: it is what lets a cone tell an empty voxel from a black
    // one, and what the anisotropic mips composite with.
    imageStore(outRadiance, p, vec4(max(radiance, vec3(0.0)), 1.0));
}
