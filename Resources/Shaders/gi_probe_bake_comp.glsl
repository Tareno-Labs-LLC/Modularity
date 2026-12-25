#version 430 core
// Baked GI: probe grid bake (RenderGIBake.cpp, editor only).
//
// One thread per probe. For each of the six axis normals (+X,-X,+Y,-Y,+Z,-Z) the probe runs
// the very gather the surface shader runs - the functions below are copied verbatim from
// frag.glsl (sampleGiAnisoFace .. gatherGiDiffuse) - so a surface facing an axis gets the same
// indirect light from the bake as from the live volume. Keep them in step with frag.glsl.
// giAoStrength is pinned to 1 by the caller; the runtime applies the user's strength.
//
// With bakeDirect, lights flagged in bakedMask (lights set to Baked) also add their direct
// light per face, with the same falloff/spot terms as frag.glsl's light loop and the voxel
// march from gi_inject_comp.glsl (copied verbatim) for visibility.
layout (local_size_x = 64) in;

uniform sampler3D voxelVolume;          // unit 16
uniform sampler3D voxelAniso;           // unit 23
uniform bool giAnisotropic = false;
uniform vec3 giVolumeMin = vec3(0.0);
uniform float giVolumeExtent = 1.0;
uniform float giVolumeResolution = 128.0;
uniform int giConeSteps = 24;
uniform float giAoStrength = 1.0;
uniform float giAnisoMaxLevel = 0.0;
uniform int giDiffuseCones = 6;

layout (r32ui, binding = 0) uniform readonly uimage3D voxelAlbedo;
layout (r8ui, binding = 5) uniform readonly uimage3D coarseOccupancy;
uniform int volumeResolution;
uniform int voxelShadowSteps = 512;

struct GiLight {
    vec4 posRange;        // xyz position, w range (0 = unbounded)
    vec4 dirType;         // xyz direction, w type (0 dir, 1 point, 2 spot, 3 area)
    vec4 colorIntensity;  // rgb colour, a intensity
    vec4 params;          // x inner cos, y outer cos, z shadow bias, w shadow far
    ivec4 shadow;
    mat4 shadowMatrix;
};
layout (std430, binding = 1) readonly buffer GiLights {
    GiLight lights[];
};

// Output: slabs vec4 per probe (6, or 12 with bakeDirect), probe-major; one validity word each.
layout (std430, binding = 3) writeonly buffer ProbeValues { vec4 probeValues[]; };
layout (std430, binding = 4) writeonly buffer ProbeValid { uint probeValid[]; };

uniform vec3 probeOrigin;
uniform float probeSpacing;
uniform ivec3 tileMin;       // first probe of this tile (grid coordinates)
uniform ivec3 tileSize;      // probes in this tile
uniform uint batchOffset;    // first tile-local probe index of this dispatch
uniform uint batchCount;
uniform bool bakeDirect = false;
uniform uint bakedMask = 0u;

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
    float tileVoxel = giVolumeExtent / float(volumeResolution);
    float outerVoxel = outerExtent / float(outerResolution);
    vec3 start = (giVolumeMin + tilePos * tileVoxel - outerMin) / outerVoxel;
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

#ifdef MODU_BAKE_DETAIL
uniform sampler3D outerAniso;           // unit 19, the coarse volume's directional mips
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

vec4 sampleGiAnisoFace(int face, vec3 uvw, float level)
{
    level = min(level, giAnisoMaxLevel);
    float baseDim = giVolumeResolution * 0.5;
    float dim = max(baseDim / exp2(ceil(level)), 1.0);
    vec3 c = clamp(uvw, vec3(0.5 / dim), vec3(1.0 - 0.5 / dim));
    c.x = (c.x + float(face)) / 6.0;
    return textureLod(voxelAniso, c, level);
}

// Directional radiance at a cone sample (VCTRenderer's AnistropicSample):
// the three faces the cone looks into, weighted by how much it travels along
// each axis. lod is in full-resolution voxels; the atlas starts at half
// resolution, so below lod 1 it blends in the full-resolution volume.
vec4 sampleGiVolume(vec3 uvw, vec3 dir, vec3 weight, float lod)
{
    if (!giAnisotropic) {
        return textureLod(voxelVolume, uvw, lod);
    }
    float level = max(lod - 1.0, 0.0);
    vec4 s = weight.x * sampleGiAnisoFace(dir.x < 0.0 ? 0 : 1, uvw, level)
           + weight.y * sampleGiAnisoFace(dir.y < 0.0 ? 2 : 3, uvw, level)
           + weight.z * sampleGiAnisoFace(dir.z < 0.0 ? 4 : 5, uvw, level);
    if (lod < 1.0) {
        s = mix(textureLod(voxelVolume, uvw, 0.0), s, clamp(lod, 0.0, 1.0));
    }
    return s;
}

// Marches one cone through the radiance mips, widening as it goes, compositing
// front to back so the first surface it meets hides what is behind it. Also
// accumulates an occlusion term that falls off with cone width (VCTRenderer's
// AO), which is what darkens corners and contact areas.
//
// No extra samp.a on the colour: the volume is coverage-premultiplied by
// construction (empty voxels are zero), and weighting again attenuates by
// coverage squared - the difference between GI that lights a room and GI you
// cannot see.
vec4 traceGiCone(vec3 origin, vec3 dir, float aperture, int maxSteps, out float occlusion)
{
    float voxelSize = giVolumeExtent / max(giVolumeResolution, 1.0);
    float invExtent = 1.0 / max(giVolumeExtent, 1e-6);
    vec3 weight = dir * dir;
    float aoFalloff = 362.5 * invExtent;    // VCTRenderer: 0.5 * 725 * voxelScale
#ifdef MODU_BAKE_DETAIL
    aoFalloff = 362.5 / max(outerExtent, 1e-6);   // the coarse volume's, so AO keeps its strength
    maxSteps = 128;                               // bounded by coneReach instead
#endif
    float dist = voxelSize;
    vec4 accum = vec4(0.0);
    occlusion = 0.0;

    for (int i = 0; i < 128; ++i) {
        if (i >= maxSteps || accum.a >= 0.98) break;
#ifdef MODU_BAKE_DETAIL
        if (dist >= coneReach) break;
#endif

        float diameter = max(voxelSize, 2.0 * aperture * dist);
        float lod = log2(diameter / voxelSize);

        vec3 uvw = (origin + dir * dist - giVolumeMin) * invExtent;
        // Outside the volume there is nothing recorded. Stopping rather than
        // clamping matters: clamping smears the border voxels across everything
        // beyond it.
#ifdef MODU_BAKE_DETAIL
        vec4 samp;
        if (any(lessThan(uvw, vec3(0.0))) || any(greaterThan(uvw, vec3(1.0)))) {
            // Left the tile: carry on in the coarse volume, at least one of its voxels at a time.
            float outerVoxel = outerExtent / float(outerResolution);
            uvw = (origin + dir * dist - outerMin) / outerExtent;
            if (any(lessThan(uvw, vec3(0.0))) || any(greaterThan(uvw, vec3(1.0)))) break;
            diameter = max(diameter, outerVoxel);
            samp = sampleOuter(uvw, dir, weight, log2(diameter / outerVoxel) - 1.0);
        } else {
            samp = sampleGiVolume(uvw, dir, weight, lod);
        }
#else
        if (any(lessThan(uvw, vec3(0.0))) || any(greaterThan(uvw, vec3(1.0)))) break;

        vec4 samp = sampleGiVolume(uvw, dir, weight, lod);
#endif
#ifdef MODU_BAKE_DETAIL
        // The last step counts only as far as the reach, so voxel size does not change how far
        // light is gathered from.
        samp *= clamp((coneReach - dist) / (diameter * 0.5), 0.0, 1.0);
#endif
        accum += (1.0 - accum.a) * samp;
        occlusion += ((1.0 - occlusion) * samp.a) / (1.0 + aoFalloff * diameter);

        dist += diameter * 0.5;
    }
    return accum;
}

// Six 60-degree cones, VCTRenderer's directions and weights (normalised so the
// result is the average incoming radiance). Returns the indirect diffuse light
// and, through ao, how open the hemisphere is (1 open, 0 fully occluded).
vec3 gatherGiDiffuse(vec3 P, vec3 N, out float ao)
{
    const vec3 coneDirections[6] = vec3[6](
        vec3(0.0, 1.0, 0.0),
        vec3(0.0, 0.5, 0.866025),
        vec3(0.823639, 0.5, 0.267617),
        vec3(0.509037, 0.5, -0.7006629),
        vec3(-0.50937, 0.5, -0.7006629),
        vec3(-0.823639, 0.5, 0.267617)
    );
    const float coneWeights[6] = float[6](0.25, 0.15, 0.15, 0.15, 0.15, 0.15);

    vec3 guide = (abs(N.y) < 0.95) ? vec3(0.0, 1.0, 0.0) : vec3(0.0, 0.0, 1.0);
    vec3 right = normalize(guide - dot(N, guide) * N);
    vec3 up = cross(right, N);

    float voxelSize = giVolumeExtent / max(giVolumeResolution, 1.0);
    // Start clear of the surface's own voxel, or every fragment gathers the
    // light it just emitted and the whole scene self-illuminates.
    vec3 origin = P + N * voxelSize * 1.5;

    vec3 total = vec3(0.0);
    float occluded = 0.0;
    if (giDiffuseCones <= 4) {
        // VCTRenderer's four wide propagation cones: a third less tracing per
        // pixel for a slightly blotchier result.
        const vec3 dirs4[4] = vec3[4](
            vec3(0.0, 1.0, 0.0),
            vec3(0.0, 0.5, 0.866025),
            vec3(0.754996, 0.5, -0.4330128),
            vec3(-0.754996, 0.5, -0.4330128)
        );
        const float weights4[4] = float[4](1.0 / 3.0, 2.0 / 9.0, 2.0 / 9.0, 2.0 / 9.0);
        for (int i = 0; i < 4; ++i) {
            vec3 dir = normalize(N + dirs4[i].x * right + dirs4[i].z * up);
            float coneOcclusion;
            total += traceGiCone(origin, dir, 0.7, giConeSteps, coneOcclusion).rgb * weights4[i];
            occluded += coneOcclusion * weights4[i];
        }
    } else {
        const float aperture = 0.57735;   // tan(30 degrees)
        for (int i = 0; i < 6; ++i) {
            vec3 dir = normalize(N + coneDirections[i].x * right + coneDirections[i].z * up);
            float coneOcclusion;
            total += traceGiCone(origin, dir, aperture, giConeSteps, coneOcclusion).rgb * coneWeights[i];
            occluded += coneOcclusion * coneWeights[i];
        }
    }
    ao = clamp(1.0 - occluded * giAoStrength, 0.0, 1.0);
    return total;
}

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
    uint local = gl_GlobalInvocationID.x;
    if (local >= batchCount) return;
    uint index = batchOffset + local;
    uint sx = uint(tileSize.x);
    uint sy = uint(tileSize.y);
    ivec3 c = ivec3(int(index % sx), int((index / sx) % sy), int(index / (sx * sy)));
    vec3 P = probeOrigin + probeSpacing * vec3(tileMin + c);

    const vec3 axes[6] = vec3[6](vec3(1.0, 0.0, 0.0), vec3(-1.0, 0.0, 0.0), vec3(0.0, 1.0, 0.0),
                                 vec3(0.0, -1.0, 0.0), vec3(0.0, 0.0, 1.0), vec3(0.0, 0.0, -1.0));
    uint slabs = bakeDirect ? 12u : 6u;
    uint base = local * slabs;

    float voxelSize = giVolumeExtent / max(giVolumeResolution, 1.0);
    vec3 voxelPos = (P - giVolumeMin) / voxelSize;
    ivec3 vc = ivec3(floor(voxelPos));
    bool inside = all(greaterThanEqual(vc, ivec3(0))) && all(lessThan(vc, ivec3(volumeResolution)));
    // A probe buried in geometry sees only the inside of a wall; the CPU replaces it with
    // its valid neighbours.
    bool solid = inside && imageLoad(voxelAlbedo, vc).r != 0u;
#ifdef MODU_BAKE_DETAIL
    // Fine voxels leave thick walls hollow, and a probe in there is dark without being solid.
    // Whatever the coarse volume calls solid stays buried.
    ivec3 oc = ivec3(floor((P - outerMin) / outerExtent * float(outerResolution)));
    if (all(greaterThanEqual(oc, ivec3(0))) && all(lessThan(oc, ivec3(outerResolution)))) {
        solid = solid || texelFetch(outerAlbedo, oc, 0).r != 0u;
    }
#endif

    float maxVisibility = 0.0;
    for (int f = 0; f < 6; ++f) {
        float ao;
        vec3 indirect = gatherGiDiffuse(P, axes[f], ao);
        maxVisibility = max(maxVisibility, ao);
        probeValues[base + uint(f)] = vec4(max(indirect, vec3(0.0)), ao);
    }

    if (bakeDirect) {
        vec3 faceDirect[6] = vec3[6](vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0), vec3(0.0));
        uint mask = bakedMask;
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
                vec3 delta = l.posRange.xyz - P;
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
                } else if (ltype == 3) {
                    // Area light: one-sided emitter, approximated by its centre.
                    attenuation *= max(dot(normalize(l.dirType.xyz), -toLight), 0.0);
                }
            }
            if (attenuation <= 0.0001) continue;
            float vis = inside ? voxelVisibility(voxelPos, toLight, lightDist / voxelSize) : 1.0;
            if (vis <= 0.0) continue;
            vec3 radiance = l.colorIntensity.rgb * intensity * attenuation * vis;
            for (int f = 0; f < 6; ++f) {
                faceDirect[f] += radiance * max(dot(axes[f], toLight), 0.0);
            }
        }
        for (int f = 0; f < 6; ++f) {
            probeValues[base + 6u + uint(f)] = vec4(faceDirect[f], 1.0);
        }
    }

    probeValid[local] = (solid || maxVisibility < 0.05) ? 0u : 1u;
}
