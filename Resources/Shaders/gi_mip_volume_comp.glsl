#version 430 core
// Voxel GI: one further level of the anisotropic atlas (VCTRenderer's
// aniso_mipmapvolume). Reads level srcLevel of the atlas and writes level
// srcLevel + 1, each face composited front to back along its own direction.
// See gi_mip_base_comp.glsl for the atlas layout.
layout (local_size_x = 8, local_size_y = 8, local_size_z = 8) in;

layout (rgba16f, binding = 0) uniform writeonly image3D anisoAtlasDst;
uniform sampler3D anisoAtlasSrc;
uniform int mipDimension;
// Only the box regionMin + id is rebuilt (the whole level on a full update).
uniform ivec3 regionMin = ivec3(0);
uniform ivec3 regionSize = ivec3(1 << 20);
uniform int srcLevel;

const ivec3 anisoOffsets[8] = ivec3[8](
    ivec3(1, 1, 1), ivec3(1, 1, 0), ivec3(1, 0, 1), ivec3(1, 0, 0),
    ivec3(0, 1, 1), ivec3(0, 1, 0), ivec3(0, 0, 1), ivec3(0, 0, 0)
);

void fetchFace(ivec3 sourcePos, int face, int srcDim, out vec4 v[8])
{
    ivec3 faceOffset = ivec3(face * srcDim, 0, 0);
    for (int i = 0; i < 8; ++i) {
        v[i] = texelFetch(anisoAtlasSrc, sourcePos + anisoOffsets[i] + faceOffset, srcLevel);
    }
}

void main()
{
    ivec3 local = ivec3(gl_GlobalInvocationID);
    if (any(greaterThanEqual(local, regionSize))) return;
    ivec3 writePos = regionMin + local;
    if (any(greaterThanEqual(writePos, ivec3(mipDimension)))) return;

    ivec3 sourcePos = writePos * 2;
    int D = mipDimension;
    int S = mipDimension * 2;
    vec4 v[8];

    fetchFace(sourcePos, 0, S, v);
    imageStore(anisoAtlasDst, writePos + ivec3(0 * D, 0, 0),
        (v[0] + v[4] * (1.0 - v[0].a) + v[1] + v[5] * (1.0 - v[1].a) +
         v[2] + v[6] * (1.0 - v[2].a) + v[3] + v[7] * (1.0 - v[3].a)) * 0.25);
    fetchFace(sourcePos, 1, S, v);
    imageStore(anisoAtlasDst, writePos + ivec3(1 * D, 0, 0),
        (v[4] + v[0] * (1.0 - v[4].a) + v[5] + v[1] * (1.0 - v[5].a) +
         v[6] + v[2] * (1.0 - v[6].a) + v[7] + v[3] * (1.0 - v[7].a)) * 0.25);
    fetchFace(sourcePos, 2, S, v);
    imageStore(anisoAtlasDst, writePos + ivec3(2 * D, 0, 0),
        (v[0] + v[2] * (1.0 - v[0].a) + v[1] + v[3] * (1.0 - v[1].a) +
         v[5] + v[7] * (1.0 - v[5].a) + v[4] + v[6] * (1.0 - v[4].a)) * 0.25);
    fetchFace(sourcePos, 3, S, v);
    imageStore(anisoAtlasDst, writePos + ivec3(3 * D, 0, 0),
        (v[2] + v[0] * (1.0 - v[2].a) + v[3] + v[1] * (1.0 - v[3].a) +
         v[7] + v[5] * (1.0 - v[7].a) + v[6] + v[4] * (1.0 - v[6].a)) * 0.25);
    fetchFace(sourcePos, 4, S, v);
    imageStore(anisoAtlasDst, writePos + ivec3(4 * D, 0, 0),
        (v[0] + v[1] * (1.0 - v[0].a) + v[2] + v[3] * (1.0 - v[2].a) +
         v[4] + v[5] * (1.0 - v[4].a) + v[6] + v[7] * (1.0 - v[6].a)) * 0.25);
    fetchFace(sourcePos, 5, S, v);
    imageStore(anisoAtlasDst, writePos + ivec3(5 * D, 0, 0),
        (v[1] + v[0] * (1.0 - v[1].a) + v[3] + v[2] * (1.0 - v[3].a) +
         v[5] + v[4] * (1.0 - v[5].a) + v[7] + v[6] * (1.0 - v[7].a)) * 0.25);
}
