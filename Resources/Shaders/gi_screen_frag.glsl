#version 330 core
// Screen-space GI, stage 2: traces the diffuse cones once per pre-pass pixel and
// writes indirect light (rgb) and cone AO (a). frag.glsl upsamples the result with
// depth/normal-aware weights, and traces itself only where none of the four
// nearest low-res pixels belongs to the same surface (silhouettes, alpha cut-outs,
// skinned meshes the pre-pass drew in bind pose).
//
// The cone code below is a copy of frag.glsl's (GLSL has no include here); keep
// the two in step.
in vec2 TexCoord;
out vec4 FragColor;

uniform sampler2D geomTex;
uniform mat4 invViewProj;
uniform vec3 viewPos;
uniform vec3 viewForward;

uniform sampler3D voxelVolume;
uniform sampler3D voxelAniso;
uniform bool giAnisotropic = false;
uniform vec3 giVolumeMin = vec3(0.0);
uniform float giVolumeExtent = 1.0;
uniform float giVolumeResolution = 128.0;
uniform int giConeSteps = 24;
uniform float giAoStrength = 1.0;
uniform float giAnisoMaxLevel = 0.0;
uniform int giDiffuseCones = 6;

// One face of the anisotropic atlas. Coordinates are clamped half a texel
// inside the face at the coarser of the two levels being blended, so trilinear
// filtering never reaches into the neighbouring face.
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
    float dist = voxelSize;
    vec4 accum = vec4(0.0);
    occlusion = 0.0;

    for (int i = 0; i < 128; ++i) {
        if (i >= maxSteps || accum.a >= 0.98) break;

        float diameter = max(voxelSize, 2.0 * aperture * dist);
        float lod = log2(diameter / voxelSize);

        vec3 uvw = (origin + dir * dist - giVolumeMin) * invExtent;
        // Outside the volume there is nothing recorded. Stopping rather than
        // clamping matters: clamping smears the border voxels across everything
        // beyond it.
        if (any(lessThan(uvw, vec3(0.0))) || any(greaterThan(uvw, vec3(1.0)))) break;

        vec4 samp = sampleGiVolume(uvw, dir, weight, lod);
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


void main()
{
    vec4 g = texture(geomTex, TexCoord);
    if (g.w <= 0.0) {
        FragColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    // Rebuild the world position from linear depth along the pixel's ray; works for
    // perspective and orthographic cameras alike.
    vec2 ndc = TexCoord * 2.0 - 1.0;
    vec4 pn = invViewProj * vec4(ndc, -1.0, 1.0);
    vec4 pf = invViewProj * vec4(ndc, 1.0, 1.0);
    vec3 nearP = pn.xyz / pn.w;
    vec3 rayDir = normalize(pf.xyz / pf.w - nearP);
    float along = (g.w - dot(nearP - viewPos, viewForward)) / max(dot(rayDir, viewForward), 1e-4);
    vec3 P = nearP + rayDir * along;

    vec3 N = normalize(g.xyz);
    float ao;
    vec3 indirect = gatherGiDiffuse(P, N, ao);
    FragColor = vec4(indirect, ao);
}
